#include "edc_toolbox_actor.h"
#include "edc_actor.h"
#include "edc_compat.h"
#include "edc_error.h"
#include "edc_redact.h"
#include "edc_scheduler.h"
#include "edc_session.h"
#include "edc_task.h"
#include "edc_toolbox.h"
#include "edc_tools.h"
#include "log.h"
#include "sds.h"
#include <stdlib.h>
#include <string.h>

static edc_actor_t *g_toolbox_actor = NULL;

static void toolbox_notify_tool_started(edc_actor_t *actor, edc_actor_t *to, void *request_id,
                                        struct edc_toolbox_actor_req *req)
{
    if (!to || !req || !req->call_id)
        return;
    edc_actor_send(to, edc_actor_msg_new(BC_ACTOR_MSG_TOOL_STARTED, actor, request_id, strdup(req->call_id), free));
}

struct edc_toolbox_actor_exec_ctx
{
    struct edc_toolbox_actor_req *req;
    edc_actor_t *actor;
    edc_actor_msg_t *msg;
};

static struct edc_toolbox_actor_exec_ctx *edc_toolbox_actor_exec_ctx_new(edc_actor_t *actor, edc_actor_msg_t *msg,
                                                                         struct edc_toolbox_actor_req *req)
{
    struct edc_toolbox_actor_exec_ctx *ctx = g_new0(struct edc_toolbox_actor_exec_ctx, 1);
    ctx->actor = actor;
    ctx->msg = msg;
    ctx->req = req;
    return ctx;
}

static void edc_toolbox_actor_inflight_add(edc_toolbox_actor_state_t *state, struct edc_toolbox_call_ctx *call)
{
    if (state->inflight_count == state->inflight_cap)
    {
        size_t cap = state->inflight_cap ? state->inflight_cap * 2 : 4;
        struct edc_toolbox_call_ctx **grown = realloc(state->inflight, cap * sizeof(*grown));
        if (!grown)
            return;
        state->inflight = grown;
        state->inflight_cap = cap;
    }
    state->inflight[state->inflight_count++] = call;
}

static void edc_toolbox_actor_inflight_remove(edc_toolbox_actor_state_t *state, struct edc_toolbox_call_ctx *call)
{
    for (size_t i = 0; i < state->inflight_count; i++)
    {
        if (state->inflight[i] == call)
        {
            state->inflight[i] = state->inflight[--state->inflight_count];
            return;
        }
    }
}

static void edc_toolbox_actor_inflight_free(struct edc_toolbox_call_ctx *call)
{
    if (!call)
        return;

    struct edc_toolbox_actor_exec_ctx *exec = call->priv;
    if (exec)
    {
        struct edc_toolbox_actor_req *req = exec->req;
        if (exec->msg)
        {
            exec->msg->data = NULL;
            edc_actor_msg_free(exec->msg);
        }
        while (req)
        {
            struct edc_toolbox_actor_req *next = req->next;
            edc_toolbox_actor_req_free(req);
            req = next;
        }
        free(exec);
    }
    edc_toolbox_call_ctx_free(call);
}

static const char _HINT[] = "\n\n[Analyze the error above and try a different approach.]";
#define EDC_TOOL_OUTPUT_MAX_LINES ((size_t)2000)

static size_t preview_end(const char *p, size_t len, size_t cap, size_t *out_lines, size_t *out_total_lines)
{
    size_t total_lines = 0, shown_lines = 0, last_boundary = 0, pos = 0;
    while (pos < len)
    {
        size_t nl = pos;
        while (nl < len && p[nl] != '\n')
            nl++;
        const size_t line_end = (nl < len) ? nl + 1 : nl;
        total_lines++;
        if (line_end <= cap && shown_lines < EDC_TOOL_OUTPUT_MAX_LINES)
        {
            shown_lines++;
            last_boundary = line_end;
        }
        pos = line_end;
    }
    if (out_lines)
        *out_lines = shown_lines;
    if (out_total_lines)
        *out_total_lines = total_lines;
    return last_boundary > 0 ? last_boundary : cap;
}

static sds edc_toolbox_actor_cap_result(edc_toolbox_actor_state_t *state, struct edc_toolbox_call_ctx *tb_ctx,
                                        struct edc_toolbox_actor_req *req, sds result)
{
    const size_t len = sdslen(result);
    size_t cap = (size_t)state->toolbox->conf->tool_max_output_size;
    if (cap == 0 || cap > len)
        cap = len;

    size_t lines = 0;
    for (size_t i = 0; i < len; i++)
        if (result[i] == '\n')
            lines++;
    if (len > 0 && result[len - 1] != '\n')
        lines++;
    if (len <= cap && lines <= EDC_TOOL_OUTPUT_MAX_LINES)
        return result;

    const char *session_id = NULL;
    if (tb_ctx->task && tb_ctx->task->group && tb_ctx->task->group->session)
        session_id = edc_id_str(tb_ctx->task->group->session->session_id);
    sds path = edc_toolbox_spill_output(state->toolbox, req->name, session_id, result, len);

    size_t shown_lines = 0, total_lines = 0;
    size_t keep = preview_end(result, len, cap, &shown_lines, &total_lines);
    const bool byte_cut = (keep == cap) && (shown_lines == 0);

    sds out = sdsempty();
    out = sdscatprintf(out, "[truncated: showing %zu of %zu lines (%zu of %zu bytes)%s]\n", shown_lines,
                       total_lines > 0 ? total_lines : 1, keep, len, byte_cut ? ", cut mid-line" : "");
    if (path)
        out = sdscatprintf(out, "[full output: %s (read it with read_file offset/limit)]\n", path);
    else
        out = sdscat(out, "[full output could not be saved; narrow the query to see more]\n");
    out = sdscatlen(out, result, keep);

    if (path)
        sdsfree(path);
    sdsfree(result);
    return out;
}

static void edc_toolbox_actor_callback(struct edc_toolbox_call_ctx *tb_ctx, sds result, EdcError *error)
{
    if (error)
    {
        if (result)
        {
            sdsfree(result);
            result = NULL;
        }
        result = sdsnew(error->message ? error->message : "unknown error");
        result = sdscat(result, _HINT);
        edc_error_free(error);
    }

    if (!result)
    {
        result = sdsnew("");
    }

    if (!tb_ctx)
    {
        sdsfree(result);
        return;
    }

    struct edc_toolbox_actor_exec_ctx *ctx = tb_ctx->priv;
    struct edc_toolbox_actor_req *req = ctx->req;
    edc_actor_msg_t *msg = ctx->msg;
    edc_actor_t *actor = ctx->actor;
    edc_toolbox_actor_state_t *state = (edc_toolbox_actor_state_t *)actor->state;

    char *args = cJSON_PrintUnformatted(req->args);
    log_debug("tool call request name = %s, args = %s, result_len = %zu", req->name, args, sdslen(result));
    cJSON_free(args);

    const bool keep_full = tb_ctx->tool && tb_ctx->tool->keep_full_output;

    {
        sds scrubbed = edc_redact_secrets(result);
        if (scrubbed)
        {
            sdsfree(result);
            result = scrubbed;
        }
    }

    if (!keep_full)
        result = edc_toolbox_actor_cap_result(state, tb_ctx, req, result);

    req->result = result;

    struct edc_toolbox_actor_req *next = req->next;
    edc_actor_send(msg->from, edc_actor_msg_new(BC_ACTOR_MSG_TOOL_RESPONSE, actor, msg->request_id, req,
                                                (edc_actor_data_free_fn)edc_toolbox_actor_req_free));

    if (next)
    {
        req = next;
        ctx->req = req;
        toolbox_notify_tool_started(actor, msg->from, msg->request_id, req);
        edc_toolbox_exec(tb_ctx, req->name, req->args, edc_toolbox_actor_callback);
    }
    else
    {
        msg->data = NULL;
        edc_toolbox_actor_inflight_remove(state, tb_ctx);
        edc_toolbox_call_ctx_free(tb_ctx);
        edc_actor_msg_free(msg);
        free(ctx);
    }
}

static void edc_toolbox_actor_handler(edc_actor_t *actor, edc_actor_msg_t *msg)
{
    edc_toolbox_actor_state_t *state = (edc_toolbox_actor_state_t *)actor->state;
    struct edc_toolbox_actor_req *req = (struct edc_toolbox_actor_req *)msg->data;

    switch (msg->type)
    {
    case BC_ACTOR_MSG_TOOL_REQUEST: {
        struct edc_toolbox_call_ctx *ctx =
            edc_toolbox_call_ctx_new(state->toolbox, req->call_from_type, msg->request_id, req->task,
                                     edc_toolbox_actor_exec_ctx_new(actor, msg, req));
        if (ctx)
            edc_toolbox_actor_inflight_add(state, ctx);
        toolbox_notify_tool_started(actor, msg->from, msg->request_id, req);
        edc_toolbox_exec(ctx, req->name, req->args, edc_toolbox_actor_callback);
        break;
    }
    default:
        edc_actor_msg_free(msg);
        break;
    }
}

void edc_toolbox_actor_free(edc_actor_t *actor)
{
    edc_toolbox_actor_state_t *state = (edc_toolbox_actor_state_t *)actor->state;
    if (g_toolbox_actor == actor)
        g_toolbox_actor = NULL;
    for (size_t i = 0; i < state->inflight_count; i++)
        edc_toolbox_actor_inflight_free(state->inflight[i]);
    free(state->inflight);
    free(state);
    edc_actor_free(actor);
}

void edc_toolbox_actor_req_free(struct edc_toolbox_actor_req *req)
{
    if (!req)
        return;

    if (req->name)
    {
        sdsfree(req->name);
    }

    if (req->call_id)
    {
        sdsfree(req->call_id);
    }
    if (req->args)
    {

        cJSON_Delete(req->args);
    }
    if (req->result)
    {
        sdsfree(req->result);
    }
    free(req);
}

struct edc_toolbox_actor_req *edc_toolbox_actor_req_new(sds name, cJSON *args, sds call_id,
                                                        edc_channel_type call_from_type, struct edc_task *task)
{
    struct edc_toolbox_actor_req *req = g_new0(struct edc_toolbox_actor_req, 1);
    req->name = name;
    req->args = args;
    req->call_id = call_id;
    req->next = NULL;
    req->call_from_type = call_from_type;
    req->task = task;
    return req;
}

edc_actor_t *edc_toolbox_actor_new(struct edc_toolbox *toolbox)
{
    edc_toolbox_actor_state_t *state = g_new0(edc_toolbox_actor_state_t, 1);
    state->toolbox = toolbox;

    return edc_actor_new("edc_toolbox_actor", edc_toolbox_actor_handler, state);
}

static void edc_toolbox_actor_send_chain(edc_actor_t *actor, struct edc_scheduler *sched, void *request_id,
                                         struct edc_toolbox_actor_req *chain)
{
    edc_actor_send(actor, edc_actor_msg_new(BC_ACTOR_MSG_TOOL_REQUEST, edc_scheduler_get_actor(sched), request_id,
                                            chain, (edc_actor_data_free_fn)edc_toolbox_actor_req_free));
}

void edc_toolbox_actor_dispatch(edc_actor_t *actor, struct edc_scheduler *sched, struct edc_task *task, void *llm_resp,
                                void *request_id)
{
    if (!actor || !task || !llm_resp)
        return;

    struct edc_llm_actor_resp *resp = llm_resp;

    if ((resp->reasoning_content && sdslen(resp->reasoning_content) > 0) ||
        (resp->content && sdslen(resp->content) > 0))
    {
        sds content = (resp->content && sdslen(resp->content) > 0) ? resp->content : resp->reasoning_content;
        sds text = sdscatprintf(sdsempty(), "%s", content);
        if (sched && sched->send_reply)
            sched->send_reply(sched, task, text, EDC_CHANNEL_MESSAGE_THOUGHT_TYPE, request_id);
        sdsfree(text);
    }

    if (!resp->tool_calls)
        return;

    struct edc_toolbox_actor_req *head = edc_toolbox_actor_req_new(NULL, NULL, NULL, task->channel_type, task);
    struct edc_toolbox_actor_req *req = head;

    for (unsigned i = 0; i < utarray_len(resp->tool_calls); i++)
    {
        struct edc_llm_chat_tool_call *tool_call = (struct edc_llm_chat_tool_call *)utarray_eltptr(resp->tool_calls, i);
        if (tool_call->type == BC_LLM_TOOL_CALL_TYPE_FUNCTION)
        {
            req->next = edc_toolbox_actor_req_new(tool_call->function.name, tool_call->function.arguments,
                                                  tool_call->id, task->channel_type, task);
            req = req->next;
            tool_call->function.arguments = NULL;
            tool_call->function.name = NULL;
            tool_call->id = NULL;
        }
    }

    req = head->next;
    edc_toolbox_actor_req_free(head);
    if (req)
        edc_toolbox_actor_send_chain(actor, sched, request_id, req);
}

int edc_toolbox_actor_redispatch(edc_actor_t *actor, struct edc_scheduler *sched, struct edc_task *task,
                                 void *request_id)
{
    if (!actor || !task)
        return 0;

    struct edc_toolbox_actor_req *head = edc_toolbox_actor_req_new(NULL, NULL, NULL, task->channel_type, task);
    struct edc_toolbox_actor_req *tail = head;
    int count = 0;

    struct edc_tool_call_record *rec;
    for (rec = task->tool_calls; rec; rec = rec->next)
    {
        if (rec->status != TOOL_CALL_PENDING)
            continue;
        tail->next = edc_toolbox_actor_req_new(rec->name ? sdsdup(rec->name) : sdsempty(),
                                               rec->args ? cJSON_Duplicate(rec->args, 1) : NULL,
                                               rec->call_id ? sdsdup(rec->call_id) : NULL, task->channel_type, task);
        tail = tail->next;
        count++;
    }

    struct edc_toolbox_actor_req *chain = head->next;
    edc_toolbox_actor_req_free(head);
    if (!chain)
        return 0;

    edc_toolbox_actor_send_chain(actor, sched, request_id, chain);
    return count;
}

static void edc_toolbox_cb_dispatch(struct edc_scheduler *sched, struct edc_task *task, void *llm_resp,
                                    void *request_id)
{
    edc_toolbox_actor_dispatch(g_toolbox_actor, sched, task, llm_resp, request_id);
}

static int edc_toolbox_cb_redispatch(struct edc_scheduler *sched, struct edc_task *task, void *request_id)
{
    return edc_toolbox_actor_redispatch(g_toolbox_actor, sched, task, request_id);
}

static void edc_toolbox_actor_abort_request(edc_actor_t *actor, void *request_id)
{
    if (!actor || !actor->state || !request_id)
        return;
    edc_toolbox_actor_state_t *state = (edc_toolbox_actor_state_t *)actor->state;

    for (size_t i = state->inflight_count; i > 0; i--)
    {
        struct edc_toolbox_call_ctx *ctx = state->inflight[i - 1];
        if (!ctx || ctx->request_id != request_id)
            continue;
        if (ctx->tool && ctx->tool->abort)
            ctx->tool->abort(ctx);
    }
}

static void edc_toolbox_cb_abort_tools(struct edc_scheduler *sched, void *request_id)
{
    (void)sched;
    edc_toolbox_actor_abort_request(g_toolbox_actor, request_id);
}

void edc_toolbox_actor_bind_scheduler(edc_actor_t *actor, struct edc_scheduler *sched)
{
    if (!actor || !sched)
        return;

    g_toolbox_actor = actor;
    sched->dispatch_tools = edc_toolbox_cb_dispatch;
    sched->redispatch_tools = edc_toolbox_cb_redispatch;
    sched->abort_tools = edc_toolbox_cb_abort_tools;
}
