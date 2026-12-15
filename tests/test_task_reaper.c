/* Terminal system-task reaper.
 *
 * System tasks are PERSISTENT, so without a reaper every fold / extract / curate / title round
 * leaves a row (plus turns and messages) in the system group forever. This file pins the
 * contract:
 *   - each terminal bucket keeps its newest EDC_TASK_REAP_KEEP by task_id;
 *   - normal (COMPLETED/CANCELLED) and sticky (ERROR/INTERRUPTED) are separate buckets, so a
 *     burst of routine completions cannot squeeze out the error samples;
 *   - a finished task with a live dependent (JOIN / FOLD_HOLD) is protected;
 *   - live tasks and the group leader are never reaped;
 *   - the independent task_reaper switch can turn the whole thing off;
 *   - the service is registered under its own name at 60s;
 *   - rows really leave the DB (delete_stale + FK cascade) and do not come back on reload. */

#include "edc_compat.h"
#include "test_ws.h"
#include "edc_config.h"
#include "edc_init_env.h"
#include "test_fs_util.h"
#include "edc_scheduler.h"
#include "edc_service.h"
#include "edc_session.h"
#include "edc_session_manager.h"
#include "edc_session_store.h"
#include "edc_state_store.h"
#include "edc_task.h"
#include "edc_task_group.h"
#include "log.h"
#include "utlist_fix.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int test_failed = 0;
static int test_passed = 0;

#define TEST(name)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        log_info("  TEST: %s", name);                                                                                  \
    } while (0)
#define CHECK(cond, ...)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(cond))                                                                                                   \
        {                                                                                                              \
            log_error("    FAIL: " __VA_ARGS__);                                                                       \
            test_failed++;                                                                                             \
        }                                                                                                              \
        else                                                                                                           \
        {                                                                                                              \
            test_passed++;                                                                                             \
        }                                                                                                              \
    } while (0)

static void install_resolver(struct edc_scheduler *sched, struct edc_session *sess)
{
    struct edc_session_manager *sm = g_new0(struct edc_session_manager, 1);
    sm->sessions = g_new0(struct edc_session *, 1);
    sm->sessions[0] = sess;
    sm->session_count = sess ? 1 : 0;
    sm->active_index = 0;
    sched->sessions = sm;
}

static struct edc_config *make_config(void)
{
    struct edc_config *cfg = g_new0(struct edc_config, 1);
    cfg->workspace = sdsnew(edc_test_workspace());
    cfg->services_enabled = true;
    cfg->task_reaper = true; /* mirror the shipped default (config.json missing the key) */
    return cfg;
}

/* A system group with a leader that is itself terminal. The leader id is well above the
 * fixture task ids so it is the newest member and would survive an age-based sweep anyway;
 * the reaper must also spare it explicitly (removing a leader orphans the group). */
static struct edc_task_group *make_system_group(struct edc_session *session)
{
    struct edc_task *leader = edc_task_new(9999, session->session_id, 9999, "system leader", edc_channel_adapter);
    edc_task_force_move(leader, EDC_TASKSTEP_DONE, EDC_LIFE_COMPLETED);
    struct edc_task_group *group = edc_task_group_new(leader);
    group->kind = EDC_GROUP_KIND_SYSTEM;
    edc_session_add_group(session, group);
    return group;
}

static struct edc_task *add_terminal(struct edc_session *session, struct edc_task_group *group, int64_t id,
                                    edc_task_life life)
{
    struct edc_task *t = edc_task_new(id, session->session_id, group->group_id, "system task", edc_channel_adapter);
    edc_task_force_move(t, EDC_TASKSTEP_DONE, life);
    edc_task_group_add_task(group, t);
    return t;
}

/* ── Test 1: newest K per bucket ──────────────────────────────────────────── */
static void test_keeps_newest_k_per_bucket(void)
{
    TEST("reap: keeps the newest K of each bucket, drops the older ones");
    struct edc_config *cfg = make_config();
    struct edc_session *session = edc_session_new(cfg, edc_test_session_id("sess-reap-k"), "ReapK");
    struct edc_scheduler *sched = edc_scheduler_new(cfg);
    install_resolver(sched, session);
    struct edc_task_group *g = make_system_group(session);

    /* 55 normal terminal (1..55) and 55 sticky terminal (1001..1055), K = 50. */
    for (int64_t id = 1; id <= 55; id++)
        add_terminal(session, g, id, EDC_LIFE_COMPLETED);
    for (int64_t id = 1001; id <= 1055; id++)
        add_terminal(session, g, id, EDC_LIFE_ERROR);

    CHECK(g->member_count == 111, "fixture: leader + 110 terminal members");
    int reaped = edc_scheduler_reap_system_tasks(sched);
    CHECK(reaped == 10, "reaped 5 oldest normal + 5 oldest sticky (got %d)", reaped);
    CHECK(g->member_count == 101, "member list shrank by 10");

    /* Normal bucket: oldest 1..5 gone, newest 6..55 kept. */
    for (int64_t id = 1; id <= 5; id++)
        CHECK(edc_session_find_task(session, id) == NULL, "normal %lld was reaped", (long long)id);
    for (int64_t id = 6; id <= 55; id++)
        CHECK(edc_session_find_task(session, id) != NULL, "normal %lld was kept", (long long)id);
    /* Sticky bucket: oldest 1001..1005 gone, newest 1006..1055 kept. */
    for (int64_t id = 1001; id <= 1005; id++)
        CHECK(edc_session_find_task(session, id) == NULL, "sticky %lld was reaped", (long long)id);
    for (int64_t id = 1006; id <= 1055; id++)
        CHECK(edc_session_find_task(session, id) != NULL, "sticky %lld was kept", (long long)id);
    /* Leader always kept. */
    CHECK(edc_session_find_task(session, 9999) != NULL, "terminal leader was kept");

    edc_session_free(session);
    edc_scheduler_free(sched);
    edc_config_free(cfg);
}

/* ── Test 2: a live dependent protects its finished source ───────────────── */
static void test_live_dependent_protects_source(void)
{
    TEST("safety: a finished task with a live dependent (JOIN/FOLD_HOLD) is not reaped");
    struct edc_config *cfg = make_config();
    struct edc_session *session = edc_session_new(cfg, edc_test_session_id("sess-reap-dep"), "ReapDep");
    struct edc_scheduler *sched = edc_scheduler_new(cfg);
    install_resolver(sched, session);
    struct edc_task_group *g = make_system_group(session);

    /* 52 terminal sources (1..52): normally the single oldest (id 1) would be reaped. */
    for (int64_t id = 1; id <= 52; id++)
        add_terminal(session, g, id, EDC_LIFE_COMPLETED);

    /* Give id 1 a live dependent. This is the EXTRACT_SUMMARY -> CURATE JOIN shape: the
     * summary is finished but its curate has not settled, so the summary must stay. */
    struct edc_task *summary = edc_session_find_task(session, 1);
    struct edc_task *curate = edc_task_new(5000, session->session_id, g->group_id, "live curate", edc_channel_adapter);
    edc_task_force_move(curate, EDC_TASKSTEP_AWAIT_EXEC, EDC_LIFE_ALIVE);
    edc_task_group_add_task(g, curate);
    CHECK(edc_task_add_dependency(curate, summary, TASK_DEP_JOIN), "the JOIN edge was added");

    int reaped = edc_scheduler_reap_system_tasks(sched);
    CHECK(reaped == 1, "only one task was eligible for reaping (got %d)", reaped);
    CHECK(edc_session_find_task(session, 1) != NULL, "finished summary with a live curate was KEPT");
    CHECK(edc_session_find_task(session, 2) == NULL, "the next-oldest unprotected task was reaped");
    CHECK(edc_session_find_task(session, curate->task_id) != NULL, "the live dependent is untouched");

    edc_session_free(session);
    edc_scheduler_free(sched);
    edc_config_free(cfg);
}

/* ── Test 3: live tasks are never reaped ──────────────────────────────────── */
static void test_live_tasks_untouched(void)
{
    TEST("safety: non-terminal tasks are never reaped even when the bucket overflows");
    struct edc_config *cfg = make_config();
    struct edc_session *session = edc_session_new(cfg, edc_test_session_id("sess-reap-live"), "ReapLive");
    struct edc_scheduler *sched = edc_scheduler_new(cfg);
    install_resolver(sched, session);
    struct edc_task_group *g = make_system_group(session);

    /* 51 completed -> one over K, plus a live task with the smallest id. */
    struct edc_task *live = edc_task_new(1, session->session_id, g->group_id, "in flight", edc_channel_adapter);
    edc_task_force_move(live, EDC_TASKSTEP_AWAIT_EXEC, EDC_LIFE_ALIVE);
    edc_task_group_add_task(g, live);
    for (int64_t id = 2; id <= 52; id++)
        add_terminal(session, g, id, EDC_LIFE_COMPLETED);

    int reaped = edc_scheduler_reap_system_tasks(sched);
    CHECK(reaped == 1, "one oldest completed reaped: 51 eligible - K=50 = 1 (got %d)", reaped);
    CHECK(edc_session_find_task(session, live->task_id) != NULL, "the live task stayed even though it is oldest");
    CHECK(edc_session_find_task(session, 2) == NULL, "completed id 2 reaped");
    CHECK(edc_session_find_task(session, 3) != NULL, "completed id 3 kept (only one over the limit)");

    edc_session_free(session);
    edc_scheduler_free(sched);
    edc_config_free(cfg);
}

/* ── Test 4: the independent switch ──────────────────────────────────────── */
static void test_switch_off(void)
{
    TEST("switch: task_reaper=false disables reaping entirely");
    struct edc_config *cfg = make_config();
    cfg->task_reaper = false;
    struct edc_session *session = edc_session_new(cfg, edc_test_session_id("sess-reap-off"), "ReapOff");
    struct edc_scheduler *sched = edc_scheduler_new(cfg);
    install_resolver(sched, session);
    struct edc_task_group *g = make_system_group(session);

    for (int64_t id = 1; id <= 55; id++)
        add_terminal(session, g, id, EDC_LIFE_COMPLETED);

    int reaped = edc_scheduler_reap_system_tasks(sched);
    CHECK(reaped == 0, "nothing reaped when the switch is off (got %d)", reaped);
    CHECK(g->member_count == 56, "all 55 members + leader remain");
    CHECK(edc_session_find_task(session, 1) != NULL, "the oldest task is still there");
    CHECK(edc_service_find(sched, "system-task-reaper") == NULL, "service not registered when off");

    edc_session_free(session);
    edc_scheduler_free(sched);
    edc_config_free(cfg);
}

/* ── Test 5: service registration ────────────────────────────────────────── */
static void test_service_registration(void)
{
    TEST("service: system-task-reaper is registered at 60s; off when disabled");
    struct edc_config *cfg = make_config();
    struct edc_scheduler *sched = edc_scheduler_new(cfg);

    edc_scheduler_services_start(sched);
    struct edc_service *svc = edc_service_find(sched, "system-task-reaper");
    CHECK(svc != NULL, "reaper service registered");
    CHECK(svc && svc->interval_ms == 60 * 1000, "reaper interval is 60s");

    edc_scheduler_free(sched);
    edc_config_free(cfg);

    cfg = make_config();
    cfg->task_reaper = false;
    sched = edc_scheduler_new(cfg);
    edc_scheduler_services_start(sched);
    CHECK(edc_service_find(sched, "system-task-reaper") == NULL, "not registered when task_reaper=false");
    /* The other built-ins are unaffected. */
    CHECK(edc_service_find(sched, "extract-scan") != NULL, "extract-scan still registered");
    edc_scheduler_free(sched);
    edc_config_free(cfg);
}

/* ── Test 6: the 60s service tick actually reaps ─────────────────────────── */
static void test_service_tick_reaps(void)
{
    TEST("service: a due system-task-reaper tick drops overflow tasks");
    struct edc_config *cfg = make_config();
    struct edc_session *session = edc_session_new(cfg, edc_test_session_id("sess-reap-tick"), "ReapTick");
    struct edc_scheduler *sched = edc_scheduler_new(cfg);
    install_resolver(sched, session);
    struct edc_task_group *g = make_system_group(session);

    for (int64_t id = 1; id <= 55; id++)
        add_terminal(session, g, id, EDC_LIFE_COMPLETED);

    edc_scheduler_services_start(sched);
    edc_services_pump(sched, 1000); /* before the 60s deadline */
    CHECK(g->member_count == 56, "nothing reaped before the deadline");
    edc_services_pump(sched, 60000); /* the tick fires */
    CHECK(g->member_count == 51, "the tick reaped 5 (leader + 50 kept)");

    edc_session_free(session);
    edc_scheduler_free(sched);
    edc_config_free(cfg);
}

/* ── Test 7: config.json parsing of the independent switch ──────────────── */
static void test_config_switch_parsing(void)
{
    TEST("config: task_reaper defaults on, and task_reaper:false persists/loads");
#ifdef _WIN32
    _putenv_s("EDGECLAW_MASTER_KEY", "0123456789abcdef0123456789abcdef");
#else
    setenv("EDGECLAW_MASTER_KEY", "0123456789abcdef0123456789abcdef", 1);
#endif
    char home[1024];
    test_tmp_template(home, sizeof(home), "edc-reaper-config");
    if (!mkdtemp(home))
    {
        CHECK(false, "mkdtemp for config home failed");
        return;
    }
    CHECK(edc_init_env(home, true), "init_env created config.json");

    /* Absent key => default on. */
    struct edc_config *cfg = edc_config_load(home);
    CHECK(cfg != NULL, "config loads");
    CHECK(cfg && cfg->task_reaper, "absent task_reaper => default on");
    edc_config_free(cfg);

    /* Write task_reaper:false into the same config.json and reload. */
    char cfg_path[1100];
    snprintf(cfg_path, sizeof cfg_path, "%s/config.json", home);
    FILE *f = fopen(cfg_path, "r");
    CHECK(f != NULL, "opened config.json for rewrite");
    if (f)
    {
        /* config.json is a flat JSON object; inject a top-level key just before the final brace. */
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        char *buf = (char *)malloc((size_t)sz + 64);
        size_t got = fread(buf, 1, (size_t)sz, f);
        fclose(f);
        buf[got] = '\0';
        char *close = strrchr(buf, '}');
        if (close && got > 1)
        {
            /* Trim trailing whitespace before the final brace for a clean append. */
            while (close > buf && (close[-1] == ' ' || close[-1] == '\n' || close[-1] == '\t'))
                close--;
            size_t used = (size_t)(close - buf);
            snprintf(buf + used, (size_t)sz + 64 - used, ", \"task_reaper\": false}");
            f = fopen(cfg_path, "w");
            if (f)
            {
                fwrite(buf, 1, strlen(buf), f);
                fclose(f);
            }
        }
        free(buf);
    }
    cfg = edc_config_load(home);
    CHECK(cfg != NULL && !cfg->task_reaper, "task_reaper:false in config.json => off");
    edc_config_free(cfg);

    char rm[1100];
    snprintf(rm, sizeof rm, "rm -rf '%s'", home);
    system(rm);
}

/* ── Test 8: rows leave the DB and stay gone ─────────────────────────────── */
static void test_db_cascade_and_no_resurrect(void)
{
    TEST("DB: reaped tasks are deleted (cascade) and do not return on reload");
    edc_test_store_reset(); /* isolate from previous tests' rows */
    struct edc_config *cfg = make_config();
    struct edc_session *session = edc_session_new(cfg, edc_test_session_id("sess-reap-db"), "ReapDB");
    struct edc_scheduler *sched = edc_scheduler_new(cfg);
    install_resolver(sched, session);

    /* Real spawns allocate DB rows. First spawn is the system-group leader (spared); 51 more
     * terminal members make 51 eligible, so the oldest non-leader is reaped. */
    int64_t first_id = 0, second_id = 0;
    for (int i = 0; i < 52; i++)
    {
        struct edc_task *t =
            edc_scheduler_spawn_system_task_as(sched, session, "extract session memory", EDC_SINK_SESSION_MEMORY);
        CHECK(t != NULL, "spawn %d allocated a task", i);
        if (!t)
            continue;
        if (i == 0)
            first_id = t->task_id;
        if (i == 1)
            second_id = t->task_id;
        edc_task_force_move(t, EDC_TASKSTEP_DONE, EDC_LIFE_COMPLETED);
    }
    CHECK(first_id > 0 && second_id > first_id, "spawn ids are increasing (leader=%lld, second=%lld)",
          (long long)first_id, (long long)second_id);

    /* Reap flushes internally, so the deleted task's rows are already gone from the DB. */
    int reaped = edc_scheduler_reap_system_tasks(sched);
    CHECK(reaped == 1, "one terminal task reaped from the DB-backed group (got %d)", reaped);
    CHECK(edc_session_find_task(session, second_id) == NULL, "reaped task gone from memory");

    /* A fresh load from the store must not resurrect it. */
    struct edc_session *s2 = edc_session_new(cfg, edc_test_session_id("sess-reap-db"), "ReapDB");
    struct edc_scheduler *sched2 = edc_scheduler_new(cfg);
    install_resolver(sched2, s2);
    CHECK(edc_state_store_load(s2, sched2), "store load succeeded");
    CHECK(edc_session_find_task(s2, second_id) == NULL, "reaped task did NOT come back after reload");
    CHECK(edc_session_find_task(s2, first_id) != NULL, "the leader survived the reload");

    edc_session_free(s2);
    edc_scheduler_free(sched2);
    edc_session_free(session);
    edc_scheduler_free(sched);
    edc_config_free(cfg);
}

int main(void)
{
    edc_test_workspace();
    test_keeps_newest_k_per_bucket();
    test_live_dependent_protects_source();
    test_live_tasks_untouched();
    test_switch_off();
    test_service_registration();
    test_service_tick_reaps();
    test_config_switch_parsing();
    test_db_cascade_and_no_resurrect();

    log_info("  ====== %d passed, %d failed ======", test_passed, test_failed);
    edc_test_store_down(NULL);
    return test_failed ? 1 : 0;
}
