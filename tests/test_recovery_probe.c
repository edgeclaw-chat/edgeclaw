/* test_recovery_probe: the read-only DB health classification that gates recovery mode.
 *
 * edc_state_store_probe() must answer "is this database healthy / missing / damaged / locked"
 * WITHOUT opening the file for writing or creating anything. These are the exact cases the
 * startup path needs to distinguish: a first run (missing -> normal startup) must never be
 * routed to recovery, while a wiped page 1 (the signature from the field failure) must be.
 */

#include "edc_state_store.h"
#include "test_fs_util.h"

#include "sqlite3.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failed = 0;
static int g_passed = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { fprintf(stderr, "    FAIL: %s\n", msg); g_failed++; } \
    else { printf("    ok: %s\n", msg); g_passed++; } \
} while (0)

static char g_dir[512];

static char *db_path(void)
{
    static char p[600];
    snprintf(p, sizeof(p), "%s/edgeclaw.db", g_dir);
    return p;
}

/* Build a healthy SQLite file with the sqlite3 C API directly -- the probe must not depend
 * on the state store being openable for the test to set up its fixture. */
static void make_healthy_db(void)
{
    sqlite3 *db = NULL;
    if (sqlite3_open(db_path(), &db) == SQLITE_OK)
    {
        sqlite3_exec(db,
                     "PRAGMA journal_mode=WAL;"
                     "CREATE TABLE IF NOT EXISTS tasks(id INTEGER PRIMARY KEY, description TEXT);"
                     "CREATE TABLE IF NOT EXISTS sessions(id INTEGER PRIMARY KEY);",
                     NULL, NULL, NULL);
        sqlite3_close(db);
    }
}

static void test_missing_is_not_recovery(void)
{
    printf("\n-- missing file -> EDC_STORE_MISSING --\n");
    char err[256];
    edc_store_health h = edc_state_store_probe(db_path(), err, sizeof(err));
    CHECK(h == EDC_STORE_MISSING, "a never-created DB is MISSING (normal first run)");
    CHECK(err[0] != '\0', "missing case still returns a human-readable reason");
}

static void test_healthy_is_ok(void)
{
    printf("\n-- healthy DB -> EDC_STORE_OK --\n");
    make_healthy_db();
    char err[256];
    edc_store_health h = edc_state_store_probe(db_path(), err, sizeof(err));
    CHECK(h == EDC_STORE_OK, "a valid DB probes OK");
}

static void test_wiped_page1_is_not_db(void)
{
    printf("\n-- zeroed page 1 -> EDC_STORE_NOT_DB --\n");
    /* Fresh healthy DB, then zero exactly the first 4096 bytes (page 1), leaving page 2+
     * intact -- the exact signature from the field failure. */
    char wipepath[600];
    snprintf(wipepath, sizeof(wipepath), "%s/wipe.db", g_dir);
    sqlite3 *db = NULL;
    if (sqlite3_open(wipepath, &db) == SQLITE_OK)
    {
        sqlite3_exec(db, "CREATE TABLE tasks(id INTEGER); INSERT INTO tasks VALUES(1);",
                     NULL, NULL, NULL);
        sqlite3_close(db);
    }
    /* Wipe page 1 in pure C (no `dd`: unavailable on Windows). */
    {
        FILE *w = fopen(wipepath, "r+b");
        if (w)
        {
            unsigned char zeros[4096] = {0};
            fwrite(zeros, 1, sizeof(zeros), w);
            fclose(w);
        }
        else
        {
            fprintf(stderr, "    (warning: could not open db to wipe page 1)\n");
        }
    }

    char err[256];
    edc_store_health h = edc_state_store_probe(wipepath, err, sizeof(err));
    CHECK(h == EDC_STORE_NOT_DB, "a zeroed first page classifies as NOT_DB");

    /* The probe must not have silently repaired or recreated anything. */
    FILE *f = fopen(wipepath, "rb");
    CHECK(f != NULL, "probe did not remove the damaged file");
    if (f)
    {
        unsigned char head[16] = {0};
        size_t n = fread(head, 1, sizeof(head), f);
        fclose(f);
        CHECK(n == 16 && head[0] == 0, "damaged header is still zeroed after probe");
    }
}

static void test_garbage_is_not_db(void)
{
    printf("\n-- random garbage -> NOT_DB or CORRUPT (never OK) --\n");
    char garbage[600];
    snprintf(garbage, sizeof(garbage), "%s/garbage.db", g_dir);
    FILE *g = fopen(garbage, "wb");
    if (g)
    {
        fputs("this is not a sqlite database at all", g);
        fclose(g);
    }
    else
    {
        fprintf(stderr, "    (warning: could not write garbage file)\n");
    }
    edc_store_health h = edc_state_store_probe(garbage, NULL, 0);
    CHECK(h == EDC_STORE_NOT_DB || h == EDC_STORE_CORRUPT,
          "garbage is classified as damage, not healthy");
    CHECK(h != EDC_STORE_OK && h != EDC_STORE_MISSING,
          "garbage is neither OK nor MISSING");
}

static void test_probe_accepts_null_err(void)
{
    printf("\n-- err buffer is optional --\n");
    char p[600];
    snprintf(p, sizeof(p), "%s/none.db", g_dir);
    edc_store_health h = edc_state_store_probe(p, NULL, 0);
    CHECK(h == EDC_STORE_MISSING, "probe works with a NULL err buffer");
}

static void test_probe_error_and_corrupt(void)
{
    printf("\n-- null/empty path and non-header corruption --\n");
    char err[256];
    CHECK(edc_state_store_probe(NULL, err, sizeof(err)) == EDC_STORE_ERROR,
          "NULL path -> ERROR");
    CHECK(err[0] != '\0', "NULL path sets a reason");
    CHECK(edc_state_store_probe("", err, sizeof(err)) == EDC_STORE_ERROR,
          "empty path -> ERROR");

    /* A directory cannot be opened as a DB -> ERROR (open failure branch). */
    CHECK(edc_state_store_probe(g_dir, err, sizeof(err)) == EDC_STORE_ERROR,
          "a directory path -> ERROR (open fails)");

    /* Corruption BELOW page 1: keep the SQLite magic, overwrite page 2+ with garbage.
     * quick_check runs but reports damage -> CORRUPT (not NOT_DB). */
    char p[600];
    snprintf(p, sizeof(p), "%s/corrupt-body.db", g_dir);
    sqlite3 *db = NULL;
    if (sqlite3_open(p, &db) == SQLITE_OK)
    {
        sqlite3_exec(db, "PRAGMA journal_mode=DELETE;"
                         "CREATE TABLE t(a,b,c,d);"
                         "INSERT INTO t VALUES(1,2,3,4);", NULL, NULL, NULL);
        sqlite3_close(db);
    }
    FILE *f = fopen(p, "r+b");
    if (f)
    {
        fseek(f, 4096, SEEK_SET);
        for (int i = 0; i < 8192; i++)
            fputc((i * 37 + 11) & 0xff, f);
        fclose(f);
    }
    edc_store_health h = edc_state_store_probe(p, err, sizeof(err));
    CHECK(h == EDC_STORE_CORRUPT || h == EDC_STORE_NOT_DB,
          "corruption below page 1 -> CORRUPT or NOT_DB (never OK)");
    CHECK(h != EDC_STORE_OK, "a damaged body never probes OK");
}

int main(void)
{
    const char *base = getenv("TEST_TMPDIR");
    if (!base || !*base)
        base = getenv("TMPDIR");
    snprintf(g_dir, sizeof(g_dir), "%s/edc_test_recovery_probe_%" PRId64,
             (base && *base) ? base : "/tmp", (int64_t)getpid());

    test_rm_rf(g_dir);
    test_mkdir_p(g_dir);

    test_missing_is_not_recovery();
    test_healthy_is_ok();
    test_wiped_page1_is_not_db();
    test_garbage_is_not_db();
    test_probe_accepts_null_err();
    test_probe_error_and_corrupt();

    test_rm_rf(g_dir);

    printf("\n=== %d passed, %d failed ===\n", g_passed, g_failed);
    return g_failed > 0 ? 1 : 0;
}
