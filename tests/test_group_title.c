/* Regression: a group title is owned by edc_group_title — the tool calls set() to write it and
 * inject() makes the current title visible to the model on every request. This pins:
 *  - sanitizing (single short display line, no control chars / markdown / broken UTF-8);
 *  - set(): first title lands, cooldown/rate-limit and no-op/illegal-group refusals;
 *  - inject(): an untitled group gets the "name it" hint; a titled group gets only the generic
 *    rename instruction (the current title lives in the Group Memory prefix, not here).
 */

#include "edc_group_title.h"
#include "edc_session.h"
#include "edc_session_manager.h"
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
    CHECK(content && strstr(content, "substantially different") != NULL, "the hint gates renames on a topic shift");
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

int main(void)
{
    test_sanitize();
    test_set();
    test_inject();
    printf("\ngroup title: %s\n", g_failed == 0 ? "PASS" : "FAIL");
    return g_failed == 0 ? 0 : 1;
}
