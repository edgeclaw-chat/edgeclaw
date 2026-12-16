/* test_keybindings: the v24 keybindings table and its CRUD.
 *
 * The keymap is user-configurable and persisted in the state DB. What this test protects:
 *   - fresh databases are seeded with the full built-in table (else the TUI has no bindings)
 *   - set() stores an override marked non-default
 *   - the DB UNIQUE(scope,chord) index rejects a second action on the same chord (no silent
 *     shadowing of one binding by another)
 *   - reset() removes overrides and restores the built-in chord
 *   - the built-in default table itself has unique (scope,chord) pairs (a bad default would make
 *     seeding fail midway and leave the keymap half-built)
 */

#include "edc_compat.h"
#include "edc_config.h"
#include "edc_session.h"
#include "edc_session_manager.h"
#include "edc_state_store.h"
#include "log.h"
#include "sds.h"
#include <signal.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "test_fs_util.h"

volatile sig_atomic_t _run_loop = 1;

static int g_passed = 0, g_failed = 0;
#define CHECK(c, m)                                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(c))                                                                                                      \
        {                                                                                                              \
            log_error("    FAIL: %s", m);                                                                             \
            g_failed++;                                                                                                \
        }                                                                                                              \
        else                                                                                                           \
            g_passed++;                                                                                                \
    } while (0)

static struct edc_config *make_config(const char *workspace)
{
    struct edc_config *cfg = g_new0(struct edc_config, 1);
    cfg->workspace = sdsnew(workspace);
    return cfg;
}

static void make_workspace(char *buf, size_t cap)
{
    test_tmp_template(buf, cap, "edc_keybind_test");
    if (!mkdtemp(buf))
    {
        perror("mkdtemp");
        exit(2);
    }
}

static void wipe_workspace(const char *ws)
{
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", ws);
    test_sh(cmd);
}

static int list_count(void)
{
    struct edc_keybinding_row *rows = NULL;
    int n = 0;
    if (!edc_state_store_keybinding_list(&rows, &n))
        return -1;
    edc_keybinding_rows_free(rows, n);
    return n;
}

static const struct edc_keybinding_row *find_row(struct edc_keybinding_row *rows, int n, const char *action)
{
    for (int i = 0; i < n; i++)
        if (strcmp(rows[i].action_id, action) == 0)
            return &rows[i];
    return NULL;
}

static long long sql_int(const char *sql)
{
    sqlite3 *db = edc_state_store_handle();
    if (!db)
        return -1;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
        return -1;
    long long v = -1;
    if (sqlite3_step(st) == SQLITE_ROW)
        v = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return v;
}

/* 1. The built-in default table is internally consistent. */
static void test_defaults_valid(void)
{
    log_info("  TEST: built-in default table is unique on (scope,chord)");
    int n = 0;
    const struct edc_keybinding_default *defs = edc_keybinding_defaults(&n);
    CHECK(n > 0, "defaults are not empty");
    bool unique = true;
    for (int i = 0; i < n && unique; i++)
        for (int j = i + 1; j < n; j++)
            if (strcmp(defs[i].scope, defs[j].scope) == 0 && strcmp(defs[i].chord, defs[j].chord) == 0)
            {
                unique = false;
                break;
            }
    CHECK(unique, "no duplicate (scope,chord) in defaults");
}

/* 2. A fresh database is seeded with the whole default keymap. */
static void test_fresh_seeded(void)
{
    log_info("  TEST: fresh database is seeded with all defaults");
    char ws[256];
    make_workspace(ws, sizeof ws);
    struct edc_config *cfg = make_config(ws);
    struct edc_session_manager *sm = edc_session_manager_new(cfg);
    CHECK(sm != NULL, "manager/store created");
    int n_defaults = 0;
    edc_keybinding_defaults(&n_defaults);
    CHECK(list_count() == n_defaults, "fresh store has exactly the default row count");
    CHECK(sql_int("SELECT count(*) FROM keybindings WHERE is_default=1") == n_defaults,
          "all fresh rows are marked default");
    edc_session_manager_free(sm);
    edc_config_free(cfg);
    wipe_workspace(ws);
}

/* 3/4/5. set override, UNIQUE conflict, reset. */
static void test_crud(void)
{
    log_info("  TEST: set / conflict / reset");
    char ws[256];
    make_workspace(ws, sizeof ws);
    struct edc_config *cfg = make_config(ws);
    struct edc_session_manager *sm = edc_session_manager_new(cfg);
    CHECK(sm != NULL, "manager/store created");

    /* Override session.next in the normal scope. */
    CHECK(edc_state_store_keybinding_set("session.next", "<C-J>", "normal", true), "set override accepted");
    struct edc_keybinding_row *rows = NULL;
    int n = 0;
    CHECK(edc_state_store_keybinding_list(&rows, &n), "list succeeds");
    const struct edc_keybinding_row *r = find_row(rows, n, "session.next");
    CHECK(r && strcmp(r->chord, "<C-J>") == 0, "override chord stored");
    CHECK(r && !r->is_default, "override row is marked non-default");
    CHECK(sql_int("SELECT count(*) FROM keybindings WHERE is_default=0") == 1, "exactly one override row");
    edc_keybinding_rows_free(rows, n);

    /* Collision: bind another action to the SAME chord+scope -> UNIQUE rejects. */
    CHECK(!edc_state_store_keybinding_set("session.prev", "<C-J>", "normal", true),
          "duplicate (scope,chord) is rejected");

    /* Same chord in a DIFFERENT scope is allowed (vim mode-scoped binding). */
    CHECK(edc_state_store_keybinding_set("session.prev", "<C-J>", "palette", true),
          "same chord in a different scope is allowed");

    /* reset one action: session.next goes back to its default; the palette override stays. */
    CHECK(edc_state_store_keybinding_reset("session.next") == 1, "reset removes exactly one override");
    rows = NULL;
    n = 0;
    edc_state_store_keybinding_list(&rows, &n);
    r = find_row(rows, n, "session.next");
    CHECK(r && strcmp(r->chord, "<C-PageDown>") == 0, "reset restored the default chord");
    CHECK(r && r->is_default, "reset row is marked default again");
    edc_keybinding_rows_free(rows, n);

    /* reset all: no overrides remain. */
    CHECK(edc_state_store_keybinding_reset(NULL) == 1, "reset-all removes the remaining override");
    CHECK(sql_int("SELECT count(*) FROM keybindings WHERE is_default=0") == 0, "no override rows after reset-all");

    edc_session_manager_free(sm);
    edc_config_free(cfg);
    wipe_workspace(ws);
}

int main(void)
{
    test_defaults_valid();
    test_fresh_seeded();
    test_crud();
    printf("\n%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
