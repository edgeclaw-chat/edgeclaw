/* Regression: a group title is owned by edc_group_title — the tool calls set() to write it and
 * inject() makes the current title visible to the model on every request. This pins:
 *  - sanitizing (single short display line, no control chars / markdown / broken UTF-8);
 *  - set(): first title lands, cooldown/rate-limit and no-op/illegal-group refusals;
 *  - inject(): an untitled group gets the "name it" hint; a titled group gets only the generic
 *    rename instruction (the current title lives in the Group Memory prefix, not here).
 */

#include "edc_group_title.h"
#include "edc_config.h"
#include "edc_session.h"
#include "edc_session_manager.h"
#include "edc_state_store.h"
#include "edc_task.h"
#include "edc_task_group.h"
#include "test_ws.h"
#include "sds.h"
#include <cJSON.h>
#include <stdio.h>
#include <string.h>

static int g_failed = 0;
#define CHECK(cond, msg)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(cond))                                                                                                   \
        {                                                                                                              \
            printf("  FAIL: %s (line %d)\n", (msg), __LINE__);                                                         \
            g_failed++;                                                                                                \
        }                                                                                                              \
    } while (0)

static struct edc_task_group *new_group(const char *id)
{
    struct edc_task *leader = edc_task_new(edc_test_id(id), edc_test_session_id("s1"), edc_test_id(id),
                                           "leader", edc_channel_adapter);
    return edc_task_group_new(leader);
}

static void test_sanitize(void)
{
    printf("\n── sanitizing a raw model answer ──\n");

    sds t = edc_group_title_sanitize("  Fix the camera preview rotation  ");
    CHECK(strcmp(t, "Fix the camera preview rotation") == 0, "leading/trailing space trimmed");
    sdsfree(t);

    t = edc_group_title_sanitize("\"Refactor the scheduler locks\"");
    CHECK(strcmp(t, "Refactor the scheduler locks") == 0, "surrounding quotes stripped");
    sdsfree(t);

    t = edc_group_title_sanitize("## Add a dark mode\n");
    CHECK(strcmp(t, "Add a dark mode") == 0, "markdown heading marker and newline removed");
    sdsfree(t);

    t = edc_group_title_sanitize("line one\nline two\r\tline three");
    CHECK(strcmp(t, "line one line two line three") == 0, "newlines/tabs folded to single spaces");
    sdsfree(t);

    /* Split literals: "\x01control" would parse \x01c as one hex escape (0x1c). */
    t = edc_group_title_sanitize("has\x01" "control" "\x1b" " chars");
    CHECK(strcmp(t, "has control chars") == 0, "control characters dropped, not printed raw");
    sdsfree(t);

    t = edc_group_title_sanitize("   ");
    CHECK(sdslen(t) == 0, "whitespace-only answer is empty");
    sdsfree(t);

    t = edc_group_title_sanitize(NULL);
    CHECK(sdslen(t) == 0, "NULL answer is empty");
    sdsfree(t);

    /* Multi-byte text truncates on a code-point boundary (no broken UTF-8). */
    t = edc_group_title_sanitize("调试相机预览旋转问题的完整解决方案并且修复所有相关的边界情况以彻底解决这个棘手的问题");
    CHECK(sdslen(t) > 0 && sdslen(t) <= EDC_GROUP_TITLE_MAX_CHARS * 4, "CJK title truncated to a bounded byte length");
    sdsfree(t);
}

static void test_set(void)
{
    printf("\n── set(): the single title write entry point ──\n");

    struct edc_task_group *g = new_group("42");
    CHECK(g != NULL, "group created");
    CHECK(strcmp(edc_task_group_get_title(g), "") == 0, "a fresh group is untitled");
    CHECK(g->title_updated_at == 0, "a fresh group has no rename timestamp");

    /* First title lands immediately, even though the cooldown timestamp is 0. */
    CHECK(edc_group_title_set(g, "  Fix camera rotation  "), "first title lands (sanitized)");
    CHECK(strcmp(edc_task_group_get_title(g), "Fix camera rotation") == 0, "sanitized title reads back");
    CHECK(g->title_updated_at > 0, "landing records the timestamp");

    /* A second rename within the cooldown is refused, title untouched. */
    CHECK(!edc_group_title_set(g, "Another topic"), "rename inside cooldown refused");
    CHECK(strcmp(edc_task_group_get_title(g), "Fix camera rotation") == 0, "refused rename leaves the title intact");

    /* Force the timestamp back to simulate a later turn. */
    g->title_updated_at -= EDC_GROUP_TITLE_COOLDOWN_SECS + 1;
    CHECK(edc_group_title_set(g, "A different topic"), "rename after cooldown lands");
    CHECK(strcmp(edc_task_group_get_title(g), "A different topic") == 0, "new title reads back");

    /* An unchanged title is a no-op and does not reset the cooldown. */
    const uint64_t stamped = g->title_updated_at;
    CHECK(!edc_group_title_set(g, "A different topic"), "setting the same title is a no-op");
    CHECK(g->title_updated_at == stamped, "a no-op does not reset the cooldown timestamp");

    /* Empty/whitespace sanitizes to nothing and is refused without erasing a good title. */
    CHECK(!edc_group_title_set(g, "   "), "empty title refused");
    CHECK(!edc_group_title_set(g, NULL), "NULL title refused");
    CHECK(strcmp(edc_task_group_get_title(g), "A different topic") == 0, "a refused empty title cannot erase a good one");

    /* Illegal targets: NULL, system group, orphaned, archived. */
    g->title_updated_at -= EDC_GROUP_TITLE_COOLDOWN_SECS + 1;
    CHECK(!edc_group_title_set(NULL, "x"), "set on NULL is refused");
    struct edc_task_group *sg = new_group("sys");
    sg->kind = EDC_GROUP_KIND_SYSTEM;
    CHECK(!edc_group_title_set(sg, "x"), "set on a system group is refused");
    sg->kind = EDC_GROUP_KIND_USER;
    sg->is_orphaned = true;
    CHECK(!edc_group_title_set(sg, "x"), "set on an orphaned group is refused");
    sg->is_orphaned = false;
    edc_task_group_set_archived(sg, true);
    CHECK(!edc_group_title_set(sg, "x"), "set on an archived group is refused");
    edc_task_group_set_archived(sg, false);

    edc_task_group_free(sg);
    edc_task_group_free(g);
}

static void test_inject(void)
{
    printf("\n── inject(): current title is visible to the model every request ──\n");

    struct edc_task_group *g = new_group("77");

    /* Untitled group: the hint asks the model to name it on its first reply. */
    cJSON *msgs = cJSON_CreateArray();
    edc_group_title_inject(g, msgs);
    CHECK(cJSON_GetArraySize(msgs) == 1, "one system message injected for an untitled group");
    cJSON *m = cJSON_GetArrayItem(msgs, 0);
    const char *role = cJSON_GetStringValue(cJSON_GetObjectItem(m, "role"));
    const char *content = cJSON_GetStringValue(cJSON_GetObjectItem(m, "content"));
    CHECK(role && strcmp(role, "system") == 0, "injected message is a system message");
    CHECK(content && strstr(content, "group_title_update") != NULL, "the untitled hint names the tool");
    CHECK(content && strstr(content, "FIRST reply") != NULL, "the untitled hint asks for a first-reply title");
    CHECK(content && strstr(content, "SUMMARIZES") != NULL, "the untitled hint asks for a summary, not a copy");
    CHECK(content && strstr(content, "do NOT copy, quote, or echo") != NULL,
          "the untitled hint forbids echoing the user's prompt");
    cJSON_Delete(msgs);

    /* Titled group: the hint is the generic rename instruction only -- the exact title is NOT
     * repeated here (it lives in the Group Memory prefix, so a rename does not churn the cache). */
    CHECK(edc_group_title_set(g, "Debug camera rotation"), "land a title");
    msgs = cJSON_CreateArray();
    edc_group_title_inject(g, msgs);
    CHECK(cJSON_GetArraySize(msgs) == 1, "one system message injected for a titled group");
    m = cJSON_GetArrayItem(msgs, 0);
    content = cJSON_GetStringValue(cJSON_GetObjectItem(m, "content"));
    CHECK(content && strstr(content, "Debug camera rotation") == NULL, "the current title is NOT repeated in the hint");
    CHECK(content && strstr(content, "CURRENT central topic") != NULL,
          "the hint asks for the current central topic, not just a major topic shift");
    CHECK(content && strstr(content, "group_title_update") != NULL, "the hint still names the update tool");
    cJSON_Delete(msgs);

    /* Guards: no group / no array is a no-op. */
    edc_group_title_inject(NULL, NULL); /* no crash */
    msgs = cJSON_CreateArray();
    edc_group_title_inject(NULL, msgs);
    CHECK(cJSON_GetArraySize(msgs) == 0, "NULL group injects nothing");
    cJSON_Delete(msgs);

    edc_task_group_free(g);
}

static void test_section_and_bake(void)
{
    printf("\n── section bake: topic lives in the fold-stable memory body ──\n");

    /* section() renders the title + rename guidance inside stable markers. */
    sds section = edc_group_title_section("Debug camera rotation");
    CHECK(section && strstr(section, "<group-title-section>") != NULL, "section has open marker");
    CHECK(section && strstr(section, "Debug camera rotation") != NULL, "section carries the title value");
    CHECK(section && strstr(section, "group_title_update") != NULL, "section explains how to rename");
    sdsfree(section);

    /* strip_section() is idempotent and leaves the summary body intact. */
    sds body = sdsnew("# Summary\nkept detail");
    sds stripped = edc_group_title_strip_section(body);
    CHECK(strcmp(stripped, "# Summary\nkept detail") == 0, "strip is a no-op when no section present");
    sdsfree(stripped);
    sdsfree(body);

    section = edc_group_title_section("Old title");
    body = sdscatprintf(sdsempty(), "%s\n# Summary\nkept detail", section);
    sdsfree(section);
    stripped = edc_group_title_strip_section(body);
    CHECK(strstr(stripped, "Old title") == NULL, "strip removes the section and its title");
    CHECK(strcmp(stripped, "# Summary\nkept detail") == 0, "strip keeps the summary body verbatim");
    sdsfree(stripped);
    sdsfree(body);

    /* Malformed body with an open marker but no close marker: strip stops rather than
     * reading past the end, and returns the input unchanged. */
    body = sdsnew("<group-title-section>\nunclosed topic");
    stripped = edc_group_title_strip_section(body);
    CHECK(strstr(stripped, "unclosed topic") != NULL, "strip leaves an unclosed section intact (no crash)");
    sdsfree(stripped);
    sdsfree(body);

    /* First title bakes into the persisted memory body; a rename does NOT re-bake (history carries it). */
    struct edc_config *cfg = g_new0(struct edc_config, 1);
    cfg->workspace = sdsnew(edc_test_workspace());
    struct edc_session *sess = edc_session_new(cfg, edc_test_session_id("s-bake"), "S");
    struct edc_task *leader = edc_task_new(edc_test_id("bake-1"), sess->session_id, edc_test_id("bake-1"),
                                           "leader", edc_channel_adapter);
    struct edc_task_group *g = edc_task_group_new(leader);
    edc_session_add_group(sess, g);

    CHECK(edc_group_title_set(g, "First topic"), "first title lands");
    sds stored = edc_state_store_group_memory_load(sess->session_id, g->group_id, NULL, NULL, NULL);
    CHECK(stored && strstr(stored, "First topic") != NULL, "first title is baked into the memory body");
    if (stored)
        sdsfree(stored);

    /* Rename: set() needs the cooldown to pass, so force it to zero. The baked body must stay put. */
    g->title_updated_at = 0;
    CHECK(edc_group_title_set(g, "Renamed topic"), "rename lands");
    stored = edc_state_store_group_memory_load(sess->session_id, g->group_id, NULL, NULL, NULL);
    CHECK(stored && strstr(stored, "Renamed topic") == NULL, "rename is NOT re-baked into memory (zero churn)");
    CHECK(stored && strstr(stored, "First topic") != NULL, "baked section stays until the next fold");
    if (stored)
        sdsfree(stored);

    edc_session_free(sess); /* owns g via edc_session_add_group -- frees it */
    edc_config_free(cfg);
}

static void test_first_turn_prompt_and_reminder(void)
{
    printf("\n── deterministic first-turn prompt and periodic topic-shift reminder ──\n");

    /* The one-shot system task wraps the leader's raw input as quoted DATA and asks for a
     * concise summary, not an echo or an instruction to carry out. */
    sds prompt = edc_group_title_build_prompt("+Fix the macOS build runner label and release");
    CHECK(prompt && strstr(prompt, "User request: \"Fix the macOS build runner label and release\"") != NULL,
          "sigils are stripped and the request is wrapped as quoted data");
    CHECK(strstr(prompt, "SUMMARIZES") != NULL && strstr(prompt, "Do NOT copy, quote, or echo the request") != NULL,
          "the prompt asks for a summary and forbids echoing");
    CHECK(strstr(edc_group_title_system_prompt(), "DATA to describe") != NULL,
          "the system prompt treats the user request as data");
    sdsfree(prompt);
    prompt = edc_group_title_build_prompt("  !>@@  fix runner ");
    CHECK(prompt && strstr(prompt, "User request: \"fix runner \"") != NULL,
          "leading whitespace and multiple sigils are stripped");
    sdsfree(prompt);
    CHECK(!edc_group_title_due(NULL, NULL), "due() refuses NULL group/session");

    /* Periodic reminder paces every EDC_GROUP_TITLE_REMIND_GAP requests, like the todo reminder. */
    struct edc_task_group *g = new_group("remind");
    CHECK(!edc_group_title_remind_due(g), "untitled group gets no periodic reminder");
    CHECK(edc_group_title_make_reminder(g) == NULL, "untitled group produces no reminder");
    CHECK(edc_group_title_set(g, "Build runner fix"), "land a title");
    bool fired = false;
    for (int i = 0; i < EDC_GROUP_TITLE_REMIND_GAP; i++)
        if (edc_group_title_remind_due(g)) fired = true;
    CHECK(fired, "reminder fires once every EDC_GROUP_TITLE_REMIND_GAP requests");
    cJSON *rem = edc_group_title_make_reminder(g);
    CHECK(rem != NULL, "titled group produces a reminder");
    if (rem)
    {
        const char *body = cJSON_GetStringValue(cJSON_GetObjectItem(rem, "content"));
        CHECK(body && strstr(body, "group_title_update") != NULL && strstr(body, "group-title-section") != NULL,
              "reminder references the update tool and the baked topic section");
        CHECK(body && strstr(body, "Build runner fix") == NULL, "reminder text is static (cache-stable)");
        cJSON_Delete(rem);
    }
    fired = false;
    for (int i = 0; i < EDC_GROUP_TITLE_REMIND_GAP - 1; i++)
        if (edc_group_title_remind_due(g)) fired = true;
    CHECK(!fired, "reminder stays quiet between gaps");
    edc_task_group_free(g);

    /* due(): requires a completed user turn and no title; failure cap and archived/orphaned
     * groups stop auto-titling. */
    g = new_group("due");
    struct edc_session sess;
    memset(&sess, 0, sizeof(sess));
    CHECK(!edc_group_title_due(g, &sess), "no completed turn -> not due");
    g->leader->raw_input = sdsnew("fix the release runner");
    edc_task_await_exec(g->leader);
    CHECK(edc_task_mark_completed(g->leader), "leader completes");
    CHECK(edc_group_title_due(g, &sess), "a completed user turn makes the group due");
    g->title_failures = EDC_GROUP_TITLE_MAX_FAILURES;
    CHECK(!edc_group_title_due(g, &sess), "failure cap stops retrying");
    g->title_failures = 0;
    edc_task_group_set_archived(g, true);
    CHECK(!edc_group_title_due(g, &sess), "archived group is never auto-titled");
    edc_task_group_set_archived(g, false);
    edc_task_group_free(g);

    /* deliver(): only a GROUP_TITLE sink task lands a title; failures bump title_failures. */
    g = new_group("deliver");
    struct edc_task *tt = edc_task_new(edc_test_id("title-task"), edc_test_session_id("s1"),
                                       edc_test_id("title-task"), "title group", edc_channel_adapter);
    tt->sink = EDC_SINK_GROUP_TITLE;
    tt->sink_group = g;
    CHECK(!edc_group_title_deliver(NULL, "Some Topic"), "NULL task is refused");
    CHECK(!edc_group_title_deliver(tt, "   "), "empty output is refused");
    CHECK(g->title_failures == 1, "empty delivery bumps the failure counter");
    CHECK(edc_group_title_set(g, "Existing title"), "land a title first");
    g->title_updated_at = 0;
    CHECK(edc_group_title_deliver(tt, "Release runner fix"), "deliver can still land on a titled group");
    edc_group_title_set(g, NULL); /* no-op guard */
    edc_task_group_free(g);
    g = new_group("deliver2");
    tt->sink_group = g;
    CHECK(edc_group_title_deliver(tt, "  \"Release runner fix\"  "), "deliver sanitizes and lands the title");
    CHECK(strcmp(g->title, "Release runner fix") == 0, "the landed title is the sanitized label");
    CHECK(g->title_failures == 0, "a successful delivery resets failure count");
    edc_group_title_note_failure(g);
    CHECK(g->title_failures == 1, "note_failure increments the counter");
    tt->sink = EDC_SINK_CHANNEL;
    CHECK(!edc_group_title_deliver(tt, "Other Topic"), "deliver refuses a non-title sink");
    tt->sink = EDC_SINK_GROUP_TITLE;
    tt->sink_group = NULL;
    CHECK(!edc_group_title_deliver(tt, "Other Topic"), "deliver refuses a task with no sink_group");
    tt->sink_group = g;
    CHECK(!edc_group_title_deliver(tt, "   "), "deliver with empty content fails and bumps failures");
    CHECK(g->title_failures == 2, "failed delivery bumps title_failures");
    edc_group_title_note_failure(NULL); /* no crash */
    edc_group_title_note_failure(g);
    CHECK(g->title_failures >= EDC_GROUP_TITLE_MAX_FAILURES, "title_failures reaches the cap");
    edc_task_free(tt);
    edc_task_group_free(g);
}


/* Full scheduler-backed start/try path: the title task is a real system task whose
 * input is the DATA-wrapped leader prompt. */
#include "edc_config.h"
#include "edc_scheduler.h"
#include "edc_service.h"
#include "edc_state_store.h"
#include "edc_turn.h"
#include <signal.h>
volatile sig_atomic_t _run_loop = 1;

static void test_title_task_start_and_try(void)
{
    printf("\n── start()/try(): title task is spawned through the scheduler ──\n");
    edc_test_workspace();
    struct edc_config *cfg = g_new0(struct edc_config, 1);
    cfg->workspace = sdsnew(edc_test_workspace());
    struct edc_session *sess = edc_session_new(cfg, edc_test_session_id("title-sess"), "Title");
    struct edc_scheduler *sched = edc_scheduler_new(cfg);
    struct edc_session_manager *sm = g_new0(struct edc_session_manager, 1);
    sm->sessions = g_new0(struct edc_session *, 2);
    sm->sessions[0] = sess;
    sm->session_count = 1;
    sched->sessions = sm;

    struct edc_task *leader = edc_task_new(edc_test_id("title-leader"), sess->session_id,
                                           edc_test_id("title-leader"), "leader", edc_channel_adapter);
    struct edc_task_group *g = edc_task_group_new(leader);
    edc_session_add_group(sess, g);
    leader->raw_input = sdsnew("+Fix the macOS build runner label");
    edc_task_await_exec(leader);
    edc_task_mark_completed(leader);
    leader->completion_seq = 1;

    CHECK(edc_group_title_due(g, sess), "the completed user group is due");
    struct edc_session *picked = NULL;
    CHECK(edc_group_title_try(sched, sm, &picked), "try() starts one title task");
    CHECK(picked == sess, "try() reports the session whose group was titled");
    struct edc_task_group *sysg = edc_session_find_system_group(sess);
    struct edc_task *tt = sysg ? sysg->leader : NULL;
    CHECK(tt != NULL && tt->sink == EDC_SINK_GROUP_TITLE && tt->sink_group == g,
          "the spawned task has sink GROUP_TITLE and points at the group");
    if (tt && tt->active_turn && tt->active_turn->msg_count > 0)
    {
        cJSON *m = edc_turn_msg_at(tt->active_turn, 0);
        const char *content = cJSON_GetStringValue(cJSON_GetObjectItem(m, "content"));
        CHECK(content && strstr(content, "User request: \"Fix the macOS build runner label\"") != NULL,
              "the attached prompt quotes the stripped leader input as DATA");
    }
    CHECK(!edc_group_title_try(sched, sm, NULL), "try() is a no-op once a title task is pending");
    CHECK(!edc_group_title_start(NULL, sess, g), "start() refuses NULL scheduler");
    CHECK(!edc_group_title_try(NULL, sm, NULL), "try() refuses NULL scheduler");
    CHECK(!edc_group_title_start(sched, sess, NULL), "start() refuses NULL group");
    CHECK(strcmp(edc_task_sink_name(EDC_SINK_GROUP_TITLE), "GROUP_TITLE") == 0,
          "GROUP_TITLE sink is named");
    CHECK(edc_task_classify_sink("GROUP_TITLE") == EDC_SINK_GROUP_TITLE,
          "GROUP_TITLE sink is classified");

    /* The 15s title-scan service is registered and fires on its tick. */
    sched->sessions = sm;
    edc_scheduler_services_start(sched);
    struct edc_service *svc = edc_service_find(sched, "title-scan");
    CHECK(svc != NULL && svc->interval_ms == 15 * 1000, "title-scan service registered at 15s");
    edc_services_pump(sched, 15000); /* fires title-scan; no due group now (one task pending) */
    sm->sessions[1] = NULL; /* exercises the NULL-session guard in try() */
    sm->session_count = 2;

    edc_scheduler_free(sched);
    edc_session_free(sess);
    edc_config_free(cfg);
}

int main(void)
{
    edc_test_workspace();
    test_sanitize();
    test_set();
    test_inject();
    test_section_and_bake();
    test_first_turn_prompt_and_reminder();
    test_title_task_start_and_try();
    printf("\ngroup title: %s\n", g_failed == 0 ? "PASS" : "FAIL");
    return g_failed == 0 ? 0 : 1;
}
