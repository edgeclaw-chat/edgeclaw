/* Session-id uniqueness.
 *
 * A session id must never be reused. The id keys the session's on-disk state
 * directory (<workspace>/<id>) and its rows in the shared database, so if
 * /session remove is followed by /session new handing out the same id, the new
 * session lands on the removed one's directory and cross-session task lookups
 * resolve to the wrong owner.
 *
 * Ids are issued from a monotonic high-water persisted in <workspace>/.session_seq
 * and seeded (for pre-existing workspaces) from the ids in sessions.json plus
 * the session directories already on disk, including ones left behind by
 * removed sessions.
 */

#include "edc_compat.h"
#include "sqlite3.h"
#include <cJSON.h>
#include "edc_task.h"  /* edc_id_str() */
#include "edc_config.h"
#include "edc_session.h"
#include "edc_session_manager.h"
#include "edc_state_store.h" /* edc_state_store_has_session: "the dropped row is really gone" */
#include "log.h"
#include "sds.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "test_fs_util.h"

/* Stub: referenced transitively by the shell/command layer. */
volatile sig_atomic_t _run_loop = 1;

static int test_failed = 0;
static int test_passed = 0;

#define TEST(name)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        log_info("  TEST: %s", name);                                                                                  \
    } while (0)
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

static struct edc_config *make_config(const char *workspace)
{
    struct edc_config *cfg = g_new0(struct edc_config, 1);
    cfg->workspace = sdsnew(workspace);
    return cfg;
}

static void make_workspace(char *buf, size_t cap)
{
        test_tmp_template(buf, cap, "edc_sid_test");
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

/* Numeric suffix of an "s<N>" / "sess-<N>" id; -1 when it is not that shape. */
/* The id is a number now (INTEGER PRIMARY KEY AUTOINCREMENT), so "the number in it" is
 * the value itself. Kept as a function so the assertions below still read as
 * "B's number is beyond A's". */
static long long sid_num(int64_t id)
{
    return (long long)id;
}

static bool dir_exists(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

/* ── 1. Two sessions get distinct ids and directories ────────────────────── */
static void test_ids_advance(void)
{
    TEST("sessions created in one run get distinct, increasing ids");
    char ws[256];
    make_workspace(ws, sizeof(ws));

    struct edc_config *cfg = make_config(ws);
    struct edc_session_manager *sm = edc_session_manager_new(cfg);
    CHECK(sm != NULL, "manager created");

    struct edc_session *a = edc_session_manager_get_active(sm);
    CHECK(a != NULL, "default session exists");
    struct edc_session *b = edc_session_manager_create_ex(sm, "B", NULL);
    CHECK(b != NULL, "session B created");

    CHECK(a && b && a->session_id != b->session_id, "A and B have different ids");
    CHECK(a && b && strcmp(a->history_dir, b->history_dir) != 0, "A and B use different directories");
    CHECK(a && b && sid_num(b->session_id) > sid_num(a->session_id), "B's id is beyond A's");

    edc_session_manager_free(sm);
    edc_config_free(cfg);
    wipe_workspace(ws);
}

/* ── 2. Removing a session does not free its id for reuse (same run) ─────── */
static void test_no_reuse_after_remove(void)
{
    TEST("a removed session's id is not handed out again");
    char ws[256];
    make_workspace(ws, sizeof(ws));

    struct edc_config *cfg = make_config(ws);
    struct edc_session_manager *sm = edc_session_manager_new(cfg);
    CHECK(sm != NULL, "manager created");

    struct edc_session *b = edc_session_manager_create_ex(sm, "B", NULL);
    CHECK(b != NULL, "session B created");
    char removed_id[64] = {0};
    char removed_dir[512] = {0};
    if (b)
    {
        snprintf(removed_id, sizeof(removed_id), "%s", edc_id_str(b->session_id));
        snprintf(removed_dir, sizeof(removed_dir), "%s", b->history_dir);
    }

    CHECK(edc_session_manager_stop(sm, removed_id), "B removed");

    struct edc_session *c = edc_session_manager_create_ex(sm, "C", NULL);
    CHECK(c != NULL, "session C created");
    CHECK(c && strcmp(edc_id_str(c->session_id), removed_id) != 0,
          "C does not reuse the removed id");
    CHECK(c && strcmp(c->history_dir, removed_dir) != 0, "C does not land on the removed directory");

    edc_session_manager_free(sm);
    edc_config_free(cfg);
    wipe_workspace(ws);
}

/* ── 3. The removed max id survives a restart (not recomputed) ───────────── */
static void test_no_reuse_across_restart(void)
{
    TEST("a restart does not go back and reuse a removed id");
    char ws[256];
    make_workspace(ws, sizeof(ws));

    struct edc_config *cfg = make_config(ws);

    struct edc_session_manager *sm = edc_session_manager_new(cfg);
    CHECK(sm != NULL, "first manager created");
    struct edc_session *b = edc_session_manager_create_ex(sm, "B", NULL);
    CHECK(b != NULL, "session B created");
    char removed_id[64] = {0};
    if (b)
        snprintf(removed_id, sizeof(removed_id), "%s", edc_id_str(b->session_id));
    CHECK(edc_session_manager_stop(sm, removed_id), "B removed");
    edc_session_manager_free(sm);

    /* Restart: a fresh manager on the same workspace. With ids derived from the
     * surviving sessions' max+1, B's id would be recomputed and handed out. */
    struct edc_session_manager *sm2 = edc_session_manager_new(cfg);
    CHECK(sm2 != NULL, "restarted manager created");
    struct edc_session *c = edc_session_manager_create_ex(sm2, "C", NULL);
    CHECK(c != NULL, "session C created after restart");
    CHECK(c && strcmp(edc_id_str(c->session_id), removed_id) != 0,
          "C does not reuse the removed id after restart");
    CHECK(c && (long long)c->session_id > strtoll(removed_id + (removed_id[0] == 's' ? 1 : 0), NULL, 10),
          "C's id is beyond the removed one");

    edc_session_manager_free(sm2);
    edc_config_free(cfg);
    wipe_workspace(ws);
}

/* ── 3b. A removed session stays removed across a restart ────────────────────
 *
 * Regression for: "/session remove X, restart, and X is back in /session list".
 * stop() used to drop X from the in-memory array only; its sessions row survived, so the
 * next manager load() rebuilt the tab. The remove must delete the row (CASCADE takes the
 * groups/tasks), and the survivor list after restart must not contain X. */
static void test_removed_session_stays_gone_across_restart(void)
{
    TEST("a removed session is not resurrected by the next restart");
    char ws[256];
    make_workspace(ws, sizeof(ws));

    struct edc_config *cfg = make_config(ws);
    struct edc_session_manager *sm = edc_session_manager_new(cfg);
    CHECK(sm != NULL, "manager created");

    struct edc_session *worker = edc_session_manager_create_ex(sm, "worker", NULL);
    CHECK(worker != NULL, "worker session created");
    int64_t worker_id = worker ? worker->session_id : 0;

    CHECK(edc_session_manager_stop(sm, "worker"), "worker removed");
    CHECK(edc_session_manager_find(sm, "worker") == NULL, "worker gone from the manager immediately");
    CHECK(!edc_state_store_has_session(worker_id), "worker's row is deleted from the store at remove time");

    edc_session_manager_free(sm);

    /* Restart on the same workspace: load() reads the sessions table. */
    struct edc_session_manager *sm2 = edc_session_manager_new(cfg);
    CHECK(sm2 != NULL, "restarted manager created");
    CHECK(edc_session_manager_find(sm2, "worker") == NULL, "worker is NOT in the list after restart");
    CHECK(edc_session_manager_index_of(sm2, "worker") == -1, "and has no index after restart");
    CHECK(edc_session_manager_get_active(sm2) != NULL, "a session is still active after restart");

    sds listing = edc_session_manager_list(sm2);
    CHECK(listing && strstr(listing, "worker") == NULL, "/session list after restart does not show worker");
    sdsfree(listing);

    edc_session_manager_free(sm2);
    edc_config_free(cfg);
    wipe_workspace(ws);
}

/* ── 4b. The allocation loop: an id whose directory is taken is given back ─────
 *
 * edc_session_manager_create_ex allocates a row, checks that <ws>/<id> is free, and — when
 * it is not — calls edc_state_store_delete_session() to give the id back before asking for
 * the next one. That call is the only reason a removed session's leftover directory cannot
 * hand its transcript to a new session, and until now nothing exercised it.
 *
 * The trigger has to be built deliberately. AUTOINCREMENT hands out max+1 and never
 * reuses, so "an orphan directory exists somewhere" is not enough — the directory has to be
 * for the id the NEXT insert will receive. The version of this case that pre-created "s7"
 * could not collide (the first session already owns id 1, so the next insert asks for 2)
 * and asserted `id != 7`, which was true for the wrong reason.
 *
 * Note the directory is NOT removed afterwards — that is the point of the guard: /session
 * remove deletes the row but leaves <ws>/<id> behind on disk. */
static void test_taken_directory_gives_the_id_back(void)
{
    TEST("an id whose directory is already taken is dropped, and the next one is used");
    char ws[256];
    make_workspace(ws, sizeof(ws));

    struct edc_config *cfg = make_config(ws);
    struct edc_session_manager *sm = edc_session_manager_new(cfg);
    CHECK(sm != NULL, "manager created");

    /* The default session owns the first id; the next insert will ask for the one after. */
    struct edc_session *first = edc_session_manager_get_active(sm);
    CHECK(first != NULL, "the default session exists");
    const int64_t taken_id = first ? first->session_id + 1 : 2;

    char taken_dir[600];
    snprintf(taken_dir, sizeof(taken_dir), "%s/%lld", ws, (long long)taken_id);
    CHECK(dir_exists(taken_dir) == false, "the directory we are about to squat on is free");
    CHECK(mkdir(taken_dir, 0755) == 0, "squatted on the directory of the next id");

    struct edc_session *c = edc_session_manager_create_ex(sm, "C", NULL);
    CHECK(c != NULL, "the session was still created");
    CHECK(c && c->session_id == taken_id + 1,
          "it landed on the id AFTER the taken one (the loop asked for the next)");
    /* The directory itself is created on first save, not here, so what can be asserted is
     * that history_dir names the id that survived. history_dir is a NORMALISED path
     * (edc_path_norm: the platform's separator), so the expectation is spelled the same way
     * rather than with a hand-built "ws/id" string that only matches on POSIX. */
    char expect_dir[600];
    snprintf(expect_dir, sizeof(expect_dir), "%s/%lld", ws, (long long)(taken_id + 1));
#if defined(_WIN32)
    for (char *q = expect_dir; *q; q++)
        if (*q == '/')
            *q = '\\';
#endif
    CHECK(c && c->history_dir && strcmp(c->history_dir, expect_dir) == 0, "and its history_dir names that id");

    /* The strong half: the squatted id's ROW is gone, not merely skipped. If the loop just
     * ignored it, an orphan row with no owner would be left in the database. */
    CHECK(!edc_state_store_has_session(taken_id), "the dropped id has no row left behind");
    CHECK(edc_state_store_has_session(c ? c->session_id : 0), "the surviving id does have one");
    CHECK(dir_exists(taken_dir), "the squatted directory is untouched (it holds the old transcript)");

    edc_session_manager_free(sm);
    edc_config_free(cfg);
    wipe_workspace(ws);
}

/* ── 4. A leftover directory elsewhere does not block creation ───────────── */
static void test_orphan_dir_seeding(void)
{
    TEST("a stale session directory elsewhere does not disturb a new session");
    char ws[256];
    make_workspace(ws, sizeof(ws));

    struct edc_config *cfg = make_config(ws);
    struct edc_session_manager *sm = edc_session_manager_new(cfg);
    CHECK(sm != NULL, "manager created");
    edc_session_manager_free(sm);

    /* Simulate a workspace that has been used before: a removed session whose directory is
     * still on disk but no longer in the index. The id is deliberately NOT the one the next
     * insert will receive — the collision case is the point of
     * test_taken_directory_gives_the_id_back, and this case is the benign one: the leftover
     * is somewhere else and must cost nothing. */
    char orphan[512];
    snprintf(orphan, sizeof(orphan), "%s/s7", ws);
    CHECK(mkdir(orphan, 0755) == 0, "a stale session directory exists");

    struct edc_session_manager *sm2 = edc_session_manager_new(cfg);
    CHECK(sm2 != NULL, "manager created on the used workspace");
    struct edc_session *c = edc_session_manager_create_ex(sm2, "C", NULL);
    CHECK(c != NULL, "session C created");
    CHECK(c && c->session_id != 7, "C did not land on the stale directory's name");
    CHECK(c && !dir_exists(c->history_dir),
          "C's directory was not already occupied (creation does not reuse a name)");
    CHECK(dir_exists(orphan), "the stale directory was left alone");

    edc_session_manager_free(sm2);
    edc_config_free(cfg);
    wipe_workspace(ws);
}

/* ── 5. /session list shows counts for never-opened sessions ─────────────────
 *
 * Regression for: "session list reports 0 messages for sessions that were not opened".
 * load() gives every session an in-memory shell with NO task tree (state_loaded == false), so
 * edc_session_get_message_count() -- which walks that tree -- returns 0 for all but the active
 * session. The count for an unopened session must come from the store. Seed a persisted message
 * with raw SQL, bring up a fresh manager (so no session is loaded), and check the listing. */
static void test_list_counts_unopened_session(void)
{
    TEST("/session list reports stored message counts for unopened sessions");
    char ws[256];
    make_workspace(ws, sizeof(ws));

    struct edc_config *cfg = make_config(ws);
    struct edc_session_manager *sm = edc_session_manager_new(cfg);
    CHECK(sm != NULL, "manager created");
    struct edc_session *s = edc_session_manager_get_active(sm);
    CHECK(s != NULL, "default session exists");
    const int64_t sid = s ? s->session_id : 0;
    CHECK(edc_session_manager_create_ex(sm, "worker", NULL) != NULL, "worker session created");
    edc_session_manager_free(sm);

    /* Persist three messages for the default session directly in the store, so the next
     * manager load sees a populated messages table but an empty in-memory tree. */
    sqlite3 *db = edc_state_store_handle();
    CHECK(db != NULL, "state store handle available");
    if (db)
    {
        int64_t task_id = 0;
        CHECK(edc_state_store_insert_task_new(sid, 0, &task_id), "seed task inserted");
        CHECK(edc_state_ensure_turn(sid, task_id, task_id, 0), "seed turn inserted");
        for (int i = 0; i < 3; i++)
        {
            char msg[256];
            snprintf(msg, sizeof(msg), "{\"id\":\"seed-%d\",\"role\":\"user\",\"body\":\"hi\"}", i);
            struct cJSON *j = cJSON_Parse(msg);
            CHECK(j != NULL, "seed message parsed");
            CHECK(edc_msg_append(task_id, 0, i, j, 0), "seed message appended");
            cJSON_Delete(j);
        }
    }

    size_t stored = 0;
    CHECK(edc_state_store_session_message_count(sid, &stored), "store count query succeeds");
    CHECK(stored == 3, "store reports the three seeded messages");
    /* Guard paths: a NULL out, a non-positive id, and an unknown id all fail or report zero
     * without crashing. The unknown id returns success with an empty count. */
    CHECK(!edc_state_store_session_message_count(sid, NULL), "store count refuses a NULL out pointer");
    CHECK(!edc_state_store_session_message_count(0, &stored), "store count refuses a zero id");
    CHECK(!edc_state_store_session_message_count(-1, &stored), "store count refuses a negative id");
    stored = 999;
    CHECK(edc_state_store_session_message_count(0x7fffffff, &stored), "unknown id query succeeds");
    CHECK(stored == 0, "and reports zero messages");

    /* Fresh manager: load() builds every session as an empty shell (state_loaded is false),
     * so BOTH counts must come from the store. Seed a message for worker too and check both. */
    int64_t wid = 0;
    {
        struct edc_session_row *rows = NULL;
        int n = 0;
        CHECK(edc_state_store_list_sessions(&rows, &n), "listed sessions from store");
        for (int i = 0; i < n; i++)
            if (rows[i].name && strcmp(rows[i].name, "worker") == 0)
                wid = rows[i].session_id;
        edc_session_rows_free(rows, n);
    }
    CHECK(wid > 0, "worker id found from store");
    if (db && wid > 0)
    {
        int64_t wtask = 0;
        CHECK(edc_state_store_insert_task_new(wid, 0, &wtask), "worker seed task inserted");
        CHECK(edc_state_ensure_turn(wid, wtask, wtask, 0), "worker seed turn inserted");
        struct cJSON *j = cJSON_Parse("{\"id\":\"w-0\",\"role\":\"user\",\"body\":\"yo\"}");
        CHECK(edc_msg_append(wtask, 0, 0, j, 0), "worker message appended");
        cJSON_Delete(j);
    }

    struct edc_session_manager *sm2 = edc_session_manager_new(cfg);
    CHECK(sm2 != NULL, "restarted manager created");
    struct edc_session *worker = edc_session_manager_find(sm2, "worker");
    CHECK(worker != NULL && !worker->state_loaded, "worker is present but NOT loaded in memory");

    sds listing = edc_session_manager_list(sm2);
    CHECK(listing != NULL, "session list produced");
    /* The worker line and its messages count must be in the same rendered block. */
    const char *wp = listing ? strstr(listing, "**worker**") : NULL;
    CHECK(wp != NULL, "worker appears in the listing");
    CHECK(wp && strstr(wp, "messages: 1") != NULL, "worker's stored message count is not 0");
    CHECK(listing && strstr(listing, "messages: 3") != NULL, "default session's count still shown");

    sdsfree(listing);
    edc_session_manager_free(sm2);
    edc_config_free(cfg);
    wipe_workspace(ws);
}

/* ── 6. Session names are unique (create and rename) ────────────────────────
 *
 * Regression for: "/session new can create several sessions with the same name". Names are what
 * find/switch/remove resolve by, so a duplicate makes those commands ambiguous. Both create and
 * rename must refuse a name another session already uses. */
static void test_unique_session_names(void)
{
    TEST("create/rename refuse a name that is already taken");
    char ws[256];
    make_workspace(ws, sizeof(ws));

    struct edc_config *cfg = make_config(ws);
    struct edc_session_manager *sm = edc_session_manager_new(cfg);
    CHECK(sm != NULL, "manager created");
    const int base = sm->session_count;

    struct edc_session *a = edc_session_manager_create_ex(sm, "worker", NULL);
    CHECK(a != NULL, "first 'worker' created");

    /* Exact-name lookup finds it, and never confuses a numeric id for a name. */
    CHECK(edc_session_manager_find_by_name(sm, "worker") == a, "find_by_name finds worker");
    char idbuf[32];
    snprintf(idbuf, sizeof(idbuf), "%lld", (long long)a->session_id);
    CHECK(edc_session_manager_find_by_name(sm, idbuf) == NULL, "find_by_name does not treat an id as a name");
    /* Guard paths: no manager, no name, empty name, unknown name all find nothing. */
    CHECK(edc_session_manager_find_by_name(NULL, "worker") == NULL, "find_by_name with no manager is safe");
    CHECK(edc_session_manager_find_by_name(sm, NULL) == NULL, "find_by_name with no name is safe");
    CHECK(edc_session_manager_find_by_name(sm, "") == NULL, "find_by_name with an empty name is safe");
    CHECK(edc_session_manager_find_by_name(sm, "nope") == NULL, "find_by_name with an unknown name is safe");
    CHECK(edc_session_manager_find_by_name(NULL, NULL) == NULL, "find_by_name with both NULL is safe");

    /* A second create with the taken name must fail and leave the manager untouched. */
    CHECK(edc_session_manager_create_ex(sm, "worker", NULL) == NULL, "second 'worker' refused");
    CHECK(sm->session_count == base + 1, "no session was added by the refused create");
    CHECK(edc_session_manager_find_by_name(sm, "worker") == a, "the original worker is unchanged");

    /* A different name still works. */
    struct edc_session *b = edc_session_manager_create_ex(sm, "other", NULL);
    CHECK(b != NULL, "a distinct name is accepted");
    CHECK(sm->session_count == base + 2, "exactly one session added");

    /* Rename onto a taken name refused, onto own name a harmless no-op. */
    CHECK(!edc_session_manager_rename(sm, "other", "worker"), "rename onto a taken name refused");
    CHECK(edc_session_manager_find_by_name(sm, "other") == b, "the source kept its old name");
    CHECK(edc_session_manager_rename(sm, "other", "other"), "rename to own name is a no-op success");

    edc_session_manager_free(sm);
    edc_config_free(cfg);
    wipe_workspace(ws);
}

int main(void)
{
    log_info("== test_session_id ==");

    test_ids_advance();
    test_no_reuse_after_remove();
    test_no_reuse_across_restart();
    test_removed_session_stays_gone_across_restart();
    test_taken_directory_gives_the_id_back();
    test_orphan_dir_seeding();
    test_list_counts_unopened_session();
    test_unique_session_names();

    log_info("passed=%d failed=%d", test_passed, test_failed);
    return test_failed == 0 ? 0 : 1;
}
