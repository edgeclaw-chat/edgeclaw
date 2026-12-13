#include "edc_llm_request.h"
#include "edc_actor.h"
#include "edc_context.h"
#include "edc_group_fold.h"
#include "edc_group_title.h"
#include "edc_llm_actor.h"
#include "edc_scheduler.h"
#include "edc_session.h"
#include "edc_session_memory.h"
#include <stdbool.h>
#include "edc_session_manager.h"
#include "edc_session_store.h"
#include "edc_state_store.h"
#include "edc_token_estimate.h"
#include "edc_task.h"
#include "edc_task_group.h"
#include "edc_turn.h"
#include <edc_shell_vars.h>
#include "log.h"
#include "sds.h"
#include "utlist_fix.h"
#include <cJSON.h>
#include <inttypes.h>
#include <string.h>

/* Installed by the assembly root, which owns the registry this package must not depend on.
 * NULL = fall back to the process-wide schema array. */
static EdcGroupToolsFn g_group_tools = NULL;
static void *g_group_tools_ctx = NULL;

static bool prepend_to_task_input(struct edc_task *task, const char *block)
{
    if (!task || !task->active_turn || !block || !*block)
        return false;
    struct edc_turn *turn = task->active_turn;
    for (int i = 0; i < turn->msg_count; i++)
    {
        cJSON *msg = edc_turn_msg_at(turn, i);
        if (!msg)
            continue;
        const char *role = cJSON_GetStringValue(cJSON_GetObjectItem(msg, "role"));
        if (!role || strcmp(role, "user") != 0)
        {
            cJSON_Delete(msg);
            continue;
        }
        const char *old = cJSON_GetStringValue(cJSON_GetObjectItem(msg, "content"));
        sds joined = sdscatprintf(sdsempty(), "%s%s%s", block, (old && *old) ? "\n\n" : "", old ? old : "");
        cJSON_ReplaceItemInObject(msg, "content", cJSON_CreateString(joined));
        sdsfree(joined);
        edc_msg_append(turn->task_id, turn->turn_ord, i, msg, edc_token_estimate_msg(msg));
        cJSON_Delete(msg);
        return true;
    }
    return false;
}

static sds edc_llm_var_resolver(const char *name, void *user_data)
{
    struct edc_scheduler *sched = user_data;
    if (!sched)
        return NULL;

    struct edc_task *t = edc_session_store_resolve_task(sched->sessions, sched,
                                                        (int64_t)strtoll(name, NULL, 10), NULL);
    return (t && t->output) ? sdsdup(t->output) : NULL;
}

/* The slice must never start on a role=tool message: OpenAI requires every one of them to be
 * preceded by its assistant(tool_calls), and an orphan is a 400. Move the start back to the
 * assistant that opened the sequence. */
static size_t edc_llm_history_safe_start(struct edc_task_group *group, size_t start,
                                         size_t lower_bound)
{
    while (start > lower_bound)
    {
        const char *role = edc_task_group_history_role(group, (int)start);
        if (role && strcmp(role, "tool") == 0)
            start--;
        else
            break;
    }
    return start;
}

void edc_llm_request_send(struct edc_scheduler *sched, struct edc_task *task, cJSON *tool_schemas,
                          cJSON *memory_schemas, edc_actor_t *llm_actor, void *request_id)
{
    if (!sched || !task || !llm_actor)
        return;

    cJSON *msgs = cJSON_CreateArray();

    /* A fold / curation call is ONE self-contained summary: the instruction plus its own
     * turn. It deliberately skips group context -- history[0] is not persisted and would be
     * refilled with the main prompt at load, giving the summarizer tools it does not have. */
    const bool is_memory_sink = edc_task_is_memory_sink(task);

    sds pristine = NULL;
    struct edc_session *own = (task->group && task->group->session) ? task->group->session : NULL;
    const char *workdir = own ? edc_session_get_workdir(own) : NULL;
    if (is_memory_sink)
    {
        cJSON *sys = cJSON_CreateObject();
        cJSON_AddStringToObject(sys, "role", "system");
        const char *memo_prompt = edc_session_memory_system_prompt();
        if (task->memo_kind == EDC_MEMO_KIND_COMPACT)
            memo_prompt = edc_session_memory_compact_prompt();
        else if (task->memo_kind == EDC_MEMO_KIND_EXTRACT)
            memo_prompt = edc_session_memory_extract_prompt();
        else if (task->memo_kind == EDC_MEMO_KIND_EXTRACT_SUMMARY)
            memo_prompt = edc_session_memory_extract_summary_prompt();
        const char *sys_prompt = edc_group_fold_system_prompt();
        if (task->sink == EDC_SINK_SESSION_MEMORY)
            sys_prompt = memo_prompt;
        else if (task->sink == EDC_SINK_GROUP_TITLE)
            sys_prompt = edc_group_title_system_prompt();
        cJSON_AddStringToObject(sys, "content", sys_prompt);
        cJSON_AddItemToArray(msgs, sys);
    }
    else
    {
        edc_context_append_system_part(msgs, sched->config, task->group, workdir, &pristine);
    }

    if (pristine)
    {
        if (task->group)
        {
            cJSON *sys_hist = cJSON_CreateObject();
            cJSON_AddStringToObject(sys_hist, "role", "system");
            cJSON_AddStringToObject(sys_hist, "content", pristine);
            edc_task_group_history_add_owned(task->group, sys_hist);
        }
        sdsfree(pristine);
    }

    if (!is_memory_sink && task->group && edc_task_group_history_count(task->group) > 0)
    {
        const int total = edc_task_group_history_count(task->group);
        const int end = total;

        size_t hist_begin = 1;
        if (hist_begin > (size_t)end)
            hist_begin = (size_t)end;
        hist_begin = edc_llm_history_safe_start(task->group, hist_begin, 1);

        /* Unfolded history, injected whole: folded messages are pruned rather than kept
         * behind a watermark, so what remains is exactly the recent detail. This array is the
         * only materialization of the history and lives as long as the request. */
        cJSON *hist = edc_task_group_history_msgs(task->group, (int)hist_begin, end);
        if (hist)
        {
            while (cJSON_GetArraySize(hist) > 0)
                cJSON_AddItemToArray(msgs, cJSON_DetachItemFromArray(hist, 0));
            cJSON_Delete(hist);
        }
    }

    if (task->has_deferred_vars && task->active_turn)
    {
        for (int mj = 0; mj < task->active_turn->msg_count; mj++)
        {
            cJSON *msg = edc_turn_msg_at(task->active_turn, mj);
            if (!msg)
                continue;
            cJSON *role = cJSON_GetObjectItem(msg, "role");
            if (!(role && cJSON_IsString(role) && strcmp(role->valuestring, "user") == 0))
            {
                cJSON_Delete(msg);
                continue;
            }
            cJSON *synthetic = cJSON_GetObjectItem(msg, "synthetic");
            if (synthetic && cJSON_IsTrue(synthetic))
            {
                cJSON_Delete(msg);
                continue;
            }
            cJSON *content = cJSON_GetObjectItem(msg, "content");
            if (content && cJSON_IsString(content))
            {
                sds var_err = NULL;
                sds expanded =
                    edc_shell_expand_vars(content->valuestring, edc_llm_var_resolver, sched, &var_err);
                if (expanded)
                {
                    cJSON_ReplaceItemInObject(msg, "content", cJSON_CreateString(expanded));
                    sdsfree(expanded);
                    edc_msg_append(task->active_turn->task_id, task->active_turn->turn_ord, mj, msg,
                                   edc_token_estimate_msg(msg));
                }
                else
                {
                    log_warn("task %s: task reference %s left as typed (the message is unchanged)",
                             edc_id_str(task->task_id), var_err ? var_err : "(unresolvable)");
                }
                if (var_err)
                    sdsfree(var_err);
            }
            cJSON_Delete(msg);
        }
        task->has_deferred_vars = 0;
    }

    sds material = NULL;
    struct edc_task_dep *dep;
    /* Spliced ONCE, in dependency order (prepending per edge would reverse it), and AFTER
     * the {{…}} expansion: a dependency's output is data and must not be substituted into. */
    LL_FOREACH(task->deps, dep)
    {
        log_info("send_llm task=%s dep src=%s completed=%d cancelled=%d output=%s", edc_id_str(task->task_id),
                 edc_id_str(dep->source ? dep->source->task_id : 0), dep->completed, dep->cancelled,
                 (dep->source && dep->source->output) ? "yes" : "none");
        if (dep->completed && dep->source && !dep->injected && dep->type == TASK_DEP_JOIN)
        {
            dep->injected = true;

            if (dep->source->output && *dep->source->output)
            {
                const bool source_is_memory = edc_task_is_memory_sink(dep->source);
                sds block = source_is_memory
                                ? sdsnew(dep->source->output)
                                : sdscatprintf(sdsempty(), "[subtask %s result]:\n%s",
                                               dep->source->description ? dep->source->description : "(task)",
                                               dep->source->output);
                if (!material)
                    material = sdsempty();
                else
                    material = sdscat(material, "\n\n");
                material = sdscatsds(material, block);
                sdsfree(block);
            }
            log_info("  -> queued the output of task %s for the splice", edc_id_str(dep->source->task_id));
        }
    }
    if (material)
    {
        if (prepend_to_task_input(task, material))
        {
            log_info("  -> spliced the JOIN material in front of task %s's input", edc_id_str(task->task_id));
        }
        else
        {
            log_warn("  -> task %s has no input message to splice into; appending a system message instead",
                     edc_id_str(task->task_id));
            cJSON *sys = cJSON_CreateObject();
            cJSON_AddStringToObject(sys, "role", "system");
            cJSON_AddStringToObject(sys, "content", material);
            cJSON_AddItemToArray(msgs, sys);
        }
        sdsfree(material);
    }

    cJSON *tools = NULL;
    /* The new extract's L1 and a group title are one-shot answers, not tool loops: no tools. */
    if (task->memo_kind == EDC_MEMO_KIND_EXTRACT_SUMMARY || task->sink == EDC_SINK_GROUP_TITLE)
        tools = NULL;
    else if (task->sink == EDC_SINK_SESSION_MEMORY)
        tools = memory_schemas;
    else if (!is_memory_sink)
        /* The group's set, not the process's: identical `tools` bytes every turn keep the
         * provider's cached prefix alive. */
        tools = g_group_tools ? g_group_tools(g_group_tools_ctx, task) : tool_schemas;
    struct edc_llm_actor_req *req = edc_llm_actor_req_new(msgs, tools);
    if (task->active_turn)
    {
        const int from = task->active_turn->folded_prefix > 0 ? task->active_turn->folded_prefix : 0;
        /* After the folded prefix; the request owns the array. */
        req->turn_tail = edc_turn_msgs(task->active_turn, from, task->active_turn->msg_count);
    }
    if (!is_memory_sink && task->group && task->group->group_id)
        /* One conversation, one cache shard. Normal replies only: a one-shot fold would just
         * take space in someone else's. */
        req->cache_key = sdscatprintf(sdsempty(), "%" PRId64, task->group->group_id);
    if (is_memory_sink)
        /* Paired with EDC_FOLD_MAX_CORPUS_TOKENS to keep a fold's ratio achievable. The only
         * reason a request ever sends max_tokens. A title needs room for a reasoning model's
         * hidden thinking before its one-line answer (EDC_GROUP_TITLE_MAX_TOKENS) -- 64 was
         * swallowed by the thinking trace and every title came back finish_reason=length. */
        req->max_tokens = (task->sink == EDC_SINK_GROUP_TITLE)
                              ? EDC_GROUP_TITLE_MAX_TOKENS
                              : ((task->sink == EDC_SINK_SESSION_MEMORY) ? EDC_SESSION_MEMORY_MAX_TOKENS
                                                                         : EDC_FOLD_SUMMARY_MAX_TOKENS);
    req->history_owned = true;
    req->tail_parts = NULL;
    /* Session-memory notice is for normal replies (so a running conversation learns that the
     * shared memory changed) and, uniquely among the maintenance tasks, for COMPACTION: it must
     * see entries written while it runs or its whole-table dedup decisions go stale. Other
     * memory sinks (group fold, curation, extract) do NOT get it — injecting a change feed into a
     * one-shot summarizer is noise and would break its cached-prefix assumption. start_compact()
     * seeds the compact task's baseline/watermark so it only receives post-start changes. */
    const bool is_compact = (task->memo_kind == EDC_MEMO_KIND_COMPACT);
    const bool wants_notice = !is_memory_sink || (is_compact && task->sink == EDC_SINK_SESSION_MEMORY);
    if (wants_notice)
    {
        struct edc_session *own = (task->group && task->group->session) ? task->group->session : NULL;
        if (own && own->memo)
        {
            uint64_t max_injected = 0;
            sds card = NULL;
            if (!task->memo_baseline_done)
            {
                card = edc_session_memory_catalogue(own->memo, EDC_SESSION_MEMORY_CATALOGUE_TOKENS);
                if (card)
                {
                    max_injected = own->memo->next_seq;
                    task->memo_notice_catalogue = true;
                }
            }
            else
            {
                card = edc_session_memory_notice(own->memo, task->memo_seen_seq, 20, &max_injected);
            }
            if (card)
            {
                cJSON *sys = cJSON_CreateObject();
                cJSON_AddStringToObject(sys, "role", "system");
                cJSON_AddStringToObject(sys, "content", card);
                if (!req->tail_parts)
                    req->tail_parts = cJSON_CreateArray();
                cJSON_AddItemToArray(req->tail_parts, sys);
                task->memo_notice_seq = max_injected;
                sdsfree(card);
            }
        }
        if (!is_memory_sink && edc_task_llm_request_poke(task))
        {
            cJSON *todo = edc_context_make_todo_reminder(task);
            if (todo)
            {
                if (!req->tail_parts)
                    req->tail_parts = cJSON_CreateArray();
                cJSON_AddItemToArray(req->tail_parts, todo);
            }
        }
    }

    edc_actor_send(llm_actor,
                   edc_actor_msg_new(BC_ACTOR_MSG_LLM_REQUEST, edc_scheduler_get_actor(sched), request_id, req,
                                     (edc_actor_data_free_fn)edc_llm_actor_req_free));
}

static edc_actor_t *g_llm_actor = NULL;
static cJSON *g_tool_schemas = NULL;
static cJSON *g_memory_schemas = NULL;

static void edc_llm_request_cb_send_llm(struct edc_scheduler *sched, struct edc_task *task, void *request_id)
{
    edc_llm_request_send(sched, task, g_tool_schemas, g_memory_schemas, g_llm_actor, request_id);
}

void edc_llm_request_bind_scheduler(struct edc_scheduler *sched, edc_actor_t *llm_actor, cJSON *tool_schemas,
                                    cJSON *memory_schemas)
{
    if (!sched)
        return;
    g_llm_actor = llm_actor;
    g_tool_schemas = tool_schemas;
    g_memory_schemas = memory_schemas;
    sched->send_llm = edc_llm_request_cb_send_llm;
}

void edc_llm_request_bind_group_tools(EdcGroupToolsFn fn, void *ctx)
{
    g_group_tools = fn;
    g_group_tools_ctx = ctx;
}

void edc_llm_request_unbind(void)
{
    g_llm_actor = NULL;
    g_tool_schemas = NULL;
    g_memory_schemas = NULL;
    g_group_tools = NULL;
    g_group_tools_ctx = NULL;
}
