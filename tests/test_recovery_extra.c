/* test_recovery_extra: branch coverage for the recovery planner's paths that the main
 * test_recovery.c happy-path does not reach -- null inputs, config/key variants, the
 * config-damage staging branch, guidance for config damage, and the y/N prompt. */

#include "edc_recovery.h"
#include "edc_secret.h"
#include "edc_compat.h"
#include "edc_file_utils.h"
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

static void write_file(const char *path, const char *content)
{
    FILE *f = fopen(path, "wb");
    if (f) { fputs(content, f); fclose(f); }
}

static bool exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static void test_detect_null_and_empty(void)
{
    printf("\n-- detect/prepare/guidance/plan_free null-safety --\n");
    char *reason = (char *)"sentinel";
    CHECK(edc_recovery_detect(NULL, &reason) == EDC_RECOVERY_NONE,
          "detect(NULL) -> NONE");
    CHECK(reason && strstr(reason, "no app home") != NULL, "detect(NULL) sets a reason");
    free(reason);
    reason = NULL;
    CHECK(edc_recovery_detect("", NULL) == EDC_RECOVERY_NONE, "detect(empty) -> NONE");
    CHECK(edc_recovery_detect(g_home, NULL) == EDC_RECOVERY_NONE,
          "detect(no db, no out_reason) -> NONE");
    CHECK(!edc_recovery_prepare(g_home, EDC_RECOVERY_DB, "r", NULL, NULL),
          "prepare(NULL plan) -> false");
    char *g = edc_recovery_guidance(NULL);
    CHECK(g && g[0] == '\0', "guidance(NULL) -> empty string");
    free(g);
    edc_recovery_plan_free(NULL); /* must not crash */
    CHECK(true, "plan_free(NULL) is a no-op");
}

static void test_classify_variants(void)
{
    printf("\n-- classify_config edge cases --\n");
    char cfg[600];
    snprintf(cfg, sizeof(cfg), "%s/config.json", g_home);

    /* missing config */
    remove(cfg);
    char *reason = NULL;
    CHECK(edc_recovery_classify_config(g_home, &reason) == EDC_RECOVERY_CONFIG,
          "missing config.json -> CONFIG");
    CHECK(reason && strstr(reason, "missing") != NULL, "reason says missing");
    free(reason);
    reason = NULL;

    /* api_key absent entirely */
    write_file(cfg, "{\"model\":\"m\",\"api_url\":\"u\"}");
    CHECK(edc_recovery_classify_config(g_home, &reason) == EDC_RECOVERY_NONE,
          "config without api_key -> NONE (no key recovery)");
    free(reason);
    reason = NULL;

    /* api_key numeric (not a string) */
    write_file(cfg, "{\"api_key\":12345,\"model\":\"m\"}");
    CHECK(edc_recovery_classify_config(g_home, &reason) == EDC_RECOVERY_NONE,
          "non-string api_key -> NONE");
    free(reason);
    reason = NULL;

    /* ciphertext key WITH a key_hash record -> KEY (wrong-passphrase branch) */
    char keyhash[600];
    snprintf(keyhash, sizeof(keyhash), "%s/.key_hash", g_home);
    write_file(keyhash, "v 1\nkdf pbkdf2-sha256\n");
    char keyjson[256];
    snprintf(keyjson, sizeof(keyjson),
             "{\"api_key\":\"%sAAAA\",\"model\":\"m\"}", BC_SECRET_PREFIX);
    write_file(cfg, keyjson);
    CHECK(edc_recovery_classify_config(g_home, &reason) == EDC_RECOVERY_KEY,
          "ciphertext key with .key_hash -> KEY");
    CHECK(reason && strstr(reason, "decrypted") != NULL, "reason names decryption");
    free(reason);
    reason = NULL;
    remove(keyhash);
}

static void test_classify_locked_db_is_not_key_damage(void)
{
    printf("\n-- a locked DB (second instance) must NOT be misreported as key damage --\n");
    /* Simulate the real multi-instance startup: config.json holds a ciphertext api_key and
     * .key_hash exists (so key loading actually SUCCEEDED), but the DB is held by another
     * process. classify_config must not claim the key could not be decrypted. */
    char cfg[600], keyhash[600], ws[600], db[640];
    snprintf(cfg, sizeof(cfg), "%s/config.json", g_home);
    snprintf(keyhash, sizeof(keyhash), "%s/.key_hash", g_home);
    snprintf(ws, sizeof(ws), "%s/workspace", g_home);
    snprintf(db, sizeof(db), "%s%cedgeclaw.db", ws,
#ifdef _WIN32
             '\\'
#else
             '/'
#endif
    );
    test_mkdir_p(ws);

    write_file(keyhash, "v 1\nkdf pbkdf2-sha256\niter 600000\nsalt 00\nverify 00\n");
    char keyjson[256];
    snprintf(keyjson, sizeof(keyjson), "{\"api_key\":\"%sAAAA\",\"model\":\"m\"}", BC_SECRET_PREFIX);
    write_file(cfg, keyjson);

    /* Create a DB and hold the lock the way edc_state_store does: locking_mode=EXCLUSIVE
     * (default DELETE journal) plus a write, which keeps the exclusive file lock until close.
     * A probe on a separate read-only connection then gets SQLITE_BUSY => EDC_STORE_LOCKED.
     * WAL would not work here: WAL readers do not block on a writer. */
    sqlite3 *holder = NULL;
    bool locked = false;
    if (sqlite3_open(db, &holder) == SQLITE_OK)
    {
        sqlite3_exec(holder, "PRAGMA locking_mode=EXCLUSIVE; CREATE TABLE IF NOT EXISTS t(x);",
                     NULL, NULL, NULL);
        sqlite3_exec(holder, "INSERT INTO t VALUES(1);", NULL, NULL, NULL); /* takes the lock */
        locked = true;
    }

    char *reason = NULL;
    edc_recovery_kind kind = edc_recovery_classify_startup_failure(g_home, &reason);
    CHECK(kind == EDC_RECOVERY_NONE,
          "ciphertext config + locked DB -> NONE (not KEY, not a key failure)");
    if (reason)
    {
        CHECK(strstr(reason, "decrypt") == NULL, "reason does not blame decryption");
        CHECK(strstr(reason, "locked") != NULL, "reason names the lock as the real cause");
    }
    free(reason);

    if (locked)
    {
        sqlite3_exec(holder, "ROLLBACK;", NULL, NULL, NULL);
        sqlite3_close(holder);
    }
    remove(keyhash);
    remove(db);
    remove(cfg);

    /* Damaged DB (not a real database) is likewise not a key failure. */
    write_file(db, "this is not a sqlite database at all");
    reason = NULL;
    kind = edc_recovery_classify_startup_failure(g_home, &reason);
    CHECK(kind == EDC_RECOVERY_NONE, "ciphertext config + damaged DB -> NONE");
    CHECK(reason && strstr(reason, "damaged") != NULL, "reason names DB damage");
    free(reason);
    remove(db);

    /* NULL out_reason and NULL app_home must be tolerated (guards in the classifier). */
    /* config.json was removed above, so a NULL out_reason run classifies it as CONFIG; the
     * point here is only that passing NULL does not crash. */
    CHECK(edc_recovery_classify_startup_failure(g_home, NULL) == EDC_RECOVERY_CONFIG,
          "startup classifier tolerates NULL out_reason");
    CHECK(edc_recovery_classify_startup_failure(NULL, NULL) == EDC_RECOVERY_CONFIG,
          "startup classifier tolerates NULL app_home (no DB -> classifies config)");

    /* Fall-through: no DB file (MISSING) does not disprove a key failure, so a ciphertext key
     * is still classified as KEY through the byte-level classifier. */
    write_file(cfg, keyjson);
    reason = NULL;
    kind = edc_recovery_classify_startup_failure(g_home, &reason);
    CHECK(kind == EDC_RECOVERY_KEY, "no DB + ciphertext key -> KEY (falls through to classify_config)");
    free(reason);
    remove(cfg);
}

static void test_prepare_config_branch(void)
{
    printf("\n-- prepare(CONFIG) stages a healthy DB copy in scratch workspace --\n");
    /* Build a healthy DB as the "real" one. */
    char ws[600], db[640];
    snprintf(ws, sizeof(ws), "%s/workspace", g_home);
    snprintf(db, sizeof(db), "%s%cedgeclaw.db", ws,
#ifdef _WIN32
             '\\'
#else
             '/'
#endif
    );
    test_mkdir_p(ws);
    sqlite3 *h = NULL;
    if (sqlite3_open(db, &h) == SQLITE_OK)
    {
        sqlite3_exec(h, "CREATE TABLE t(x); INSERT INTO t VALUES(1);", NULL, NULL, NULL);
        sqlite3_close(h);
    }

    struct edc_recovery_plan plan;
    char *err = NULL;
    CHECK(edc_recovery_prepare(g_home, EDC_RECOVERY_CONFIG, "bad config", &plan, &err),
          "prepare(CONFIG) succeeded");
    if (!edc_recovery_prepare(g_home, EDC_RECOVERY_CONFIG, "bad config", &plan, &err))
    {
        free(err);
        return;
    }
    free(err);

    CHECK(plan.kind == EDC_RECOVERY_CONFIG, "plan kind is CONFIG");
    CHECK(plan.reason && strcmp(plan.reason, "bad config") == 0, "reason recorded in plan");

    /* The scratch workspace must contain a byte-for-byte copy of the healthy DB. */
    char scratch_db[1024];
    snprintf(scratch_db, sizeof(scratch_db), "%s%cworkspace%cedgeclaw.db",
             plan.scratch_home,
#ifdef _WIN32
             '\\', '\\'
#else
             '/', '/'
#endif
    );
    CHECK(exists(scratch_db), "scratch workspace has the DB copy");
    sqlite3 *s = NULL;
    int row = -1;
    if (sqlite3_open(scratch_db, &s) == SQLITE_OK)
    {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(s, "SELECT x FROM t", -1, &st, NULL) == SQLITE_OK &&
            sqlite3_step(st) == SQLITE_ROW)
            row = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
        sqlite3_close(s);
    }
    CHECK(row == 1, "the DB copy is readable (history preserved)");
    CHECK(!exists(plan.scratch_home) == false, "scratch home exists");

    /* For CONFIG damage, the real config.json is NOT copied into scratch (setup regenerates it). */
    char scratch_cfg[1024];
    snprintf(scratch_cfg, sizeof(scratch_cfg), "%s%cconfig.json", plan.scratch_home,
#ifdef _WIN32
             '\\'
#else
             '/'
#endif
    );
    CHECK(!exists(scratch_cfg), "scratch config not copied for CONFIG damage");

    edc_recovery_plan_free(&plan);
}

static void test_guidance_config_variant(void)
{
    printf("\n-- guidance for config/key damage --\n");
    struct edc_recovery_plan plan;
    memset(&plan, 0, sizeof(plan));
    plan.kind = EDC_RECOVERY_KEY;
    plan.reason = (char *)"key problem";
    plan.real_home = (char *)"/real/home";
    char *g = edc_recovery_guidance(&plan);
    CHECK(g != NULL, "guidance produced for KEY damage");
    if (g)
    {
        CHECK(strstr(g, "setup wizard") != NULL, "mentions the setup wizard");
        CHECK(strstr(g, "/real/home") != NULL, "names the real home");
        CHECK(strstr(g, "READ-ONLY") != NULL, "still marks files read-only");
        free(g);
    }

    /* DB guidance with null fields must not crash (fallback strings). */
    memset(&plan, 0, sizeof(plan));
    plan.kind = EDC_RECOVERY_DB;
    g = edc_recovery_guidance(&plan);
    CHECK(g && strstr(g, "(unknown)") != NULL, "DB guidance handles null paths");
    free(g);
}

static bool feed_confirm(const char *input)
{
    /* Redirect stdin via freopen (portable; assigning to `stdin` is not an lvalue on MSVC).
     * The answer file is rewritten per call; no later test needs the original stdin. */
    char path[700];
    snprintf(path, sizeof(path), "%s/confirm-input.txt", g_home);
    FILE *tmp = fopen(path, "wb");
    if (!tmp)
        return false;
    fputs(input, tmp);
    fclose(tmp);
    if (!freopen(path, "r", stdin))
        return false;
    return edc_recovery_confirm(EDC_RECOVERY_DB, "unit-test reason");
}

static void test_confirm_answers(void)
{
    printf("\n-- y/N confirmation --\n");
    CHECK(feed_confirm("y\n"), "lowercase y -> yes");
    CHECK(feed_confirm("Y\n"), "uppercase Y -> yes");
    CHECK(feed_confirm("yes\n"), "yes -> yes");
    CHECK(!feed_confirm("n\n"), "n -> no");
    CHECK(!feed_confirm("\n"), "empty line -> no");
    CHECK(feed_confirm("   y\n"), "leading whitespace then y -> yes");
}

int main(void)
{
    const char *base = getenv("TEST_TMPDIR");
    if (!base || !*base) base = getenv("TMPDIR");
    snprintf(g_home, sizeof(g_home), "%s/edc_test_recovery_extra_%" PRId64,
             (base && *base) ? base : "/tmp", (int64_t)getpid());

    test_rm_rf(g_home);
    test_mkdir_p(g_home);

    test_detect_null_and_empty();
    test_classify_variants();
    test_classify_locked_db_is_not_key_damage();
    test_prepare_config_branch();
    test_guidance_config_variant();
    test_confirm_answers();

    test_rm_rf(g_home);

    printf("\n=== %d passed, %d failed ===\n", g_passed, g_failed);
    return g_failed > 0 ? 1 : 0;
}
