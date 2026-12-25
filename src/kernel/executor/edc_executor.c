#include "edc_executor.h"
#include "edc_config.h"
#include "edc_exec_io.h"
#include "edc_llm_error_kind.h"
#include "edc_session_memory.h"
#include "edc_task_group.h"
#include "edc_turn.h"
#include "log.h"
#include "sds.h"
#include "utlist_fix.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void edc_executor_init(struct edc_executor *ex, const struct edc_executor_ops *ops, void *ctx,
                       const struct edc_config *config)
{
    ex->ops = ops;
    ex->ctx = ctx;
    ex->config = config;
}

static int exec_max_iter(const struct edc_executor *ex)
{
    return (ex->config && ex->config->max_iter > 0) ? ex->config->max_iter : 0;
}

static void fmt_tokens(int64_t n, char *buf, size_t cap)
{
    if (n >= 1000000)
        snprintf(buf, cap, "%.1fM", (double)n / 1000000.0);
    else if (n >= 1000)
        snprintf(buf, cap, "%.1fk", (double)n / 1000.0);
    else
        snprintf(buf, cap, "%" PRId64 "", n);
}

static sds exec_overflow_notice(const struct edc_executor *ex, int64_t prompt_tokens, const char *what)
{
    char num[32];
    char win[32];
    int window = (ex->config) ? ex->config->context_window : 0;
    if (prompt_tokens > 0)
        fmt_tokens(prompt_tokens, num, sizeof(num));
    else
        snprintf(num, sizeof(num), "unknown");
    if (window > 0)
        fmt_tokens(window, win, sizeof(win));
    else
        snprintf(win, sizeof(win), "unknown");
    return sdscatprintf(sdsempty(),
                        "context overflow (%s): this request held about %s tokens and the model window is %s — "
                        "run /group fold to tighten the context, then retry (or switch to a model with a larger "
                        "window)",
                        what, num, win);
}

static struct edc_advance_result exec_io_failed(struct edc_task *task, const char *reason)
{
    edc_task_set_output(task, sdsnew(reason));
    edc_task_mark_failed(task);
    task->current_request_id = NULL;
    return (struct edc_advance_result){.outcome = EDC_STEP_ERROR, .settled = true, .notice = task->output};
}

static struct edc_advance_result exec_tool_only_finish(struct edc_task *task, const char *output)
{
    bool running = task->life == EDC_LIFE_ALIVE &&
                   (task->step == EDC_TASKSTEP_AWAIT_EXEC || task->step == EDC_TASKSTEP_AWAIT_TOOLS);
    if (!running && !edc_task_move(task, EDC_TASKSTEP_AWAIT_EXEC, EDC_LIFE_ALIVE))
        return exec_io_failed(task, "[failed: this task cannot be settled (state machine)]");

    edc_task_set_output(task, sdsnew(output ? output : ""));
    edc_task_flush_redirects(task);
    if (task->active_turn)
        edc_task_group_history_add_turn(task->group, task->active_turn);
    edc_task_commit_active_turn(task);
    edc_task_move(task, EDC_TASKSTEP_DONE, EDC_LIFE_COMPLETED);
    return (struct edc_advance_result){.outcome = EDC_STEP_DONE, .settled = true, .notice = NULL};
}

static struct edc_advance_result exec_start(struct edc_executor *ex, struct edc_task *task, struct edc_event *ev)
{
    const struct edc_executor_ops *ops = ex->ops;
    void *req_id = (void *)ev->request_id;

    edc_task_repair_dangling_tool_calls(task);

    if (task->tool_only)
    {
        if (!edc_task_has_pending_tool_calls(task))
            return exec_tool_only_finish(task, edc_task_interrupted_tool_note());

        if (!edc_task_move(task, EDC_TASKSTEP_AWAIT_EXEC, EDC_LIFE_ALIVE) ||
            !edc_task_move(task, EDC_TASKSTEP_AWAIT_TOOLS, EDC_LIFE_ALIVE))
            return exec_io_failed(task, "[failed: this task cannot start its tool call (state machine)]");
        if (!ops->redispatch_tools || ops->redispatch_tools(ex->ctx, task, req_id) <= 0)
            return exec_io_failed(task, "[failed: the tool call could not be dispatched (no toolbox port)]");
        return (struct edc_advance_result){.outcome = EDC_STEP_BLOCKED};
    }

    if (edc_task_has_pending_tool_calls(task))
    {
        if (!edc_task_move(task, EDC_TASKSTEP_AWAIT_TOOLS, EDC_LIFE_ALIVE))
            return exec_io_failed(task, "[failed: this task cannot be moved to AWAIT_TOOLS (state machine)]");
        if (!ops->redispatch_tools)
            return exec_io_failed(task, "[failed: no toolbox port is installed, so the tool chain cannot be resumed]");

        const int posted = ops->redispatch_tools(ex->ctx, task, req_id);
        if (posted > 0)
            return (struct edc_advance_result){.outcome = EDC_STEP_BLOCKED};

        bool pending_left = false;
        for (const struct edc_tool_call_record *r = task->tool_calls; r; r = r->next)
            if (r->status == TOOL_CALL_PENDING)
                pending_left = true;
        if (pending_left)
            return exec_io_failed(task, "[failed: the toolbox posted no requests for the task's pending tool calls]");
    }

    if (task->active_turn)
    {
        if (!edc_task_move(task, EDC_TASKSTEP_AWAIT_EXEC, EDC_LIFE_ALIVE))
            return exec_io_failed(task, "[failed: this task cannot be moved to AWAIT_EXEC (state machine)]");
        if (!ops->send_llm(ex->ctx, task, req_id))
            return exec_io_failed(task, "[failed: no LLM port is installed, so this task cannot be started]");
        task->llm_rounds++;
        return (struct edc_advance_result){.outcome = EDC_STEP_BLOCKED};
    }

    edc_task_move(task, EDC_TASKSTEP_READY, EDC_LIFE_ALIVE);
    return (struct edc_advance_result){.outcome = EDC_STEP_BLOCKED};
}

static edc_task_fail exec_llm_fail_class(edc_llm_error_kind kind)
{
    switch (kind)
    {
    case EDC_LLM_ERR_AUTH:
        return EDC_FAIL_AUTH;
    case EDC_LLM_ERR_CONTEXT_OVERFLOW:
        return EDC_FAIL_CONTEXT_OVERFLOW;
    case EDC_LLM_ERR_RATE_LIMIT:
        return EDC_FAIL_RATE_LIMIT;
    case EDC_LLM_ERR_TRANSPORT:
        return EDC_FAIL_TRANSPORT;
    case EDC_LLM_ERR_OTHER:
        break;
    }
    return EDC_FAIL_OTHER;
}

static struct edc_advance_result exec_done(struct edc_executor *ex, struct edc_task *task, struct edc_event *ev)
{
    const struct edc_executor_ops *ops = ex->ops;
    struct edc_event_exec *e = &ev->as.exec;
    void *req_id = (void *)ev->request_id;

    edc_task_add_usage(task, e->prompt_tokens, e->completion_tokens, e->total_tokens, e->cached_tokens);
    edc_task_memo_commit(task);

    if (e->failed)
    {
        const char *notice = e->error_message ? e->error_message : "LLM request failed";

        if (!task->net_retried && edc_task_is_running(task) &&
            edc_llm_error_classify(e->http_status, notice) == EDC_LLM_ERR_TRANSPORT &&
            ops->send_llm(ex->ctx, task, req_id))
        {
            task->net_retried = true;
            task->llm_rounds++;
            log_warn("task %s: LLM transport failure (%s) — re-sending once", edc_id_str(task->task_id), notice);
            return (struct edc_advance_result){.outcome = EDC_STEP_BLOCKED};
        }

        task->current_request_id = NULL;
        const edc_task_fail fail = exec_llm_fail_class(edc_llm_error_classify(e->http_status, notice));
        if (edc_task_mark_failed(task))
            edc_task_set_fail(task, fail);
        if (e->content)
            edc_task_set_output(task, sdsnew(e->content));
        edc_task_flush_redirects(task);
        if (!edc_task_is_memory_sink(task) &&
            edc_llm_error_classify(e->http_status, notice) == EDC_LLM_ERR_CONTEXT_OVERFLOW)
        {
            sds advice = exec_overflow_notice(ex, e->prompt_tokens, "the provider refused the request");
            edc_task_set_output(task, sdscatprintf(sdsempty(), "%s\n\n%s", notice, advice));
            sdsfree(advice);
            return (struct edc_advance_result){.outcome = EDC_STEP_ERROR, .settled = true, .notice = task->output};
        }
        return (struct edc_advance_result){.outcome = EDC_STEP_ERROR, .settled = true, .notice = notice};
    }

    if (e->reason == EDC_REASON_TOOL_CALL)
    {
        if (task->sink == EDC_SINK_GROUP_MEMORY || task->sink == EDC_SINK_GROUP_TITLE ||
            task->memo_kind == EDC_MEMO_KIND_EXTRACT_SUMMARY)
        {
            task->current_request_id = NULL;
            edc_task_mark_failed(task);
            const bool curate = (task->sink == EDC_SINK_SESSION_MEMORY);
            /* Sinks are mutually exclusive: 0=fold, 1=title, 2=L2 memo. */
            static const char *const kSinkLogLabels[] = {"L1 fold", "GROUP_TITLE", "L2 memo"};
            static const char *const kSinkToolNotices[] = {
                "Summarization attempted to call a tool — discarded, the group memory is unchanged",
                "Title task attempted to call a tool — discarded, the group title is unchanged",
                "Curation attempted to call a tool — discarded, the session memory is unchanged"};
            const int sink_idx = (task->sink == EDC_SINK_GROUP_TITLE) ? 1 : (curate ? 2 : 0);
            log_error("%s: task %s asked for a tool call — discarded, nothing landed", kSinkLogLabels[sink_idx],
                      edc_id_str(task->task_id));
            return (struct edc_advance_result){.outcome = EDC_STEP_ERROR, .settled = true,
                                              .notice = kSinkToolNotices[sink_idx]};
        }
        edc_task_move(task, EDC_TASKSTEP_AWAIT_TOOLS, EDC_LIFE_ALIVE);
        if (task->active_turn)
        {
            edc_turn_add_assistant_message(task->active_turn, e->msg);
            e->msg = NULL;
        }
        for (int i = 0; i < e->n_calls; i++)
        {
            const struct edc_tool_call *tc = &e->calls[i];
            edc_task_tool_call_add(task, tc->id, tc->name, tc->args);
        }
        if (ops->dispatch_tools)
            ops->dispatch_tools(ex->ctx, task, e->tool_calls_raw, req_id);
        return (struct edc_advance_result){.outcome = EDC_STEP_BLOCKED};
    }

    if (e->reason == EDC_REASON_STOP)
    {
        task->current_request_id = NULL;

        if (task->active_turn)
        {
            if (e->msg)
            {
                cJSON_DeleteItemFromObjectCaseSensitive(e->msg, "render");
                cJSON_AddStringToObject(e->msg, "render", "markdown");
            }
            edc_turn_add_assistant_message(task->active_turn, e->msg);
            e->msg = NULL;

            if (!edc_task_is_memory_sink(task))
                edc_task_group_history_add_turn(task->group, task->active_turn);
        }
        edc_task_commit_active_turn(task);
        if (e->content)
            edc_task_set_output(task, sdsnew(e->content));
        edc_task_flush_redirects(task);
        edc_task_move(task, EDC_TASKSTEP_DONE, EDC_LIFE_COMPLETED);

        struct edc_advance_result r = {.outcome = EDC_STEP_DONE, .settled = true, .notice = e->content};

        int window = (ex->config) ? ex->config->context_window : 0;
        if (window > 0 && e->prompt_tokens > window)
        {
            sds advice = exec_overflow_notice(ex, e->prompt_tokens, "the provider accepted it anyway");
            snprintf(r.warning, sizeof(r.warning), "%s", advice);
            sdsfree(advice);
        }
        return r;
    }

    task->current_request_id = NULL;
    edc_task_mark_failed(task);
    const char *notice = "Internal error: unknown finish reason";
    int window = (ex->config) ? ex->config->context_window : 0;

    if (edc_task_is_memory_sink(task))
    {
        const bool compact = (task->memo_kind == EDC_MEMO_KIND_COMPACT);
        const bool curate = (task->sink == EDC_SINK_SESSION_MEMORY);
        static const char *const kSinkLogLabels[] = {"L1 fold", "GROUP_TITLE", "L2 memo"};
        const int sink_idx = (task->sink == EDC_SINK_GROUP_TITLE) ? 1 : (curate ? 2 : 0);
        log_error("%s: task %s did not finish cleanly (reason=%d) — stopped early", kSinkLogLabels[sink_idx],
                  edc_id_str(task->task_id), (int)e->reason);
        if (sink_idx == 1)
            notice = "Title task did not finish cleanly — the group title is unchanged";
        else if (e->reason == EDC_REASON_LENGTH && compact)
            notice = "Compaction was truncated (max_tokens) — it stopped early; the entries it already rewrote "
                     "or deleted remain. Run it again to continue.";
        else if (e->reason == EDC_REASON_LENGTH)
            notice = curate ? "Curation was truncated (max_tokens) — it stopped early; entries it already wrote remain"
                            : "Summary was truncated (max_tokens) — discarded, the group memory is unchanged";
        else if (e->reason == EDC_REASON_CONTEXT_EXCEEDED && compact)
            notice = "Compaction overflowed the model window — it stopped early; entries it already wrote remain.";
        else if (e->reason == EDC_REASON_CONTEXT_EXCEEDED)
            notice = curate
                         ? "Curation overflowed the model window — it stopped early; entries it already wrote remain"
                         : "Summarization overflowed the model window — discarded, the group memory is unchanged";
    }
    else if (e->reason == EDC_REASON_LENGTH && e->completion_tokens == 0 && window > 0 &&
             (int64_t)e->prompt_tokens * 100 >= (int64_t)window * 99)
    {
        sds advice = exec_overflow_notice(ex, e->prompt_tokens, "the answer was cut at max_tokens");
        edc_task_set_output(task, advice);
        notice = task->output;
    }
    else if (e->reason == EDC_REASON_CONTEXT_EXCEEDED)
    {
        edc_task_set_output(task, exec_overflow_notice(ex, e->prompt_tokens, "the provider named the window"));
        notice = task->output;
    }
    return (struct edc_advance_result){.outcome = EDC_STEP_ERROR, .settled = true, .notice = notice};
}

static struct edc_advance_result stop_at_iteration_cap(struct edc_executor *ex, struct edc_task *task,
                                                       const char *request_id)
{
    int max_iter = exec_max_iter(ex);

    sds notice = sdscatprintf(
        sdsempty(),
        "[stopped: reached max_iter=%d LLM/tool rounds without a final answer — iteration budget exhausted. "
        "Send a follow-up message to continue.]",
        max_iter);

    cJSON *assistant = cJSON_CreateObject();
    cJSON_AddStringToObject(assistant, "role", "assistant");
    cJSON_AddStringToObject(assistant, "content", notice);

    struct edc_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = EDC_EVENT_EXEC_DONE;
    ev.request_id = request_id;
    ev.as.exec.reason = EDC_REASON_STOP;
    ev.as.exec.content = notice;
    ev.as.exec.msg = assistant;

    struct edc_advance_result r = edc_executor_advance(ex, task, &ev);

    r.outcome = EDC_STEP_ERROR;
    r.notice = task->output;
    sdsfree(notice);
    return r;
}

static struct edc_advance_result tool_done(struct edc_executor *ex, struct edc_task *task, struct edc_event *ev)
{
    const struct edc_executor_ops *ops = ex->ops;
    const struct edc_event_tool_done *t = &ev->as.tool_done;

    if (task->active_turn && t->result)
        edc_turn_add_tool_message(task->active_turn, t->call_id, t->name, t->result);

    edc_task_tool_call_remove(task, t->call_id);

    if (!t->has_next)
    {
        if (task->tool_only)
            return exec_tool_only_finish(task, t->result);

        int max_iter = exec_max_iter(ex);
        if (max_iter > 0 && task->llm_rounds >= max_iter)
        {
            return stop_at_iteration_cap(ex, task, ev->request_id);
        }

        if (edc_task_has_unresolved_deps(task))
        {
            edc_task_move(task, EDC_TASKSTEP_AWAIT_DEPS, EDC_LIFE_ALIVE);
            return (struct edc_advance_result){.outcome = EDC_STEP_BLOCKED, .changed = true};
        }

        edc_task_move(task, EDC_TASKSTEP_AWAIT_EXEC, EDC_LIFE_ALIVE);
        if (!ops->send_llm(ex->ctx, task, (void *)ev->request_id))
            return exec_io_failed(task, "[failed: no LLM port is installed, so the tool chain cannot continue]");
        task->llm_rounds++;
        return (struct edc_advance_result){.outcome = EDC_STEP_BLOCKED};
    }
    return (struct edc_advance_result){.outcome = EDC_STEP_BLOCKED};
}

static struct edc_advance_result tool_started(struct edc_executor *ex, struct edc_task *task, struct edc_event *ev)
{
    const char *call_id = ev->as.call_id;
    if (call_id)
        edc_task_tool_call_mark_executing(task, call_id);
    return (struct edc_advance_result){.outcome = EDC_STEP_BLOCKED};
}

static struct edc_advance_result exec_signal(struct edc_executor *ex, struct edc_task *task, struct edc_event *ev)
{
    (void)ex;
    edc_task_send_signal(task, ev->as.signal.sig);

    bool cancelled = edc_task_is_cancelled(task);
    return (struct edc_advance_result){.outcome = cancelled ? EDC_STEP_DONE : EDC_STEP_BLOCKED,
                                       .settled = cancelled};
}

struct edc_advance_result edc_executor_advance(struct edc_executor *ex, struct edc_task *task, struct edc_event *ev)
{
    if (!ex || !task || !ev)
        return (struct edc_advance_result){.outcome = EDC_STEP_BLOCKED};

    edc_task_step step_before = task->step;
    edc_task_life life_before = task->life;

    struct edc_advance_result r;
    switch (ev->kind)
    {
    case EDC_EVENT_START:
        r = exec_start(ex, task, ev);
        break;
    case EDC_EVENT_EXEC_DONE:
        r = exec_done(ex, task, ev);
        break;
    case EDC_EVENT_TOOL_DONE:
        r = tool_done(ex, task, ev);
        break;
    case EDC_EVENT_TOOL_STARTED:
        r = tool_started(ex, task, ev);
        break;
    case EDC_EVENT_SIGNAL:
        r = exec_signal(ex, task, ev);
        break;
    default:
        r = (struct edc_advance_result){.outcome = EDC_STEP_BLOCKED};
        break;
    }

    r.changed = (task->step != step_before) || (task->life != life_before);
    return r;
}

struct edc_advance_result edc_executor_advance_llm_resp(struct edc_executor *ex, struct edc_task *task, void *request_id,
                                                        void *resp)
{
    struct edc_llm_actor_resp *r = resp;
    if (!r)
        return (struct edc_advance_result){.outcome = EDC_STEP_BLOCKED};

    struct edc_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = EDC_EVENT_EXEC_DONE;
    ev.request_id = request_id;
    ev.as.exec.failed = (r->error != NULL);
    ev.as.exec.error_message = r->error ? r->error->message : NULL;
    ev.as.exec.http_status = r->http_status;
    ev.as.exec.reason = (r->reason == BC_LLM_FINISH_REASON_STOP)                ? EDC_REASON_STOP
                        : (r->reason == BC_LLM_FINISH_REASON_TOOL_CALL)         ? EDC_REASON_TOOL_CALL
                        : (r->reason == BC_LLM_FINISH_REASON_LENGTH)            ? EDC_REASON_LENGTH
                        : (r->reason == BC_LLM_FINISH_REASON_CONTEXT_EXCEEDED)  ? EDC_REASON_CONTEXT_EXCEEDED
                                                                               : EDC_REASON_OTHER;
    ev.as.exec.content = r->content;
    ev.as.exec.msg = r->msg;
    ev.as.exec.tool_calls_raw = r;
    ev.as.exec.prompt_tokens = (int)r->usage.prompt_tokens;
    ev.as.exec.completion_tokens = (int)r->usage.completion_tokens;
    ev.as.exec.total_tokens = (int)r->usage.total_tokens;
    ev.as.exec.cached_tokens = (int)r->usage.cached_tokens;

    struct edc_tool_call *calls = NULL;
    if (r->tool_calls)
    {
        unsigned n = utarray_len(r->tool_calls);
        calls = n ? calloc(n, sizeof(*calls)) : NULL;
        int m = 0;
        for (unsigned i = 0; calls && i < n; i++)
        {
            struct edc_llm_chat_tool_call *tc = utarray_eltptr(r->tool_calls, i);
            if (tc && tc->type == BC_LLM_TOOL_CALL_TYPE_FUNCTION)
            {
                calls[m].id = tc->id;
                calls[m].name = tc->function.name;
                calls[m].args = tc->function.arguments;
                m++;
            }
        }
        ev.as.exec.calls = calls;
        ev.as.exec.n_calls = m;
    }

    struct edc_advance_result out = edc_executor_advance(ex, task, &ev);

    r->msg = ev.as.exec.msg;
    free(calls);
    return out;
}

struct edc_advance_result edc_executor_advance_tool_resp(struct edc_executor *ex, struct edc_task *task, void *request_id,
                                                void *req)
{
    struct edc_toolbox_actor_req *tr = req;
    if (!tr)
        return (struct edc_advance_result){.outcome = EDC_STEP_BLOCKED};

    struct edc_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = EDC_EVENT_TOOL_DONE;
    ev.request_id = request_id;
    ev.as.tool_done.call_id = tr->call_id;
    ev.as.tool_done.name = tr->name;
    ev.as.tool_done.result = tr->result;
    ev.as.tool_done.has_next = (tr->next != NULL);

    return edc_executor_advance(ex, task, &ev);
}

bool edc_executor_view_tool_emit(void *emit_msg, struct edc_tool_emit_view *out)
{
    struct edc_toolbox_emit_msg *emit = emit_msg;
    if (!emit || !out)
        return false;
    out->header = emit->header;
    out->content = emit->content;
    out->render_pref = emit->render_pref;
    out->highlight_lang = emit->highlight_lang;
    return true;
}
