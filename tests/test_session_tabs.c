/* test_session_tabs: the v23 is_open flag and the tab lifecycle built on it.
 *
 * A closed session keeps every message and task but stops being a tab; it can be reopened
 * with /session open, or reached by the B-scheme /session switch which reopens a closed
 * session automatically. This test drives the store + manager directly (the command layer's
 * reply text is covered by the command tests) and asserts the part that loses data if wrong:
 * that close preserves the row and reopen restores the very same session.
 *
 * Red checks that motivated each assertion:
 *   - default is_open=1 on a fresh store  -> no tab would show for a new user
 *   - close keeps the row                 -> a naive close/delete would lose the conversation
 *   - list_open_sessions filters closed   -> a closed tab would still be drawn
 *   - B-scheme switch reopens             -> switching to a closed session would say "not found"
 *   - last tab cannot close               -> the UI would end up with zero tabs
 *   - is_open survives a manager rebuild  -> an in-memory-only flag would forget tabs on restart
 */

#include "edc_compat.h"
#include "edc_config.h"
#include "edc_session.h"
#include "edc_session_manager.h"
#include "edc_state_store.h"
#include "edc_task.h" /* edc_id_str */
#include "log.h"
#include "sds.h"
#include <signal.h>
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
    test_tmp_template(buf, cap, "edc_tabs_test");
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

static int open_count(void)
{
    struct edc_session_row *rows = NULL;
    int n = 0;
    if (!edc_state_store_list_open_sessions(&rows, &n))
        return -1;
    edc_session_rows_free(rows, n);
    return n;
}

static bool row_is_open(int64_t id)
{
    struct edc_session_row *rows = NULL;
    int n = 0;
    bool found = false;
    if (!edc_state_store_list_sessions(&rows, &n))
        return false;
    for (int i = 0; i < n; i++)
        if (rows[i].session_id == id)
        {
            found = rows[i].is_open;
            break;
        }
    edc_session_rows_free(rows, n);
    return found;
}

/* 1. A fresh workspace's default session is open (new sessions must show a tab). */
static void test_fresh_default_open(void)
{
    log_info("  TEST: fresh default session is open");
    char ws[256];
    make_workspace(ws, sizeof ws);
    struct edc_config *cfg = make_config(ws);
    struct edc_session_manager *sm = edc_session_manager_new(cfg);
    CHECK(sm != NULL, "manager created");
    struct edc_session *def = sm ? edc_session_manager_get_active(sm) : NULL;
    CHECK(def != NULL, "default session exists");
    CHECK(open_count() == 1, "exactly one open tab on a fresh store");
    CHECK(def && row_is_open(def->session_id), "the default session is open");
    edc_session_manager_free(sm);
    edc_config_free(cfg);
    wipe_workspace(ws);
}

/* 2. close keeps the row and its data, removes the tab, reopen restores the same session. */
static void test_close_keeps_data(void)
{
    log_info("  TEST: close preserves the session, reopen restores it");
    char ws[256];
    make_workspace(ws, sizeof ws);
    struct edc_config *cfg = make_config(ws);
    struct edc_session_manager *sm = edc_session_manager_new(cfg);
    struct edc_session *b = edc_session_manager_create_ex(sm, "work", NULL);
    CHECK(b != NULL, "session 'work' created");
    if (!b)
        goto done;
    const int64_t bid = b->session_id;
    char idbuf[64];
    snprintf(idbuf, sizeof idbuf, "%" PRId64, bid);
    CHECK(open_count() == 2, "two open tabs after creating 'work'");

    CHECK(edc_session_manager_close(sm, "work"), "close 'work' succeeded");
    CHECK(sm->session_count == 1, "one tab remains in memory");
    CHECK(edc_session_manager_find(sm, "work") == NULL, "closed session is not a tab");
    CHECK(!row_is_open(bid), "closed session row has is_open=0");
    CHECK(edc_state_store_has_session(bid), "closed session row still exists (data preserved)");
    CHECK(open_count() == 1, "list_open_sessions excludes the closed one");

    struct edc_session *again = edc_session_manager_open(sm, idbuf);
    CHECK(again != NULL, "reopen by id succeeded");
    CHECK(again && again->session_id == bid, "reopen restored the SAME session id");
    CHECK(open_count() == 2, "reopen adds the tab back");
done:
    edc_session_manager_free(sm);
    edc_config_free(cfg);
    wipe_workspace(ws);
}

/* 3. B scheme: switch to a closed session reopens it and lands there. */
static void test_switch_reopens(void)
{
    log_info("  TEST: /session switch reopens a closed session (B scheme)");
    char ws[256];
    make_workspace(ws, sizeof ws);
    struct edc_config *cfg = make_config(ws);
    struct edc_session_manager *sm = edc_session_manager_new(cfg);
    struct edc_session *b = edc_session_manager_create_ex(sm, "closed", NULL);
    CHECK(b != NULL, "session 'closed' created");
    if (!b)
        goto done;
    const int64_t bid = b->session_id;
    CHECK(edc_session_manager_close(sm, "closed"), "closed it");
    CHECK(edc_session_manager_find(sm, "closed") == NULL, "not a tab before switch");

    CHECK(edc_session_manager_switch(sm, "closed"), "switch to closed session succeeds");
    struct edc_session *active = edc_session_manager_get_active(sm);
    CHECK(active && active->session_id == bid, "switch landed on the reopened session");
    CHECK(row_is_open(bid), "switch reopened the tab (is_open=1)");
    CHECK(open_count() == 2, "reopened tab is present");

    CHECK(!edc_session_manager_switch(sm, "does-not-exist"), "switch to a genuinely absent session fails");
done:
    edc_session_manager_free(sm);
    edc_config_free(cfg);
    wipe_workspace(ws);
}

/* 4. The last open tab cannot be closed. */
static void test_last_tab_stays(void)
{
    log_info("  TEST: the last tab cannot be closed");
    char ws[256];
    make_workspace(ws, sizeof ws);
    struct edc_config *cfg = make_config(ws);
    struct edc_session_manager *sm = edc_session_manager_new(cfg);
    CHECK(!edc_session_manager_close(sm, "default"), "closing the only tab is refused");
    CHECK(sm->session_count == 1, "still one tab");
    CHECK(open_count() == 1, "still one open row");
    edc_session_manager_free(sm);
    edc_config_free(cfg);
    wipe_workspace(ws);
}

/* 4b. /session list must show CLOSED sessions too, else the user cannot discover what to open.
 * Regression: after load() was changed to load only open sessions, list() iterated the in-memory
 * tab array and closed sessions vanished from it. */
static void test_list_shows_closed(void)
{
    log_info("  TEST: /session list still lists closed sessions");
    char ws[256];
    make_workspace(ws, sizeof ws);
    struct edc_config *cfg = make_config(ws);
    struct edc_session_manager *sm = edc_session_manager_new(cfg);
    struct edc_session *b = edc_session_manager_create_ex(sm, "hidden", NULL);
    CHECK(b != NULL, "session 'hidden' created");
    if (b)
        CHECK(edc_session_manager_close(sm, "hidden"), "closed its tab");

    sds listing = edc_session_manager_list(sm);
    CHECK(listing != NULL, "list produced");
    CHECK(listing && strstr(listing, "**hidden**") != NULL, "the closed session is still listed");
    CHECK(listing && strstr(listing, "closed") != NULL, "and marked as closed/reopenable");
    sdsfree(listing);
    edc_session_manager_free(sm);
    edc_config_free(cfg);
    wipe_workspace(ws);
}

/* 5. A closed tab stays closed across a manager rebuild (persisted, not just in memory). */
static void test_persists_across_rebuild(void)
{
    log_info("  TEST: is_open survives a manager rebuild");
    char ws[256];
    make_workspace(ws, sizeof ws);
    struct edc_config *cfg = make_config(ws);
    struct edc_session_manager *sm = edc_session_manager_new(cfg);
    struct edc_session *b = edc_session_manager_create_ex(sm, "gone", NULL);
    CHECK(b != NULL, "session 'gone' created");
    const int64_t bid = b ? b->session_id : 0;
    if (b)
        CHECK(edc_session_manager_close(sm, "gone"), "closed 'gone'");
    edc_session_manager_free(sm);

    struct edc_session_manager *sm2 = edc_session_manager_new(cfg);
    CHECK(sm2 != NULL, "manager rebuilt on the same store");
    CHECK(sm2 && sm2->session_count == 1, "only the open tab is loaded after rebuild");
    CHECK(edc_session_manager_find(sm2, "gone") == NULL, "closed session is not loaded");
    CHECK(bid > 0 && !row_is_open(bid), "row is still closed on disk");
    edc_session_manager_free(sm2);
    edc_config_free(cfg);
    wipe_workspace(ws);
}

int main(void)
{
    test_fresh_default_open();
    test_close_keeps_data();
    test_switch_reopens();
    test_list_shows_closed();
    test_last_tab_stays();
    test_persists_across_rebuild();
    printf("\n%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
