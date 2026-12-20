/* The group_title_update tool, exercised through the real toolbox chain (registration →
 * parameter parse → exec → callback). It writes the calling task's group title via the shared
 * edc_group_title_set() core; the cooldown and validation live there and are pinned here too. */
#include "edc_compat.h"
#include "test_ws.h"
#include "edc_config.h"
#include "edc_error.h"
#include "edc_group_title.h"
#include "edc_session.h"
#include "edc_task.h"
#include "edc_task_group.h"
#include "edc_toolbox.h"
#include "edc_tools.h"
#include "edc_tools_group_title.h"
#include "log.h"
#include "sds.h"
#include <cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uthash.h>

static int g_failed = 0;
static int g_passed = 0;
#define CHECK(cond, msg)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(cond))                                                                                                   \
        {                                                                                                              \
            printf("  FAIL: %s (line %d)\n", (msg), __LINE__);                                                         \
            g_failed++;                                                                                                \
        }                                                                                                              \
        else                                                                                                           \
            g_passed++;                                                                                                \
    } while (0)

struct capture
{
    sds result;
    EdcError *error;
    int calls;
};

static void capture_cb(struct edc_toolbox_call_ctx *ctx, sds result, EdcError *error)
{
    struct capture *c = (struct capture *)ctx->priv;
    c->calls++;
    if (c->result)
        sdsfree(c->result);
    c->result = result ? sdsdup(result) : NULL;
    c->error = error;
}

static struct capture run_tool(struct edc_toolbox *tb, struct edc_task *task, const char *args_json)
{
    struct capture c = {0};
    struct edc_toolbox_call_ctx *ctx = edc_toolbox_call_ctx_new(tb, edc_channel_adapter, NULL, task, &c);
    cJSON *args = args_json ? cJSON_Parse(args_json) : NULL;
    if (!args)
        args = cJSON_CreateObject();
    edc_toolbox_exec(ctx, "group_title_update", args, capture_cb);
    cJSON_Delete(args);
    edc_toolbox_call_ctx_free(ctx);
    return c;
}

static void free_capture(struct capture *c)
{
    if (c->result)
        sdsfree(c->result);
    if (c->error)
        edc_error_free(c->error);
    memset(c, 0, sizeof(*c));
}

int main(void)
{
    edc_test_workspace();
    struct edc_config *cfg = g_new0(struct edc_config, 1);
    cfg->workspace = sdsnew(edc_test_workspace());
    cfg->tool_max_output_size = 10000;

    struct edc_session *session = edc_session_new(cfg, edc_test_session_id("s1"), "S1");
    struct edc_task *task = edc_task_new(edc_test_id("100"), edc_test_session_id("s1"), edc_test_id("100"),
                                         "fix the camera rotation", edc_channel_adapter);
    struct edc_task_group *group = edc_task_group_new(task);
    edc_session_add_group(session, group); /* binds group->session */

    struct edc_toolbox *tb = edc_toolbox_new(cfg, NULL, NULL);
    edc_tools_group_title_register(tb);

    /* registered with NORMAL scope, callable */
    struct edc_tool *found = NULL;
    HASH_FIND_STR(tb->tools, "group_title_update", found);
    CHECK(found != NULL, "group_title_update is registered");
    CHECK(found && found->scope == EDC_TOOL_SCOPE_NORMAL, "it is a normal-scope tool");

    printf("\n── group_title_update: missing title is an error ──\n");
    struct capture miss = run_tool(tb, task, "{}");
    CHECK(miss.calls == 1 && miss.error != NULL, "missing title is refused with an error");
    free_capture(&miss);

    printf("\n── group_title_update: first title lands ──\n");
    struct capture ok = run_tool(tb, task, "{\"title\":\"  Fix the camera rotation  \"}");
    CHECK(ok.calls == 1 && ok.error == NULL, "valid title succeeds");
    CHECK(strcmp(edc_task_group_get_title(group), "Fix the camera rotation") == 0, "the group's title was set (sanitized)");
    CHECK(ok.result && strstr(ok.result, "Fix the camera rotation") != NULL, "the result echoes the new title");
    free_capture(&ok);

    printf("\n── group_title_update: cooldown / unchanged is a soft refusal ──\n");
    /* Immediately calling again (inside the cooldown, or unchanged) is not an error the model
     * should retry: it gets a message naming the current title. */
    struct capture refused = run_tool(tb, task, "{\"title\":\"Totally different topic\"}");
    CHECK(refused.calls == 1 && refused.error == NULL, "a refused rename is not a hard error");
    CHECK(refused.result && strstr(refused.result, "Fix the camera rotation") != NULL,
          "the refusal names the current title");
    CHECK(strcmp(edc_task_group_get_title(group), "Fix the camera rotation") == 0, "the title was not changed");
    free_capture(&refused);

    printf("\n── group_title_update: no owning group ──\n");
    struct edc_task *orphan = edc_task_new(edc_test_id("999"), edc_test_session_id("s1"), edc_test_id("999"),
                                           "orphan", edc_channel_adapter);
    struct capture nogroup = run_tool(tb, orphan, "{\"title\":\"x\"}");
    CHECK(nogroup.calls == 1 && nogroup.error != NULL, "a task with no group is refused");
    free_capture(&nogroup);
    edc_task_free(orphan);

    printf("\ngroup title tool: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
