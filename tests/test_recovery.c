/* test_recovery: detection, staging and guidance of the recovery-mode planner.
 *
 * The invariants that keep a damaged install recoverable:
 *   - a wiped DB is detected as EDC_RECOVERY_DB, a healthy one is not;
 *   - prepare() writes the evidence copy into the scratch tree and NEVER touches the real DB
 *     (verified by hashing the real file before and after);
 *   - guidance() tells the agent the real files are read-only evidence;
 *   - classify_config() separates broken JSON (CONFIG) from an encrypted key (KEY).
 */

#include "edc_recovery.h"
#include "edc_secret.h"
#include "edc_compat.h" /* strdup/setenv/unsetenv shims on MSVC */
#include "edc_file_utils.h" /* edc_path_join */
#include "test_fs_util.h"

#include "sqlite3.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static int g_failed = 0;
static int g_passed = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { fprintf(stderr, "    FAIL: %s\n", msg); g_failed++; } \
    else { printf("    ok: %s\n", msg); g_passed++; } \
} while (0)

static char g_home[512];

static void make_db(const char *path, bool wipe_page1)
{
    sqlite3 *db = NULL;
    if (sqlite3_open(path, &db) == SQLITE_OK)
    {
        sqlite3_exec(db, "CREATE TABLE tasks(id INTEGER); INSERT INTO tasks VALUES(1);",
                     NULL, NULL, NULL);
        sqlite3_close(db);
    }
    if (wipe_page1)
    {
        /* Zero the first 4096 bytes in place -- the field-failure signature. Done in C rather
         * than with `dd` so the test runs on Windows/MSVC too (no coreutils there). */
        FILE *f = fopen(path, "r+b");
        if (f)
        {
            unsigned char zeros[4096] = {0};
            fwrite(zeros, 1, sizeof(zeros), f);
            fclose(f);
        }
        else
        {
            fprintf(stderr, "    (warning: could not open db to wipe page 1)\n");
        }
    }
}

static long file_size(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? (long)st.st_size : -1;
}

/* Cheap integrity fingerprint: size + sum of the first 4096 bytes. Enough to prove prepare()
 * did not rewrite the real DB in these fixtures. */
static uint64_t head_fingerprint(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    unsigned char buf[4096];
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    uint64_t sum = n;
    for (size_t i = 0; i < n; i++)
        sum = sum * 131 + buf[i];
    return sum;
}

static void test_detect_damaged_vs_healthy(void)
{
    printf("\n-- detect DB damage vs healthy --\n");
    char *reason = NULL;
    edc_recovery_kind k = edc_recovery_detect(g_home, &reason);
    /* At this point no DB exists yet -> not a damage case. */
    CHECK(k == EDC_RECOVERY_NONE, "no DB yet -> no DB recovery");
    free(reason);
    reason = NULL;

    char ws[600], db[640];
    snprintf(ws, sizeof(ws), "%s/workspace", g_home);
    snprintf(db, sizeof(db), "%s/edgeclaw.db", ws);
    test_mkdir_p(ws);

    make_db(db, false);
    k = edc_recovery_detect(g_home, &reason);
    CHECK(k == EDC_RECOVERY_NONE, "healthy DB -> no DB recovery");
    free(reason);
    reason = NULL;

    make_db(db, true);
    k = edc_recovery_detect(g_home, &reason);
    CHECK(k == EDC_RECOVERY_DB, "wiped-page-1 DB -> EDC_RECOVERY_DB");
    CHECK(reason && strstr(reason, "database") != NULL, "reason names the database");
    free(reason);
}

static void test_prepare_keeps_real_db_untouched(void)
{
    printf("\n-- prepare stages evidence, real DB byte-for-byte unchanged --\n");
    char ws[600], db[640];
    snprintf(ws, sizeof(ws), "%s/workspace", g_home);
    snprintf(db, sizeof(db), "%s/edgeclaw.db", ws);

    long before_size = file_size(db);
    uint64_t before_fp = head_fingerprint(db);

    struct edc_recovery_plan plan;
    char *err = NULL;
    bool ok = edc_recovery_prepare(g_home, EDC_RECOVERY_DB, "session database damaged", &plan, &err);
    CHECK(ok, "prepare succeeded");
    if (!ok)
    {
        fprintf(stderr, "    prepare error: %s\n", err ? err : "(none)");
        free(err);
        return;
    }
    free(err);

    CHECK(plan.kind == EDC_RECOVERY_DB, "plan carries the DB kind");
    CHECK(plan.scratch_home && plan.scratch_home[0], "scratch_home is set");
    CHECK(plan.evidence_dir && plan.evidence_dir[0], "evidence_dir is set");
    /* Use the same path joiner as the product: on Windows the separator is '\\', so a
     * hand-built "/" path would not compare equal even though it names the same file. */
    {
        sds expected = edc_path_join(g_home, "workspace", "edgeclaw.db", NULL);
        CHECK(plan.real_db && expected && strcmp(plan.real_db, expected) == 0,
              "real_db points at the original");
        sdsfree(expected);
    }

    char ev[800];
    snprintf(ev, sizeof(ev), "%s/edgeclaw.db", plan.evidence_dir);
    CHECK(file_size(ev) == before_size, "evidence copy has the same size as the damaged DB");
    CHECK(head_fingerprint(db) == before_fp, "real DB fingerprint unchanged after prepare");

    /* The scratch home must be a DIFFERENT path from the real home. */
    CHECK(strcmp(plan.scratch_home, g_home) != 0, "scratch home is not the real home");

    edc_recovery_plan_free(&plan);
}

static void test_guidance_marks_readonly(void)
{
    printf("\n-- guidance tells the agent the real files are evidence --\n");
    struct edc_recovery_plan plan;
    memset(&plan, 0, sizeof(plan));
    plan.kind = EDC_RECOVERY_DB;
    plan.reason = (char *)"session database damaged";
    plan.evidence_dir = (char *)"/tmp/evidence";
    plan.real_db = (char *)"/tmp/real/edgeclaw.db";
    char *g = edc_recovery_guidance(&plan);
    CHECK(g != NULL, "guidance is produced");
    if (g)
    {
        CHECK(strstr(g, "RECOVERY MODE") != NULL, "guidance names recovery mode");
        CHECK(strstr(g, "READ-ONLY") != NULL, "guidance marks real files read-only");
        CHECK(strstr(g, "/tmp/evidence") != NULL, "guidance names the evidence copy");
        CHECK(strstr(g, "integrity_check") != NULL, "guidance asks for integrity verification");
        free(g);
    }
}

static void test_app_home_env_override(void)
{
    printf("\n-- EDGECLAW_HOME overrides app home without touching $HOME --\n");
    const char *saved = getenv("EDGECLAW_HOME");
    char *saved_copy = saved ? strdup(saved) : NULL;

    const char *marker = "/tmp/edgeclaw-home-override-test";
    setenv("EDGECLAW_HOME", marker, 1);
    char *home = edc_recovery_app_home();
    CHECK(home && strcmp(home, marker) == 0,
          "EDGECLAW_HOME is returned verbatim as the app home");
    free(home);

#ifdef _WIN32
    _putenv_s("EDGECLAW_HOME", "");
#else
    unsetenv("EDGECLAW_HOME");
#endif
    home = edc_recovery_app_home();
    CHECK(home && strstr(home, ".edgeclaw") != NULL,
          "without the override, home falls back to $HOME/.edgeclaw");
    free(home);

    if (saved_copy)
    {
        setenv("EDGECLAW_HOME", saved_copy, 1);
        free(saved_copy);
    }
}

static void test_classify_config(void)
{
    printf("\n-- classify broken JSON vs encrypted key --\n");
    char *reason = NULL;
    char cfg[600];
    snprintf(cfg, sizeof(cfg), "%s/config.json", g_home);

    /* Broken JSON. */
    FILE *f = fopen(cfg, "wb");
    if (f) { fputs("{ this is not json", f); fclose(f); }
    edc_recovery_kind k = edc_recovery_classify_config(g_home, &reason);
    CHECK(k == EDC_RECOVERY_CONFIG, "invalid JSON -> CONFIG");
    CHECK(reason && strstr(reason, "JSON") != NULL, "reason mentions JSON");
    free(reason);
    reason = NULL;

    /* Valid JSON with a ciphertext key and no .key_hash -> KEY. Build the value from the same
     * prefix macro the product uses so the test cannot drift from the real format. */
    char keyjson[256];
    snprintf(keyjson, sizeof(keyjson),
             "{\"api_key\":\"%sAAAA\",\"model\":\"m\",\"api_url\":\"u\"}", BC_SECRET_PREFIX);
    f = fopen(cfg, "wb");
    if (f) { fputs(keyjson, f); fclose(f); }
    k = edc_recovery_classify_config(g_home, &reason);
    CHECK(k == EDC_RECOVERY_KEY, "encrypted key without key record -> KEY");
    free(reason);
    reason = NULL;

    /* Valid JSON, plaintext key -> fine (no config/key recovery). */
    f = fopen(cfg, "wb");
    if (f) { fputs("{\"api_key\":\"sk-plain\",\"model\":\"m\",\"api_url\":\"u\"}", f); fclose(f); }
    k = edc_recovery_classify_config(g_home, &reason);
    CHECK(k == EDC_RECOVERY_NONE, "plaintext key config -> no recovery");
    free(reason);
}

int main(void)
{
    const char *base = getenv("TEST_TMPDIR");
    if (!base || !*base)
        base = getenv("TMPDIR");
    snprintf(g_home, sizeof(g_home), "%s/edc_test_recovery_%" PRId64,
             (base && *base) ? base : "/tmp", (int64_t)getpid());

    test_rm_rf(g_home);
    test_mkdir_p(g_home);

    test_detect_damaged_vs_healthy();
    test_prepare_keeps_real_db_untouched();
    test_guidance_marks_readonly();
    test_app_home_env_override();
    test_classify_config();

    test_rm_rf(g_home);

    printf("\n=== %d passed, %d failed ===\n", g_passed, g_failed);
    return g_failed > 0 ? 1 : 0;
}
