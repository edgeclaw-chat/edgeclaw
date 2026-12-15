/* crontab migrated onto the shared background service: a due job fires and the
 * schedule advances, all driven by the single service pump. Schedules live in the
 * edgeclaw.db `jobs` table (not jobs.json); the service runs on the scheduler runner
 * thread, so it reads/writes that table directly. */

#include "edc_actor.h"
#include "edc_channel_actor.h"
#include "edc_crontab_jobs.h"
#include "edc_commands.h"
#include "edc_shell.h"
#include "edc_compat.h"
#include "test_ws.h"
#include "edc_config.h"
#include "edc_file_utils.h"
#include "edc_scheduler.h"
#include "edc_service.h"
#include "edc_session.h"
#include "edc_session_manager.h"
#include "edc_state_store.h"
#include "edc_task.h"
#include "edc_task_group.h"
#include "edc_turn.h"
#include "edc_toolbox.h"
#include "log.h"
#include "sds.h"
#include "test_fs_util.h"
#include "utlist_fix.h"
#include <cJSON.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

volatile int _run_loop = 1; /* edc_commands pulled in transitively */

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

/* Seed the jobs table from a cJSON {"jobs":[...]} document (the old fixture shape). */
static void write_jobs(const char *json)
{
    cJSON *db = cJSON_Parse(json);
    if (db)
    {
        edc_state_store_jobs_replace(db);
        cJSON_Delete(db);
    }
}

static cJSON *read_jobs(void)
{
    return edc_state_store_jobs_json();
}

static struct edc_config *make_config(void)
{
    struct edc_config *cfg = g_new0(struct edc_config, 1);
    cfg->workspace = sdsnew(edc_test_workspace());
    return cfg;
}

/* Tasks in a session, and the group holding the task whose raw_input names |needle|. */
/* Route inbound messages the way the real app does: non-/ text goes through the
 * shell layer, which creates the task. This is the path a fired job actually takes
 * (sched_handle_input's handle_command returns true, so its own placement block is
 * skipped). Without this binding the test would be a false positive. */
static bool test_handle_command(struct edc_scheduler *sched, struct edc_actor *actor,
                                const struct edc_sched_input *input)
{
    struct edc_channel_message *msg = input ? input->origin : NULL;
    if (!msg)
        return false;
    struct edc_reply_to to = {.channel_actor = actor, .actor = actor, .type = msg->message_type,
                              .session_id = msg->session_id};
    return edc_shell_execute(sched->sessions, sched, to, msg);
}

static int count_tasks(struct edc_session *sess, const char *needle, int64_t *out_group)
{
    int n = 0;
    struct edc_task_group *g;
    DL_FOREACH(sess->groups, g)
    {
        struct edc_task *t;
        LL_FOREACH2(g->members, t, group_next)
        {
            n++;
            if (needle && t->active_turn && t->active_turn->msg_count > 0)
            {
                cJSON *msg = edc_turn_msg_at(t->active_turn, 0);
                const char *content = msg ? cJSON_GetStringValue(cJSON_GetObjectItem(msg, "content")) : NULL;
                if (content && strstr(content, needle) && out_group)
                    *out_group = t->group_id;
            }
        }
    }
    return n;
}

/* The task whose first user message contains |needle|, or NULL. */
static struct edc_task *find_task(struct edc_session *sess, const char *needle)
{
    struct edc_task_group *g;
    DL_FOREACH(sess->groups, g)
    {
        struct edc_task *t;
        LL_FOREACH2(g->members, t, group_next)
        {
            if (t->active_turn && t->active_turn->msg_count > 0)
            {
                cJSON *msg = edc_turn_msg_at(t->active_turn, 0);
                const char *content = msg ? cJSON_GetStringValue(cJSON_GetObjectItem(msg, "content")) : NULL;
                if (content && strstr(content, needle))
                    return t;
            }
        }
    }
    return NULL;
}

/* A one-shot ("at") job that is already due: firing it must REMOVE it. */
static void test_due_once_job_fires_and_is_removed(void)
{
    TEST("crontab service: a due one-shot job fires on the pump and is dropped");
    edc_test_store_reset();
    struct edc_config *cfg = make_config();
    long long past = (long long)time(NULL) - 10;
    char json[512];
    snprintf(json, sizeof(json),
             "{\"jobs\":[{\"job_id\":\"j1\",\"name\":\"n\",\"message\":\"m\","
             "\"schedule\":{\"kind\":\"at\",\"tz\":\"\",\"once\":true,\"next_run_at_unix_ts\":%lld}}]}",
             past);
    write_jobs(json);

    struct edc_scheduler *sched = edc_scheduler_new(cfg);
    struct edc_toolbox *tb = edc_toolbox_new(cfg, edc_scheduler_get_actor(sched), NULL);

    CHECK(edc_service_find(sched, "crontab") != NULL, "the crontab service is registered");

    edc_services_pump(sched, 1000); /* the service was armed for the due job */

    cJSON *db = read_jobs();
    cJSON *jobs = db ? cJSON_GetObjectItem(db, "jobs") : NULL;
    CHECK(jobs && cJSON_GetArraySize(jobs) == 0, "the fired one-shot job is gone");
    if (db)
        cJSON_Delete(db);

    edc_toolbox_free(tb);
    edc_scheduler_free(sched);
    edc_config_free(cfg);
}

/* A recurring ("every") job that is already due: firing it must ADVANCE next_run. */
static void test_due_every_job_advances(void)
{
    TEST("crontab service: a due recurring job fires and its next_run advances");
    edc_test_store_reset();
    struct edc_config *cfg = make_config();
    long long past = (long long)time(NULL) - 10;
    char json[512];
    snprintf(json, sizeof(json),
             "{\"jobs\":[{\"job_id\":\"j1\",\"name\":\"n\",\"message\":\"m\","
             "\"schedule\":{\"kind\":\"every\",\"tz\":\"\",\"once\":false,\"every_seconds\":3600,"
             "\"next_run_at_unix_ts\":%lld}}]}",
             past);
    write_jobs(json);

    struct edc_scheduler *sched = edc_scheduler_new(cfg);
    struct edc_toolbox *tb = edc_toolbox_new(cfg, edc_scheduler_get_actor(sched), NULL);

    edc_services_pump(sched, 1000);

    cJSON *db = read_jobs();
    cJSON *jobs = db ? cJSON_GetObjectItem(db, "jobs") : NULL;
    cJSON *job = jobs ? cJSON_GetArrayItem(jobs, 0) : NULL;
    cJSON *schedule = job ? cJSON_GetObjectItem(job, "schedule") : NULL;
    cJSON *next = schedule ? cJSON_GetObjectItem(schedule, "next_run_at_unix_ts") : NULL;
    CHECK(jobs && cJSON_GetArraySize(jobs) == 1, "the recurring job is kept");
    CHECK(next && cJSON_IsNumber(next) && (time_t)next->valuedouble > time(NULL) - 5,
          "next_run advanced into the future");
    if (db)
        cJSON_Delete(db);

    edc_toolbox_free(tb);
    edc_scheduler_free(sched);
    edc_config_free(cfg);
}

/* A not-yet-due job must be left alone by a scan that does not fire it (regression:
 * advancing every job on every scan would push a long-interval job forward forever). */
static void test_future_job_not_disturbed(void)
{
    TEST("crontab service: an idle scan does not advance a not-yet-due job");
    edc_test_store_reset();
    struct edc_config *cfg = make_config();
    long long future = (long long)time(NULL) + 100000;
    char json[512];
    snprintf(json, sizeof(json),
             "{\"jobs\":[{\"job_id\":\"j1\",\"name\":\"n\",\"message\":\"m\","
             "\"schedule\":{\"kind\":\"every\",\"tz\":\"\",\"once\":false,\"every_seconds\":10,"
             "\"next_run_at_unix_ts\":%lld}}]}",
             future);
    write_jobs(json);

    struct edc_scheduler *sched = edc_scheduler_new(cfg);
    struct edc_toolbox *tb = edc_toolbox_new(cfg, edc_scheduler_get_actor(sched), NULL);

    edc_services_pump(sched, 100000000); /* force the service to run its scan */

    cJSON *db = read_jobs();
    cJSON *jobs = db ? cJSON_GetObjectItem(db, "jobs") : NULL;
    cJSON *job = jobs ? cJSON_GetArrayItem(jobs, 0) : NULL;
    cJSON *schedule = job ? cJSON_GetObjectItem(job, "schedule") : NULL;
    cJSON *next = schedule ? cJSON_GetObjectItem(schedule, "next_run_at_unix_ts") : NULL;
    CHECK(jobs && cJSON_GetArraySize(jobs) == 1, "the job is kept");
    CHECK(next && cJSON_IsNumber(next) && (long long)next->valuedouble == future, "next_run is unchanged");
    if (db)
        cJSON_Delete(db);

    edc_toolbox_free(tb);
    edc_scheduler_free(sched);
    edc_config_free(cfg);
}

/* A pinned (session/group) due job: firing it must exercise the message's
 * creation-time placement path (session_id + place_group_id set on the message).
 * We cannot observe the injected message here (no channel actor), but the
 * one-shot's removal proves the scan took the fire branch. */
static void test_due_pinned_job_fires(void)
{
    TEST("crontab service: a pinned due job fires (carries its creation placement)");
    edc_test_store_reset();
    struct edc_config *cfg = make_config();
    long long past = (long long)time(NULL) - 10;
    char json[640];
    snprintf(json, sizeof(json),
             "{\"jobs\":[{\"job_id\":\"jpin\",\"name\":\"p\",\"message\":\"m\","
             "\"session_id\":\"42\",\"group_id\":77,"
             "\"schedule\":{\"kind\":\"at\",\"tz\":\"\",\"once\":true,\"next_run_at_unix_ts\":%lld}}]}",
             past);
    write_jobs(json);

    struct edc_scheduler *sched = edc_scheduler_new(cfg);
    struct edc_toolbox *tb = edc_toolbox_new(cfg, edc_scheduler_get_actor(sched), NULL);
    edc_services_pump(sched, 1000); /* fires the job -> message built with the pin */

    cJSON *db = read_jobs();
    cJSON *jobs = db ? cJSON_GetObjectItem(db, "jobs") : NULL;
    CHECK(jobs && cJSON_GetArraySize(jobs) == 0, "the pinned one-shot job fired and was removed");
    if (db)
        cJSON_Delete(db);

    edc_toolbox_free(tb);
    edc_scheduler_free(sched);
    edc_config_free(cfg);
}

/* END-TO-END repro: a pinned due job fires via the real service, the message is
 * delivered through the actor runner to sched_handle_input, and the resulting task
 * must land in the PINNED group -- not the session's active foreground group. */
static void test_pinned_job_task_lands_in_pinned_group(void)
{
    TEST("crontab service: fired pinned job's task lands in the pinned group");
    edc_test_store_reset();
    struct edc_config *cfg = make_config();

    /* A session with TWO groups: the pinned home and the active foreground. If the
     * pin is ignored the task lands in the foreground group instead -> caught. */
    struct edc_session_manager *sm = edc_session_manager_new(cfg);
    struct edc_session *sess = edc_session_manager_get_active(sm);
    CHECK(sess != NULL, "fixture: an active session");
    if (!sess)
        return;
    struct edc_task *home_leader =
        edc_task_new(edc_test_id("pin-home"), sess->session_id, 0, "pinned home", edc_channel_adapter);
    struct edc_task_group *home = edc_task_group_new(home_leader);
    edc_session_add_group(sess, home);
    /* Mirror the real case: the pinned group's leader/work is already completed. */
    edc_task_await_exec(home_leader);
    edc_task_mark_completed(home_leader);
    struct edc_task *fg_leader =
        edc_task_new(edc_test_id("fg-other"), sess->session_id, 0, "foreground other", edc_channel_adapter);
    struct edc_task_group *fg = edc_task_group_new(fg_leader);
    edc_session_add_group(sess, fg);
    edc_scheduler_set_foreground(sess, fg);
    /* The user is working on a task in the foreground group when the timer fires. A
     * scheduled job must not pull the screen away from it. */
    edc_session_set_active_task(sess, fg_leader);
    CHECK(edc_task_group_accepts_work(home), "fixture: pinned home group accepts work");
    CHECK(edc_task_group_accepts_work(fg), "fixture: foreground group accepts work");

    /* Write the due job BEFORE the toolbox registers the service, so registration
     * arms the timer for it (scan reloads from DB, but the first pump needs the
     * service interval already pointing at the due job). */
    char label[32];
    snprintf(label, sizeof label, "%lld", (long long)sess->session_id);
    long long past = (long long)time(NULL) - 10;
    char json[640];
    snprintf(json, sizeof(json),
             "{\"jobs\":[{\"job_id\":\"jpin\",\"name\":\"p\",\"message\":\"m\","
             "\"session_id\":\"%s\",\"group_id\":%lld,"
             "\"schedule\":{\"kind\":\"at\",\"tz\":\"\",\"once\":true,\"next_run_at_unix_ts\":%lld}}]}",
             label, (long long)home->group_id, past);
    write_jobs(json);

    struct edc_scheduler *sched = edc_scheduler_new(cfg);
    sched->sessions = sm;
    sched->sessions_owned = true;
    sched->handle_command = test_handle_command; /* production path: shell owns plain text */

    struct edc_toolbox *tb = edc_toolbox_new(cfg, edc_scheduler_get_actor(sched), NULL);

    edc_actor_runner_t *runner = edc_actor_runner_new();
    edc_actor_runner_add(runner, edc_scheduler_get_actor(sched));

    const int before = count_tasks(sess, NULL, NULL);
    edc_services_pump(sched, 1000); /* fires: scan -> message -> actor queue */
    for (int i = 0; i < 10; i++)
        uv_run(&runner->loop, UV_RUN_NOWAIT); /* deliver the message to sched_handle_input */
    edc_scheduler_schedule(sched);

    int64_t landed = 0;
    const int after = count_tasks(sess, "m", &landed); /* the fired message is "m" */
    CHECK(after == before + 1, "a task was created from the fired job");
    CHECK(landed == home->group_id, "the fired task landed in the PINNED group, not the foreground");

    /* The whole point of the fix: a scheduled job is background work. It must not
     * steal the foreground group or replace the active task, even though it landed in
     * a different (pinned) group. */
    struct edc_task *fired = find_task(sess, "m");
    CHECK(fired != NULL, "the fired task is findable");
    CHECK(fired && fired->is_background, "the fired task runs in the background");
    CHECK(edc_scheduler_get_foreground(sess) == fg,
          "the fired job did NOT steal the foreground group");
    CHECK(edc_session_get_active_task(sess) == fg_leader,
          "the fired job did NOT replace the active task");

    edc_actor_runner_free(runner);
    edc_toolbox_free(tb);
    edc_scheduler_free(sched);
    edc_config_free(cfg);
}

/* The other half of the fallback rule: a job whose recorded group no longer
 * exists must land in the active session's foreground group -- not dropped,
 * and not left in a stale group. */
static void test_pinned_job_gone_falls_back_to_foreground(void)
{
    TEST("crontab service: a job whose pinned group is gone falls back to active foreground");
    edc_test_store_reset();
    struct edc_config *cfg = make_config();

    struct edc_session_manager *sm = edc_session_manager_new(cfg);
    struct edc_session *sess = edc_session_manager_get_active(sm);
    CHECK(sess != NULL, "fixture: an active session");
    if (!sess)
        return;
    struct edc_task *fg_leader =
        edc_task_new(edc_test_id("fg-fallback"), sess->session_id, 0, "foreground home", edc_channel_adapter);
    struct edc_task_group *fg = edc_task_group_new(fg_leader);
    edc_session_add_group(sess, fg);
    edc_scheduler_set_foreground(sess, fg);
    CHECK(edc_task_group_accepts_work(fg), "fixture: foreground group accepts work");

    char label[32];
    snprintf(label, sizeof label, "%lld", (long long)sess->session_id);
    long long past = (long long)time(NULL) - 10;
    char json[640];
    snprintf(json, sizeof(json),
             "{\"jobs\":[{\"job_id\":\"jgone\",\"name\":\"g\",\"message\":\"gone\","
             "\"session_id\":\"%s\",\"group_id\":%lld,"
             "\"schedule\":{\"kind\":\"at\",\"tz\":\"\",\"once\":true,\"next_run_at_unix_ts\":%lld}}]}",
             label, 987654321LL, past); /* a group id that does not exist */
    write_jobs(json);

    struct edc_scheduler *sched = edc_scheduler_new(cfg);
    sched->sessions = sm;
    sched->sessions_owned = true;
    sched->handle_command = test_handle_command;
    struct edc_toolbox *tb = edc_toolbox_new(cfg, edc_scheduler_get_actor(sched), NULL);
    edc_actor_runner_t *runner = edc_actor_runner_new();
    edc_actor_runner_add(runner, edc_scheduler_get_actor(sched));

    const int before = count_tasks(sess, NULL, NULL);
    edc_services_pump(sched, 1000);
    for (int i = 0; i < 10; i++)
        uv_run(&runner->loop, UV_RUN_NOWAIT);
    edc_scheduler_schedule(sched);

    int64_t landed = 0;
    const int after = count_tasks(sess, "gone", &landed);
    CHECK(after == before + 1, "a task was created from the fired job");
    CHECK(landed == fg->group_id, "the fired task fell back to the active foreground group");

    edc_actor_runner_free(runner);
    edc_toolbox_free(tb);
    edc_scheduler_free(sched);
    edc_config_free(cfg);
}

/* Extreme fallback: the pinned group is gone AND the active session's
 * foreground group cannot take work (archived). The fired task must still be
 * created -- it lands in a fresh group because both preferred targets are
 * unusable. Covers the group=NULL tail of the fallback path. */
static void test_pinned_job_gone_and_fg_unusable(void)
{
    TEST("crontab service: gone pin + unusable foreground still creates the task");
    edc_test_store_reset();
    struct edc_config *cfg = make_config();

    struct edc_session_manager *sm = edc_session_manager_new(cfg);
    struct edc_session *sess = edc_session_manager_get_active(sm);
    CHECK(sess != NULL, "fixture: an active session");
    if (!sess)
        return;
    struct edc_task *fg_leader =
        edc_task_new(edc_test_id("fg-archived"), sess->session_id, 0, "archived foreground", edc_channel_adapter);
    struct edc_task_group *fg = edc_task_group_new(fg_leader);
    edc_session_add_group(sess, fg);
    edc_scheduler_set_foreground(sess, fg);
    edc_task_group_set_archived(fg, true); /* unusable as a fallback target */
    CHECK(!edc_task_group_accepts_work(fg), "fixture: foreground is unusable");

    char label[32];
    snprintf(label, sizeof label, "%lld", (long long)sess->session_id);
    long long past = (long long)time(NULL) - 10;
    char json[640];
    snprintf(json, sizeof(json),
             "{\"jobs\":[{\"job_id\":\"jgone2\",\"name\":\"g2\",\"message\":\"gone2\","
             "\"session_id\":\"%s\",\"group_id\":%lld,"
             "\"schedule\":{\"kind\":\"at\",\"tz\":\"\",\"once\":true,\"next_run_at_unix_ts\":%lld}}]}",
             label, 987654321LL, past);
    write_jobs(json);

    struct edc_scheduler *sched = edc_scheduler_new(cfg);
    sched->sessions = sm;
    sched->sessions_owned = true;
    sched->handle_command = test_handle_command;
    struct edc_toolbox *tb = edc_toolbox_new(cfg, edc_scheduler_get_actor(sched), NULL);
    edc_actor_runner_t *runner = edc_actor_runner_new();
    edc_actor_runner_add(runner, edc_scheduler_get_actor(sched));

    const int before = count_tasks(sess, NULL, NULL);
    edc_services_pump(sched, 1000);
    for (int i = 0; i < 10; i++)
        uv_run(&runner->loop, UV_RUN_NOWAIT);
    edc_scheduler_schedule(sched);

    int64_t landed = 0;
    const int after = count_tasks(sess, "gone2", &landed);
    CHECK(after == before + 1, "a task was created despite both targets being unusable");
    CHECK(landed != fg->group_id, "the task did not land in the archived foreground group");

    edc_actor_runner_free(runner);
    edc_toolbox_free(tb);
    edc_scheduler_free(sched);
    edc_config_free(cfg);
}

/* The OTHER task-creation path: when no command handler consumes a fired job's
 * message, sched_handle_input builds the spec itself. A scheduled job must be a
 * background task there too -- no foreground/active takeover. This drives the
 * scheduler's own placement block directly (no handle_command binding), so it is
 * not a false positive of the shell path. */
static void test_scheduled_job_input_is_background(void)
{
    TEST("crontab service: a fired job via sched_handle_input is a background task");
    edc_test_store_reset();
    struct edc_config *cfg = make_config();

    struct edc_session_manager *sm = edc_session_manager_new(cfg);
    struct edc_session *sess = edc_session_manager_get_active(sm);
    CHECK(sess != NULL, "fixture: an active session");
    if (!sess)
        return;
    struct edc_task *fg_leader =
        edc_task_new(edc_test_id("fg-direct"), sess->session_id, 0, "foreground", edc_channel_adapter);
    struct edc_task_group *fg = edc_task_group_new(fg_leader);
    edc_session_add_group(sess, fg);
    edc_scheduler_set_foreground(sess, fg);
    edc_session_set_active_task(sess, fg_leader);

    struct edc_scheduler *sched = edc_scheduler_new(cfg);
    sched->sessions = sm;
    sched->sessions_owned = true;
    /* Deliberately NO handle_command: the message flows through sched_handle_input. */
    edc_actor_runner_t *runner = edc_actor_runner_new();
    edc_actor_runner_add(runner, edc_scheduler_get_actor(sched));

    sds text = edc_crontab_task_message("direct", "backend-job");
    struct edc_channel_message *cm =
        edc_channel_message_new(edc_channel_adapter, EDC_CHANNEL_MESSAGE_USER_TYPE, text);
    cm->session_id = sdsnew(edc_id_str(sess->session_id));
    cm->scheduled_job = true; /* the marker a fired job carries */
    edc_actor_send(edc_scheduler_get_actor(sched),
                   edc_actor_msg_new(BC_ACTOR_MSG_CHANNEL_RECV, NULL, NULL, edc_channel_input_new(cm),
                                     (edc_actor_data_free_fn)edc_channel_input_free));
    for (int i = 0; i < 10; i++)
        uv_run(&runner->loop, UV_RUN_NOWAIT);
    edc_scheduler_schedule(sched);

    struct edc_task *fired = find_task(sess, "backend-job");
    CHECK(fired != NULL, "the fired task was created via sched_handle_input");
    CHECK(fired && fired->is_background, "the sched_handle_input job task is background");
    CHECK(edc_scheduler_get_foreground(sess) == fg, "sched_handle_input job did not steal the foreground");
    CHECK(edc_session_get_active_task(sess) == fg_leader, "sched_handle_input job did not replace the active task");

    edc_actor_runner_free(runner);
    edc_scheduler_free(sched);
    edc_config_free(cfg);
}

int main(void)
{
    edc_test_workspace();
    test_due_once_job_fires_and_is_removed();
    test_due_every_job_advances();
    test_future_job_not_disturbed();
    test_due_pinned_job_fires();
    test_pinned_job_task_lands_in_pinned_group();
    test_pinned_job_gone_falls_back_to_foreground();
    test_pinned_job_gone_and_fg_unusable();
    test_scheduled_job_input_is_background();

    log_info("  ====== %d passed, %d failed ======", test_passed, test_failed);
    edc_test_store_down(NULL);
    return test_failed ? 1 : 0;
}
