/* Regression test for `session new <dir>` on Windows.
 *
 * edc_session_resolve_workdir() used to treat only a leading '/' as absolute and anchored
 * everything else at the base, so an absolute Windows path ("D:\ws") became
 * "<base>\D:\ws", realpath failed, and creating a session with an explicit working
 * directory failed outright ("not a directory: D:\ws\D:\ws").
 *
 * The base used below does not exist on purpose: a relative path must fail through it, an
 * absolute one must resolve regardless. Kept free of /tmp and mkdtemp so it runs on every
 * platform -- tests/test_session_workdir.c hardcodes /tmp and cannot run on Windows. */
#include "edc_compat.h"
#include "edc_path.h"
#include "edc_error.h"
#include "edc_file_utils.h"
#include "edc_session.h"
#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int test_passed = 0;
static int test_failed = 0;

/* edc_path_join emits the native separator: '\' on Windows, '/' on POSIX. Build the expected
 * strings with the same separator so the assertion checks "no stacked separators", not a
 * hardcoded POSIX spelling (which never holds on Windows). */
#ifdef _WIN32
#define kSep "\\"
#else
#define kSep "/"
#endif
/* Both inputs start with a separator, so the joined path keeps a leading separator on
 * every platform ('/' on POSIX, converted to '\' on Windows). */
#define kRoot kSep

#define CHECK(cond, msg)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(cond))                                                                                                   \
        {                                                                                                              \
            log_error("    FAIL: %s", msg);                                                                            \
            test_failed++;                                                                                             \
        }                                                                                                              \
        else                                                                                                           \
        {                                                                                                              \
            test_passed++;                                                                                             \
        }                                                                                                              \
    } while (0)

static void test_absolute_predicate(void)
{
    log_info("  TEST: edc_path_is_absolute");

    CHECK(edc_path_is_absolute("/usr/bin"), "POSIX absolute");
    CHECK(edc_path_is_absolute("/"), "bare root");
    CHECK(!edc_path_is_absolute("relative/dir"), "relative");
    CHECK(!edc_path_is_absolute(""), "empty");
    CHECK(!edc_path_is_absolute(NULL), "NULL");

#ifdef _WIN32
    CHECK(edc_path_is_absolute("D:\\github\\edgeclaw"), "drive + backslash");
    CHECK(edc_path_is_absolute("C:/Users"), "drive + slash");
    CHECK(edc_path_is_absolute("\\\\server\\share"), "UNC");
    CHECK(!edc_path_is_absolute("D:"), "bare drive is drive-relative, not absolute");
    CHECK(!edc_path_is_absolute("D:dir"), "drive-relative form");
#endif
}

static void test_absolute_workdir_is_not_anchored(void)
{
    log_info("  TEST: absolute workdir is not anchored at a missing base");

    sds cwd = edc_cwd();
    char *real = cwd ? realpath(cwd, NULL) : NULL;
    CHECK(cwd != NULL && real != NULL, "cwd resolves");
    if (!cwd || !real)
    {
        sdsfree(cwd);
        free(real);
        return;
    }

    /* Absolute: must resolve even though the base is nonsense. */
    EdcError *err = NULL;
    sds resolved = edc_session_resolve_workdir("/no/such/base/edgeclaw-xyz", cwd, &err);
    CHECK(resolved != NULL, "absolute workdir resolves despite a bogus base");
    CHECK(resolved && strcmp(resolved, real) == 0, "resolved == realpath(cwd)");
    if (!resolved && err)
        log_error("    resolve error: %s", err->message);
    if (err)
        edc_error_free(err);
    sdsfree(resolved);

    /* Relative: must fail, which proves the bogus base was really used. */
    err = NULL;
    sds bad = edc_session_resolve_workdir("/no/such/base/edgeclaw-xyz", "relative-dir", &err);
    CHECK(bad == NULL, "relative workdir fails against the missing base");
    if (err)
        edc_error_free(err);
    sdsfree(bad);

    sdsfree(cwd);
    free(real);
}

/* A home can legitimately resolve to the filesystem root (containers run as root with
 * HOME=/, minimal shells leave HOME unset). edc_path_join("/", ".edgeclaw") used to
 * produce "//.edgeclaw"; edc_dir_create_with_parents then read the doubled slash as a
 * Windows UNC share and skipped the first two components, so BOTH the first-run config
 * write and recovery's scratch mkdir failed with ENOENT. Pin the join and the mkdir. */
static void test_root_home_join_no_double_separator(void)
{
    log_info("  TEST: joining onto the filesystem root does not double the separator");

    sds joined = edc_path_join("/", ".edgeclaw", "config.json", NULL);
    sds expected = sdscatprintf(sdsempty(), "%s.edgeclaw%sconfig.json", kRoot, kSep);
    CHECK(joined && strcmp(joined, expected) == 0, "root + .edgeclaw + config.json -> single separators");
    sdsfree(expected);
    sdsfree(joined);

    /* A segment that already ends in a separator must not gain another one. */
    sds trailing = edc_path_join("/tmp/", "child", NULL);
    sds expected_trailing = sdscatprintf(sdsempty(), "%stmp%schild", kRoot, kSep);
    CHECK(trailing && strcmp(trailing, expected_trailing) == 0, "trailing separator not stacked");
    sdsfree(expected_trailing);
    sdsfree(trailing);
}

#ifndef _WIN32
static void test_posix_double_slash_mkdir(void)
{
    log_info("  TEST: edc_dir_create_with_parents handles a leading // on POSIX");

    /* Mirror the real failure exactly: home resolved to "/", so the joined path was
     * "//.edgeclaw/.recovery/<ts>/evidence" -- a leading "//" whose first two
     * components (.edgeclaw and .recovery) did NOT exist yet. The old UNC branch
     * swallowed those two as a "server/share" and tried to mkdir their child in one
     * shot, which failed with ENOENT.
     *
     * Reproduce without writing to "/": build "//tmp/<fresh>/a/b/c" where <fresh> is a
     * directory that does NOT exist. "tmp" is the skipped "server" and <fresh> the
     * skipped "share"; the old code then mkdir's ".../<fresh>/a" with <fresh> missing
     * and fails, while the fixed code creates every level from "/" down. */
    char tmpl[] = "/tmp/edc_ds_XXXXXX";
    char *fresh = mkdtemp(tmpl);
    CHECK(fresh != NULL, "unique temp name created");
    if (!fresh)
        return;
    rmdir(fresh); /* the whole point: the skipped "share" must be absent */

    sds doubled = sdscatprintf(sdsempty(), "/%s/a/b/c", fresh);
    EdcError *err = NULL;
    bool ok = edc_dir_create_with_parents(doubled, 0700, &err);
    CHECK(ok, "mkdir with a // root and missing leading dirs succeeds");
    if (!ok && err)
        log_error("    mkdir error: %s", err->message);
    if (err)
        edc_error_free(err);

    /* The single-slash spelling of the same leaf must exist after the call. */
    sds normal = edc_path_join(fresh, "a", "b", "c", NULL);
    CHECK(edc_file_is_dir(normal), "all levels exist at the single-slash path");

    /* Clean up from the leaf upwards. */
    for (int i = 0; i < 4 && normal; i++)
    {
        rmdir(normal);
        sds parent = edc_path_dirname(normal);
        sdsfree(normal);
        normal = parent;
    }
    sdsfree(normal);
    sdsfree(doubled);
}
#endif

static void test_path_is_within(void)
{
    log_info("  TEST: edc_path_is_within");

    CHECK(edc_path_is_within("/a/b", "/a"), "child is within");
    CHECK(edc_path_is_within("/a", "/a"), "self is within");
    CHECK(!edc_path_is_within("/a/bc", "/a/b"), "segment boundary respected");
    CHECK(edc_path_is_within("/a/b", "/a/"), "trailing separator tolerated");
    CHECK(!edc_path_is_within("/a/b", "/a/bc"), "longer prefix is not a parent");
#ifdef _WIN32
    CHECK(edc_path_is_within("D:\\ws\\sub", "D:/ws"), "mixed separators");
    CHECK(edc_path_is_within("d:\\ws\\sub", "D:\\WS"), "case-insensitive");
    CHECK(!edc_path_is_within("D:\\wsx\\sub", "D:\\ws"), "segment boundary (windows)");
#endif
}

/* Nested creation and the containment guard, which used to fail on Windows: the guard
 * compared the resolved parent against the root with pr[len] == '/' only, so a real
 * backslash path was always "outside". */
static void test_nested_dir_and_write_containment(void)
{
    log_info("  TEST: nested directory creation + write containment");

    sds cwd = edc_cwd();
    char *root = cwd ? realpath(cwd, NULL) : NULL;
    CHECK(root != NULL, "cwd resolves");
    if (!root)
    {
        sdsfree(cwd);
        return;
    }

    sds nested = edc_path_join(root, ".edc_test_nested", "a", "b", "c", NULL);
    EdcError *err = NULL;
    bool ok = edc_dir_create_with_parents(nested, 0700, &err);
    CHECK(ok, "nested a/b/c created from scratch");
    if (!ok && err)
        log_error("    mkdir error: %s", err->message);
    if (err)
        edc_error_free(err);
    CHECK(edc_file_is_dir(nested), "every level exists");

    sds file = edc_path_join(nested, "note.txt", NULL);
    err = NULL;
    ok = edc_file_write_safe(file, "hi", 2, root, &err);
    CHECK(ok, "write inside the root is accepted");
    if (!ok && err)
        log_error("    write error: %s", err->message);
    if (err)
        edc_error_free(err);

    sds up = edc_path_dirname(root);
    sds outside = edc_path_join(up, "edc_test_should_not_exist.txt", NULL);
    err = NULL;
    ok = edc_file_write_safe(outside, "hi", 2, root, &err);
    CHECK(!ok, "write outside the root is refused");
    if (err)
        edc_error_free(err);

    remove(file);
    sds dir = sdsdup(nested);
    for (int i = 0; i < 4 && dir; i++) /* c, b, a, .edc_test_nested */
    {
        rmdir(dir);
        sds parent = edc_path_dirname(dir);
        sdsfree(dir);
        dir = parent;
    }
    sdsfree(dir);
    sdsfree(outside);
    sdsfree(up);
    sdsfree(file);
    sdsfree(nested);
    sdsfree(cwd);
    free(root);
}

/* edc_file_fopen_safe(path, "a", root) is the guarded-append primitive (used by
 * jobs.json, skill files and prompt files). Its guard compared resolved[len] == '/'
 * only, so on Windows every write under a root was refused. */
static void test_guarded_append_under_root(void)
{
    log_info("  TEST: guarded append under a root");

    sds cwd = edc_cwd();
    char *root = cwd ? realpath(cwd, NULL) : NULL;
    CHECK(root != NULL, "cwd resolves");
    if (!root)
    {
        sdsfree(cwd);
        return;
    }

    sds dir = edc_path_join(root, ".edc_test_guard", NULL);
    EdcError *err = NULL;
    CHECK(edc_dir_create_with_parents(dir, 0700, &err), "test dir created");
    if (err)
        edc_error_free(err);

    sds file = edc_path_join(dir, "guarded-append.txt", NULL);
    FILE *f = edc_file_fopen_safe(file, "a", root);
    CHECK(f != NULL, "append under the root is allowed");
    if (f)
    {
        fputs("x\n", f);
        fclose(f);
        FILE *check = fopen(file, "rb");
        CHECK(check != NULL, "the appended file exists");
        if (check)
            fclose(check);
    }

    sds outside = edc_path_join(root, "..", "edc_test_guard_outside.txt", NULL);
    FILE *bad = edc_file_fopen_safe(outside, "a", root);
    CHECK(bad == NULL, "append outside the root is refused");
    if (bad)
        fclose(bad);

    remove(file);
    rmdir(dir);
    sdsfree(outside);
    sdsfree(file);
    sdsfree(dir);
    sdsfree(cwd);
    free(root);
}

int main(void)
{
    log_info("== test_path_absolute ==");

    test_absolute_predicate();
    test_absolute_workdir_is_not_anchored();
    test_root_home_join_no_double_separator();
#ifndef _WIN32
    test_posix_double_slash_mkdir();
#endif
    test_path_is_within();
    test_nested_dir_and_write_containment();
    test_guarded_append_under_root();

    log_info("passed=%d failed=%d", test_passed, test_failed);
    return test_failed == 0 ? 0 : 1;
}
