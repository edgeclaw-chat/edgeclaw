/* Regression: an LLM-generated group title is sanitized into a single short display line, and a
 * group stores/persists exactly one title.
 *
 * The sidebar used to show only "Group <id>". Titles come from a one-shot system task whose raw
 * model answer can carry quotes, markdown headings, newlines or control characters. Those must be
 * flattened before they reach the sidebar (a newline would break the tree row), and an empty
 * answer must not erase a title that already landed.
 */

#include "edc_group_title.h"
#include "edc_session.h"
#include "edc_session_manager.h"
#include "edc_task.h"
#include "edc_task_group.h"
#include "test_ws.h"
#include "sds.h"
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

static void test_build_prompt(void)
{
    printf("\n── the title prompt wraps raw input as data ──\n");

    /* The raw input is a command fragment: weak followers must be told to NAME it, not run it,
     * and the sigil is syntax that must not leak into the title. */
    sds p = edc_group_title_build_prompt("+现在还有哪些待完成");
    CHECK(strstr(p, "short title") != NULL, "the prompt asks for a title");
    CHECK(strstr(p, "DATA") != NULL, "the prompt marks the text as data, not an instruction");
    CHECK(strstr(p, "现在还有哪些待完成") != NULL, "the request text itself is present");
    CHECK(!strstr(p, "\"+现在"), "the leading + sigil is stripped");
    sdsfree(p);

    p = edc_group_title_build_prompt("  !fix the camera rotation");
    CHECK(strstr(p, "fix the camera rotation") != NULL, "the ! shell sigil is stripped too");
    CHECK(!strstr(p, "\"!fix"), "the sigil does not leak into the quoted data");
    sdsfree(p);

    p = edc_group_title_build_prompt(NULL);
    CHECK(sdslen(p) > 0, "NULL input still yields a well-formed prompt");
    sdsfree(p);
}

static void test_group_title_storage(void)
{
    printf("\n── a group stores exactly one title ──\n");

    struct edc_task *leader = edc_task_new(edc_test_id("42"), edc_test_session_id("s1"), edc_test_id("42"),
                                           "leader", edc_channel_adapter);
    struct edc_task_group *g = edc_task_group_new(leader);
    CHECK(g != NULL, "group created");
    CHECK(strcmp(edc_task_group_get_title(g), "") == 0, "a fresh group is untitled");

    CHECK(edc_task_group_set_title(g, "Fix camera rotation"), "set title succeeds");
    CHECK(strcmp(edc_task_group_get_title(g), "Fix camera rotation") == 0, "title reads back");

    CHECK(!edc_task_group_set_title(g, "   "), "empty title refused");
    CHECK(strcmp(edc_task_group_get_title(g), "Fix camera rotation") == 0, "a failed round cannot erase a good title");

    CHECK(edc_task_group_set_title(g, "Rename the thing"), "a new title replaces the old");
    CHECK(strcmp(edc_task_group_get_title(g), "Rename the thing") == 0, "the replacement reads back");

    /* Delivery resets the failure streak; failures accumulate (the due() predicate uses the cap). */
    struct edc_task title_task;
    memset(&title_task, 0, sizeof(title_task));
    title_task.sink = EDC_SINK_GROUP_TITLE;
    title_task.sink_group = g;
    CHECK(edc_group_title_deliver(&title_task, "A good title"), "deliver lands a clean title");
    edc_group_title_note_failure(g);
    edc_group_title_note_failure(g);
    CHECK(g->title_failures == 2, "failed rounds accumulate");
    CHECK(edc_group_title_deliver(&title_task, "Another good title"), "a later success lands");
    CHECK(g->title_failures == 0, "a landed title clears the failure streak");

    CHECK(strcmp(edc_task_group_get_title(NULL), "") == 0, "NULL group has an empty title");
    CHECK(!edc_task_group_set_title(NULL, "x"), "set on NULL is refused");

    edc_task_group_free(g);
}

/* The auto-title gate: only a user group with a finished, input-bearing turn, no title yet,
 * not archived/orphaned, and below the retry cap is due. Every rejection branch is pinned here
 * (and each flips its coverage line). */
static void test_due(void)
{
    printf("\n── the auto-title gate ──\n");

    struct edc_session sess;
    memset(&sess, 0, sizeof(sess));
    sess.session_id = edc_test_id("s-due");
    /* groups=NULL => no system group => no pending system task. */

    struct edc_task *leader = edc_task_new(edc_test_id("100"), sess.session_id, edc_test_id("100"),
                                           "leader", edc_channel_adapter);
    struct edc_task_group *g = edc_task_group_new(leader);
    leader->raw_input = sdsnew("+fix the camera preview");

    CHECK(!edc_group_title_due(NULL, &sess), "NULL group is not due");
    CHECK(!edc_group_title_due(g, NULL), "NULL session is not due");
    CHECK(!edc_group_title_due(g, &sess), "a group with no finished turn is not due");
    leader->life = EDC_LIFE_COMPLETED;
    CHECK(edc_group_title_due(g, &sess), "a finished leader with input is due");

    g->kind = EDC_GROUP_KIND_SYSTEM;
    CHECK(!edc_group_title_due(g, &sess), "a system group is never due");
    g->kind = EDC_GROUP_KIND_USER;

    CHECK(edc_task_group_set_title(g, "Some title"), "set a title");
    CHECK(!edc_group_title_due(g, &sess), "a group that already has a title is not due");
    /* Clear it directly (set_title refuses empty) to continue testing the remaining gates. */
    sdsfree(g->title);
    g->title = sdsempty();

    g->is_orphaned = true;
    CHECK(!edc_group_title_due(g, &sess), "an orphaned group is not due");
    g->is_orphaned = false;
    edc_task_group_set_archived(g, true);
    CHECK(!edc_group_title_due(g, &sess), "an archived group is not due");
    edc_task_group_set_archived(g, false);

    g->title_failures = EDC_GROUP_TITLE_MAX_FAILURES;
    CHECK(!edc_group_title_due(g, &sess), "a group past the retry cap is not due");
    g->title_failures = 0;

    /* A memory-sink member does not count as a finished user turn. */
    leader->life = EDC_LIFE_ALIVE;
    leader->sink = EDC_SINK_GROUP_TITLE;
    CHECK(!edc_group_title_due(g, &sess), "a memory-sink member does not make the group due");
    leader->sink = EDC_SINK_CHANNEL;
    leader->life = EDC_LIFE_COMPLETED;
    sdsfree(leader->raw_input);
    leader->raw_input = sdsempty();
    CHECK(!edc_group_title_due(g, &sess), "a finished turn with no input is not due");

    edc_task_group_free(g);
}

/* Cheap early-return paths of the scan/delivery entry points. */
static void test_entry_guards(void)
{
    printf("\n── the scan/delivery guards ──\n");

    struct edc_session_manager empty;
    memset(&empty, 0, sizeof(empty));
    CHECK(!edc_group_title_try(NULL, &empty, NULL), "try with NULL scheduler is false");
    CHECK(!edc_group_title_try((struct edc_scheduler *)1, NULL, NULL), "try with NULL manager is false");

    struct edc_session *out = (struct edc_session *)1;
    CHECK(!edc_group_title_try(NULL, NULL, &out), "try clears the out-session on the guard path");
    CHECK(out == NULL, "out-session was reset");

    struct edc_task t;
    memset(&t, 0, sizeof(t));
    CHECK(!edc_group_title_deliver(NULL, "title"), "deliver with NULL task is false");
    CHECK(!edc_group_title_deliver(&t, "title"), "deliver with a non-title sink is false");
    t.sink = EDC_SINK_GROUP_TITLE;
    CHECK(!edc_group_title_deliver(&t, "title"), "deliver with no sink group is false");
    edc_group_title_note_failure(NULL); /* no crash */
}

int main(void)
{
    test_sanitize();
    test_entry_guards();
    test_build_prompt();
    test_due();
    test_group_title_storage();
    printf("\ngroup title: %s\n", g_failed == 0 ? "PASS" : "FAIL");
    return g_failed == 0 ? 0 : 1;
}
