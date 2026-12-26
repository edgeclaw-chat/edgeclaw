#include "edc_tools_group_title.h"

#include "edc_error.h"
#include "edc_group_title.h"
#include "edc_param_types.h"
#include "edc_task.h"
#include "edc_task_group.h"
#include "edc_tool_params_json.h"
#include "edc_toolbox.h"
#include "edc_tools.h"
#include "sds.h"
#include <cJSON.h>
#include <stdlib.h>
#include <string.h>

static void group_title_update_exec(struct edc_toolbox_call_ctx *ctx, struct edc_tool *tool, cJSON *args,
                                    void (*callback)(struct edc_toolbox_call_ctx *, sds, EdcError *))
{
    (void)tool;
    const char *raw = cJSON_GetStringValue(cJSON_GetObjectItem(args, "title"));
    if (!raw || !*raw)
    {
        sds msg = sdsnew("Error: `title` is required.");
        callback(ctx, msg, edc_error_new(EDC_ERR_INVAL, "%s", msg));
        return;
    }

    struct edc_task_group *group = ctx && ctx->task ? ctx->task->group : NULL;
    if (!group)
    {
        sds msg = sdsnew("Error: this call has no owning chat group, so there is no title to update.");
        callback(ctx, msg, edc_error_new(EDC_ERR_INVAL, "%s", msg));
        return;
    }

    const char *before = edc_task_group_get_title(group);
    if (!edc_group_title_set(group, raw))
    {
        sds msg = sdscatprintf(sdsempty(),
                               "Title unchanged — it stays \"%s\". Either it is the same title, it was changed "
                               "too recently, or this group cannot be renamed.",
                               before && *before ? before : "(untitled)");
        callback(ctx, msg, NULL);
        return;
    }

    const char *now = edc_task_group_get_title(group);
    sds out = sdscatprintf(sdsempty(), "Group title updated to: %s", now);
    sds header = sdsnew("group_title_update");
    edc_toolbox_emit_tool_message_plain(ctx, header, out);
    sdsfree(header);
    callback(ctx, out, NULL);
}

void edc_tools_group_title_register(struct edc_toolbox *tb)
{
    const char *desc =
        "Set the short display title of the current chat group. The group title is what the user sees in the "
        "sidebar to locate this conversation. Call it with a short title (at most 8 words) on your first reply in "
        "a new group, and again only when the discussion has shifted to a substantially different topic. A title "
        "that just changed cannot be changed again for a short cooldown.";
    static const char *const params =
        "{\"type\":\"object\","
        "\"properties\":{"
        "\"title\":{\"type\":\"string\",\"description\":\"Short title (at most 8 words)\"}"
        "},\"required\":[\"title\"]}";
    struct edc_tool *tool = edc_tool_new_json("group_title_update", desc, params, group_title_update_exec);
    edc_tool_set_snippet(tool, "Set this chat group's display title");
    edc_tool_set_scope(tool, EDC_TOOL_SCOPE_NORMAL);
    edc_toolbox_register(tb, tool);
}
