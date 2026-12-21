#include "edc_turn.h"
#include "edc_task.h"
#include "edc_state_store.h"
#include "edc_token_estimate.h"
#include "edc_datetime_utils.h"
#include "edc_compat.h"
#include "edc_string_utils.h"
#include "log.h"

#include <inttypes.h>
#include <stdio.h>
#include <time.h>

static uint64_t g_msg_seq;

static sds edc_message_new_id(void)
{
    const uint64_t ms = (uint64_t)edc_datetime_now_ms();
    return sdscatprintf(sdsempty(), "m%" PRIu64 "_%" PRIu64, ms, g_msg_seq++);
}

void edc_turn_set_key(struct edc_turn *turn, int64_t session_id, int64_t group_id,
                      int64_t task_id, int turn_ord)
{
    if (!turn)
        return;
    turn->task_id = task_id;
    turn->session_id = session_id;
    turn->group_id = group_id;
    turn->turn_ord = turn_ord;
}

bool edc_turn_add_message(struct edc_turn *turn, cJSON *msg)
{
    if (!turn || !msg)
    {
        if (msg)
            cJSON_Delete(msg);
        return false;
    }

    cJSON *content = cJSON_GetObjectItem(msg, "content");
    sds valid_utf8 = edc_str_utf8_make_valid(cJSON_GetStringValue(content), -1);
    cJSON *valid_content = cJSON_CreateString(valid_utf8);
    sdsfree(valid_utf8);
    cJSON_ReplaceItemInObject(msg, "content", valid_content);

    if (!cJSON_HasObjectItem(msg, "ts"))
    {
        sds ts = edc_datetime_timestamp();
        cJSON_AddStringToObject(msg, "ts", ts ? ts : "");
        sdsfree(ts);
    }
    if (!cJSON_HasObjectItem(msg, "id"))
    {
        sds id = edc_message_new_id();
        cJSON_AddStringToObject(msg, "id", id);
        sdsfree(id);
    }
    if (!cJSON_HasObjectItem(msg, "render"))
        cJSON_AddStringToObject(msg, "render", "plain");

    const int ord = turn->msg_count;
    const bool ok = edc_state_ensure_turn(turn->session_id, turn->group_id, turn->task_id,
                                          turn->turn_ord) &&
                    edc_msg_append(turn->task_id, turn->turn_ord, ord, msg,
                                   edc_token_estimate_msg(msg));
    if (ok)
    {
        turn->msg_count++;
        if (turn->memo_prefix > turn->msg_count)
            turn->memo_prefix = turn->msg_count;
        if (turn->folded_prefix > turn->msg_count)
            turn->folded_prefix = turn->msg_count;
    }
    else
    {
        log_error("turn: message NOT persisted (task=%s turn=%d ord=%d) -- is the state "
                  "store open?",
                  edc_id_str(turn->task_id), turn->turn_ord, ord);
    }

    cJSON_Delete(msg);
    return ok;
}

bool edc_turn_add_user_message(struct edc_turn *turn, const char *content)
{
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "role", "user");
    cJSON_AddStringToObject(msg, "content", content);
    return edc_turn_add_message(turn, msg);
}

bool edc_turn_add_extra_message(struct edc_turn *turn, int role, bool synthetic, const char *content)
{
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "role", role == EDC_MSG_SYSTEM ? "system" : "user");
    cJSON_AddStringToObject(msg, "content", content);
    if (synthetic)
        cJSON_AddTrueToObject(msg, "synthetic");
    return edc_turn_add_message(turn, msg);
}

bool edc_turn_add_assistant_message(struct edc_turn *turn, cJSON *msg)
{
    return edc_turn_add_message(turn, msg);
}

bool edc_turn_add_tool_message(struct edc_turn *turn, const char *tool_call_id, const char *name, const char *content)
{
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "role", "tool");
    cJSON_AddStringToObject(msg, "tool_call_id", tool_call_id);
    cJSON_AddStringToObject(msg, "name", name);
    cJSON_AddStringToObject(msg, "content", content);
    return edc_turn_add_message(turn, msg);
}

bool edc_turn_add_assistant_tool_call(struct edc_turn *turn, const char *call_id, const char *name, cJSON *args)
{
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "role", "assistant");

    char *args_s = args ? cJSON_PrintUnformatted(args) : NULL;
    cJSON *call = cJSON_CreateObject();
    cJSON_AddStringToObject(call, "id", call_id ? call_id : "");
    cJSON_AddStringToObject(call, "type", "function");
    cJSON *fn = cJSON_CreateObject();
    cJSON_AddStringToObject(fn, "name", name ? name : "");
    cJSON_AddStringToObject(fn, "arguments", args_s ? args_s : "{}");
    if (args_s)
        cJSON_free(args_s);
    cJSON_AddItemToObject(call, "function", fn);

    cJSON *calls = cJSON_CreateArray();
    cJSON_AddItemToArray(calls, call);
    cJSON_AddItemToObject(msg, "tool_calls", calls);

    return edc_turn_add_message(turn, msg);
}

struct edc_turn *edc_turn_new()
{
    return g_new0(struct edc_turn, 1);
}

struct edc_turn *edc_turn_new_for(int64_t session_id, int64_t group_id,
                                  int64_t task_id, int turn_ord)
{
    struct edc_turn *turn = edc_turn_new();
    edc_turn_set_key(turn, session_id, group_id, task_id, turn_ord);
    return turn;
}

void edc_turn_free(struct edc_turn *turn)
{
    if (!turn)
        return;
    free(turn);
}

cJSON *edc_turn_msg_at(const struct edc_turn *turn, int idx)
{
    if (!turn || idx < 0 || idx >= turn->msg_count)
        return NULL;
    return edc_msg_get(turn->task_id, turn->turn_ord, idx);
}

cJSON *edc_turn_msgs(const struct edc_turn *turn, int from, int to)
{
    if (!turn)
        return NULL;
    if (to < 0)
        to = turn->msg_count;
    if (from < 0)
        from = 0;
    if (to <= from)
        return NULL;

    struct edc_msg_span span;
    if (!edc_msg_span_load(turn->task_id, turn->turn_ord, from, to, &span))
        return NULL;

    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < span.n; i++)
    {
        if (span.items[i])
            cJSON_AddItemToArray(arr, span.items[i]);
    }
    free(span.items);

    if (cJSON_GetArraySize(arr) == 0)
    {
        cJSON_Delete(arr);
        return NULL;
    }
    return arr;
}

int64_t edc_turn_tokens_from(const struct edc_turn *turn, int from)
{
    if (!turn)
        return 0;
    return edc_msg_turn_tokens_from(turn->task_id, turn->turn_ord, from);
}

sds edc_turn_render_message(const cJSON *msg)
{
    if (!msg)
        return sdsempty();
    const char *role = cJSON_GetStringValue(cJSON_GetObjectItem((cJSON *)msg, "role"));
    const char *content = cJSON_GetStringValue(cJSON_GetObjectItem((cJSON *)msg, "content"));
    const char *ts = cJSON_GetStringValue(cJSON_GetObjectItem((cJSON *)msg, "ts"));
    sds line = sdscatprintf(sdsempty(), "%s  %s: %s", (ts && ts[0]) ? ts : "?", role ? role : "?",
                            content ? content : "");

    cJSON *calls = cJSON_GetObjectItem((cJSON *)msg, "tool_calls");
    if (calls && cJSON_IsArray(calls))
    {
        cJSON *call;
        cJSON_ArrayForEach(call, calls)
        {
            cJSON *fn = cJSON_GetObjectItem(call, "function");
            const char *name = fn ? cJSON_GetStringValue(cJSON_GetObjectItem(fn, "name")) : NULL;
            const char *args = fn ? cJSON_GetStringValue(cJSON_GetObjectItem(fn, "arguments")) : NULL;
            line = sdscatprintf(line, "\n  -> call %s(%s)", name ? name : "?", args ? args : "{}");
        }
    }
    return line;
}
