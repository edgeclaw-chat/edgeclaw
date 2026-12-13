#include "edc_task.h"

#include "edc_payload.h"
#include "edc_compat.h"
#include "edc_context.h"
#include "edc_session.h"
#include "edc_task_group.h"
#include "edc_state_store.h"
#include "edc_token_estimate.h"
#include "edc_turn.h"
#include "utlist_fix.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include "edc_list.h"

const char *edc_task_step_name(edc_task_step step)
{
    switch (step)
    {
    case EDC_TASKSTEP_READY:
        return "READY";
    case EDC_TASKSTEP_AWAIT_DEPS:
        return "AWAIT_DEPS";
    case EDC_TASKSTEP_AWAIT_EXEC:
        return "AWAIT_EXEC";
    case EDC_TASKSTEP_AWAIT_TOOLS:
        return "AWAIT_TOOLS";
    case EDC_TASKSTEP_AWAIT_RESOURCE:
        return "AWAIT_RESOURCE";
    case EDC_TASKSTEP_DONE:
        return "DONE";
    }
    return "READY";
}

const char *edc_task_life_name(edc_task_life life)
{
    switch (life)
    {
    case EDC_LIFE_ALIVE:
        return "ALIVE";
    case EDC_LIFE_INTERRUPTED:
        return "INTERRUPTED";
    case EDC_LIFE_COMPLETED:
        return "COMPLETED";
    case EDC_LIFE_CANCELLED:
        return "CANCELLED";
    case EDC_LIFE_ERROR:
        return "ERROR";
    }
    return "ALIVE";
}

edc_task_step edc_task_classify_step(const char *name)
{
    if (!name)
        return EDC_TASKSTEP_READY;
    if (strcmp(name, "AWAIT_DEPS") == 0)
        return EDC_TASKSTEP_AWAIT_DEPS;
    if (strcmp(name, "AWAIT_INPUT") == 0)
        return EDC_TASKSTEP_READY;
    if (strcmp(name, "AWAIT_EXEC") == 0)
        return EDC_TASKSTEP_AWAIT_EXEC;
    if (strcmp(name, "AWAIT_TOOLS") == 0)
        return EDC_TASKSTEP_AWAIT_TOOLS;
    if (strcmp(name, "AWAIT_RESOURCE") == 0)
        return EDC_TASKSTEP_AWAIT_RESOURCE;
    if (strcmp(name, "DONE") == 0)
        return EDC_TASKSTEP_DONE;
    return EDC_TASKSTEP_READY;
}

edc_task_life edc_task_classify_life(const char *name)
{
    if (!name)
        return EDC_LIFE_ALIVE;
    if (strcmp(name, "INTERRUPTED") == 0)
        return EDC_LIFE_INTERRUPTED;
    if (strcmp(name, "SUSPENDED") == 0)
        return EDC_LIFE_INTERRUPTED;
    if (strcmp(name, "COMPLETED") == 0)
        return EDC_LIFE_COMPLETED;
    if (strcmp(name, "CANCELLED") == 0)
        return EDC_LIFE_CANCELLED;
    if (strcmp(name, "ERROR") == 0)
        return EDC_LIFE_ERROR;
    return EDC_LIFE_ALIVE;
}

const char *edc_task_sink_name(edc_sink sink)
{
    switch (sink)
    {
    case EDC_SINK_CHANNEL:
        return "CHANNEL";
    case EDC_SINK_GROUP_MEMORY:
        return "GROUP_MEMORY";
    case EDC_SINK_SESSION_MEMORY:
        return "SESSION_MEMORY";
    case EDC_SINK_GROUP_TITLE:
        return "GROUP_TITLE";
    }
    return "CHANNEL";
}

edc_sink edc_task_classify_sink(const char *name)
{
    if (!name)
        return EDC_SINK_CHANNEL;
    if (strcmp(name, "GROUP_MEMORY") == 0)
        return EDC_SINK_GROUP_MEMORY;
    if (strcmp(name, "SESSION_MEMORY") == 0)
        return EDC_SINK_SESSION_MEMORY;
    if (strcmp(name, "GROUP_TITLE") == 0)
        return EDC_SINK_GROUP_TITLE;
    return EDC_SINK_CHANNEL;
}

const char *edc_task_memo_kind_name(edc_memo_kind kind)
{
    switch (kind)
    {
    case EDC_MEMO_KIND_COMPACT:
        return "COMPACT";
    case EDC_MEMO_KIND_EXTRACT:
        return "EXTRACT";
    case EDC_MEMO_KIND_EXTRACT_SUMMARY:
        return "EXTRACT_SUMMARY";
    case EDC_MEMO_KIND_CURATE:
    default:
        return "CURATE";
    }
}

edc_memo_kind edc_task_classify_memo_kind(const char *name)
{
    if (!name)
        return EDC_MEMO_KIND_CURATE;
    if (strcmp(name, "COMPACT") == 0)
        return EDC_MEMO_KIND_COMPACT;
    if (strcmp(name, "EXTRACT") == 0)
        return EDC_MEMO_KIND_EXTRACT;
    if (strcmp(name, "EXTRACT_SUMMARY") == 0)
        return EDC_MEMO_KIND_EXTRACT_SUMMARY;
    return EDC_MEMO_KIND_CURATE;
}

const char *edc_task_end_name(edc_task_end end)
{
    switch (end)
    {
    case EDC_END_INTERRUPTED:
        return "INTERRUPTED";
    case EDC_END_STOPPED:
        return "STOPPED";
    case EDC_END_FAILED:
        return "FAILED";
    case EDC_END_BLOCKED:
        return "BLOCKED";
    case EDC_END_SKIPPED:
        return "SKIPPED";
    case EDC_END_NONE:
        break;
    }
    return "NONE";
}

edc_task_end edc_task_classify_end(const char *name)
{
    if (!name)
        return EDC_END_NONE;
    if (strcmp(name, "INTERRUPTED") == 0)
        return EDC_END_INTERRUPTED;
    if (strcmp(name, "STOPPED") == 0)
        return EDC_END_STOPPED;
    if (strcmp(name, "FAILED") == 0)
        return EDC_END_FAILED;
    if (strcmp(name, "BLOCKED") == 0)
        return EDC_END_BLOCKED;
    if (strcmp(name, "SKIPPED") == 0)
        return EDC_END_SKIPPED;
    return EDC_END_NONE;
}

const char *edc_task_dep_type_name(edc_task_dep_type t)
{
    switch (t)
    {
    case TASK_DEP_JOIN:
        return "JOIN";
    case TASK_DEP_SEQUENCE:
        return "SEQUENCE";
    case TASK_DEP_BARRIER:
        return "BARRIER";
    case TASK_DEP_UNLESS:
        return "UNLESS";
    case TASK_DEP_FOLD_HOLD:
        return "FOLD_HOLD";
    default:
        return "UNKNOWN";
    }
}

edc_task_dep_type edc_task_classify_dep_type(const char *name)
{
    if (!name)
        return TASK_DEP_JOIN;
    if (strcmp(name, "JOIN") == 0)
        return TASK_DEP_JOIN;
    if (strcmp(name, "SEQUENCE") == 0)
        return TASK_DEP_SEQUENCE;
    if (strcmp(name, "BARRIER") == 0)
        return TASK_DEP_BARRIER;
    if (strcmp(name, "UNLESS") == 0)
        return TASK_DEP_UNLESS;
    if (strcmp(name, "FOLD_HOLD") == 0)
        return TASK_DEP_FOLD_HOLD;
    return TASK_DEP_JOIN;
}

const char *edc_task_fail_name(edc_task_fail fail)
{
    switch (fail)
    {
    case EDC_FAIL_AUTH:
        return "AUTH";
    case EDC_FAIL_CONTEXT_OVERFLOW:
        return "CONTEXT_OVERFLOW";
    case EDC_FAIL_RATE_LIMIT:
        return "RATE_LIMIT";
    case EDC_FAIL_TRANSPORT:
        return "TRANSPORT";
    case EDC_FAIL_OTHER:
        return "OTHER";
    case EDC_FAIL_NONE:
        break;
    }
    return "NONE";
}

edc_task_fail edc_task_classify_fail(const char *name)
{
    if (!name)
        return EDC_FAIL_NONE;
    if (strcmp(name, "AUTH") == 0)
        return EDC_FAIL_AUTH;
    if (strcmp(name, "CONTEXT_OVERFLOW") == 0)
        return EDC_FAIL_CONTEXT_OVERFLOW;
    if (strcmp(name, "RATE_LIMIT") == 0)
        return EDC_FAIL_RATE_LIMIT;
    if (strcmp(name, "TRANSPORT") == 0)
        return EDC_FAIL_TRANSPORT;
    if (strcmp(name, "OTHER") == 0)
        return EDC_FAIL_OTHER;
    return EDC_FAIL_NONE;
}

void edc_task_set_fail(struct edc_task *task, edc_task_fail fail)
{
    if (!task)
        return;
    task->fail = fail;
}

const char *edc_task_state_str(const struct edc_task *task)
{
    if (!task)
        return "IDLE";
    switch (task->life)
    {
    case EDC_LIFE_INTERRUPTED:
        return "INTERRUPTED";
    case EDC_LIFE_COMPLETED:
        return "COMPLETED";
    case EDC_LIFE_CANCELLED:
        return "CANCELLED";
    case EDC_LIFE_ERROR:
        return "ERROR";
    case EDC_LIFE_ALIVE:
        break;
    }
    switch (task->step)
    {
    case EDC_TASKSTEP_READY:
        return "IDLE";
    case EDC_TASKSTEP_AWAIT_DEPS:
        return "WAITING_DEPS";
    case EDC_TASKSTEP_AWAIT_EXEC:
        return "LLM_PROCESSING";
    case EDC_TASKSTEP_AWAIT_TOOLS:
        return "TOOL_CALLING";
    case EDC_TASKSTEP_AWAIT_RESOURCE:
        return "WAITING_DEPS";
    case EDC_TASKSTEP_DONE:
        break;
    }
    return "IDLE";
}

static bool edc_task_is_valid_transition(edc_task_step from_step, edc_task_life from_life, edc_task_step to_step,
                                         edc_task_life to_life);

/* A transition states both "which step" and "alive?", and the matrix validates the pair -- so
 * the phase is never lost. Reads "can still advance" BEFORE writing, so the group's idle clock is
 * only touched when that answer actually changed. */
bool edc_task_move(struct edc_task *task, edc_task_step step, edc_task_life life)
{
    if (!task)
        return false;
    if (!edc_task_is_valid_transition(task->step, task->life, step, life))
        return false;
    const bool was_finished = edc_task_is_finished(task);
    task->step = step;
    task->life = life;
    if (life == EDC_LIFE_ALIVE)
    {
        task->end = EDC_END_NONE;
        task->fail = EDC_FAIL_NONE;
        task->blocked_end = EDC_END_NONE;
        if (task->blocked_by)
        {
            free(task->blocked_by);
            task->blocked_by = NULL;
        }
    }
    if (task->group && !edc_task_is_memory_sink(task) && was_finished != edc_task_is_finished(task))
        edc_task_group_refresh_busy(task->group, time(NULL));
    return true;
}

bool edc_task_await_exec(struct edc_task *task)
{
    return edc_task_move(task, EDC_TASKSTEP_AWAIT_EXEC, EDC_LIFE_ALIVE);
}

bool edc_task_await_tools(struct edc_task *task)
{
    return edc_task_move(task, EDC_TASKSTEP_AWAIT_TOOLS, EDC_LIFE_ALIVE);
}

bool edc_task_mark_ready(struct edc_task *task)
{
    return edc_task_move(task, EDC_TASKSTEP_READY, EDC_LIFE_ALIVE);
}

bool edc_task_mark_waiting_deps(struct edc_task *task)
{
    return edc_task_move(task, EDC_TASKSTEP_AWAIT_DEPS, EDC_LIFE_ALIVE);
}

bool edc_task_mark_completed(struct edc_task *task)
{
    return edc_task_move(task, EDC_TASKSTEP_DONE, EDC_LIFE_COMPLETED);
}

static void task_notify_dependents_failed(struct edc_task *task);
static void task_notify_dependents_cancelled(struct edc_task *task);

/* Failure = ERROR plus a broadcast to every dependent, so "a task failed" propagates no matter
 * who initiated it -- symmetric with send_signal: neither does host bookkeeping. A rejected
 * transition means it was not failing, so nothing is broadcast (idempotent). */
bool edc_task_mark_failed(struct edc_task *task)
{
    if (!task)
        return false;
    if (!edc_task_move(task, EDC_TASKSTEP_DONE, EDC_LIFE_ERROR))
        return false;
    task->end = EDC_END_FAILED;
    task_notify_dependents_failed(task);
    return true;
}

bool edc_task_mark_cancelled(struct edc_task *task)
{
    if (!edc_task_move(task, EDC_TASKSTEP_DONE, EDC_LIFE_CANCELLED))
        return false;
    task->end = EDC_END_STOPPED;
    return true;
}

bool edc_task_mark_skipped(struct edc_task *task)
{
    if (!edc_task_move(task, EDC_TASKSTEP_DONE, EDC_LIFE_CANCELLED))
        return false;
    task->end = EDC_END_SKIPPED;
    return true;
}

bool edc_task_mark_blocked(struct edc_task *task, edc_task_life life, const struct edc_task *source)
{
    if (!edc_task_move(task, EDC_TASKSTEP_DONE, life))
        return false;
    task->end = EDC_END_BLOCKED;
    task->blocked_end = source ? source->end : EDC_END_NONE;
    if (task->blocked_by)
    {
        free(task->blocked_by);
        task->blocked_by = NULL;
    }
    if (source && source->task_id > 0)
    {
        char idbuf[32];
        snprintf(idbuf, sizeof(idbuf), "%" PRId64, source->task_id);
        /* strdup, not sdscatprintf: this field is freed with free() everywhere, and an sds header
         * would turn that into an invalid free. */
        task->blocked_by = strdup(idbuf);
    }
    if (life == EDC_LIFE_CANCELLED)
        task_notify_dependents_cancelled(task);
    else
        task_notify_dependents_failed(task);
    return true;
}

/* Speaks about life only (keeps the step) and is broadcast like a failure: the process is gone,
 * so its dependents are in the same situation as if it had errored -- a JOIN dependent is
 * cancelled, a SEQUENCE edge is voided so the task behind can run. */
bool edc_task_mark_interrupted(struct edc_task *task)
{
    if (!task)
        return false;
    if (!edc_task_move(task, task->step, EDC_LIFE_INTERRUPTED))
        return false;
    task->end = EDC_END_INTERRUPTED;
    task_notify_dependents_failed(task);
    return true;
}

static bool edc_task_is_valid_transition(edc_task_step from_step, edc_task_life from_life, edc_task_step to_step,
                                         edc_task_life to_life)
{
    if (from_step == to_step && from_life == to_life)
        return false;

    switch (from_life)
    {
    case EDC_LIFE_COMPLETED:
        return false;
    case EDC_LIFE_CANCELLED:
        return (to_life == EDC_LIFE_ALIVE &&
                (to_step == EDC_TASKSTEP_READY || to_step == EDC_TASKSTEP_AWAIT_DEPS ||
                 to_step == EDC_TASKSTEP_AWAIT_EXEC || to_step == EDC_TASKSTEP_AWAIT_TOOLS)) ||
               (to_step == EDC_TASKSTEP_DONE && to_life == EDC_LIFE_CANCELLED);
    case EDC_LIFE_INTERRUPTED:
    case EDC_LIFE_ERROR:
        return (to_life == EDC_LIFE_ALIVE &&
                (to_step == EDC_TASKSTEP_READY || to_step == EDC_TASKSTEP_AWAIT_DEPS ||
                 to_step == EDC_TASKSTEP_AWAIT_EXEC || to_step == EDC_TASKSTEP_AWAIT_TOOLS)) ||
               (to_step == EDC_TASKSTEP_DONE && to_life == EDC_LIFE_CANCELLED);
    case EDC_LIFE_ALIVE:
        break;
    }

    if (to_life == EDC_LIFE_INTERRUPTED)
        return to_step == from_step;

    switch (from_step)
    {
    case EDC_TASKSTEP_READY:
        return (to_life == EDC_LIFE_ALIVE &&
                (to_step == EDC_TASKSTEP_AWAIT_EXEC || to_step == EDC_TASKSTEP_AWAIT_DEPS)) ||
               (to_step == EDC_TASKSTEP_DONE && (to_life == EDC_LIFE_CANCELLED || to_life == EDC_LIFE_ERROR));
    case EDC_TASKSTEP_AWAIT_DEPS:
    case EDC_TASKSTEP_AWAIT_RESOURCE:
        return (to_step == EDC_TASKSTEP_READY && to_life == EDC_LIFE_ALIVE) ||
               (to_step == EDC_TASKSTEP_DONE && (to_life == EDC_LIFE_CANCELLED || to_life == EDC_LIFE_ERROR));
    case EDC_TASKSTEP_AWAIT_EXEC:
        return (to_life == EDC_LIFE_ALIVE &&
                (to_step == EDC_TASKSTEP_AWAIT_TOOLS || to_step == EDC_TASKSTEP_AWAIT_DEPS)) ||
               (to_step == EDC_TASKSTEP_DONE &&
                (to_life == EDC_LIFE_COMPLETED || to_life == EDC_LIFE_CANCELLED || to_life == EDC_LIFE_ERROR));
    case EDC_TASKSTEP_AWAIT_TOOLS:
        return (to_life == EDC_LIFE_ALIVE &&
                (to_step == EDC_TASKSTEP_AWAIT_EXEC || to_step == EDC_TASKSTEP_AWAIT_DEPS)) ||
               (to_step == EDC_TASKSTEP_DONE &&
                (to_life == EDC_LIFE_COMPLETED || to_life == EDC_LIFE_CANCELLED || to_life == EDC_LIFE_ERROR));
    case EDC_TASKSTEP_DONE:
        return (to_life == EDC_LIFE_ALIVE &&
                (to_step == EDC_TASKSTEP_AWAIT_EXEC || to_step == EDC_TASKSTEP_AWAIT_DEPS)) ||
               (to_step == EDC_TASKSTEP_DONE && to_life == EDC_LIFE_CANCELLED);
    }
    return false;
}

/* Bypasses the state machine: for the initial state, fixtures and repair. Same group bookkeeping
 * as edc_task_move, so a resumed member makes its group busy again. */
void edc_task_force_move(struct edc_task *task, edc_task_step step, edc_task_life life)
{
    if (!task)
        return;
    const bool was_finished = edc_task_is_finished(task);
    task->step = step;
    task->life = life;
    if (task->group && !edc_task_is_memory_sink(task) && was_finished != edc_task_is_finished(task))
        edc_task_group_refresh_busy(task->group, time(NULL));
}

/* A new task is "parked with input, waiting to be dispatched": there is no "waiting for user
 * input" phase, so it starts at (READY, ALIVE). */
struct edc_task *edc_task_new(int64_t task_id, int64_t session_id, int64_t group_id, const char *desc,
                              edc_channel_type channel_type)
{
    struct edc_task *task = g_new0(struct edc_task, 1);
    task->task_id = task_id;
    task->session_id = session_id;
    task->group_id = group_id;
    task->description = strdup(desc ? desc : "");
    edc_task_force_move(task, EDC_TASKSTEP_READY, EDC_LIFE_ALIVE);
    task->sink = EDC_SINK_CHANNEL;
    task->is_group_leader = 0;
    task->channel_type = channel_type;

    edc_queue_init(&task->turns);

    return task;
}

static cJSON *turn_user_message_at(struct edc_turn *turn, int *out_ord)
{
    if (out_ord)
        *out_ord = -1;
    if (!turn)
        return NULL;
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
        cJSON *synthetic = cJSON_GetObjectItem(msg, "synthetic");
        if (synthetic && cJSON_IsTrue(synthetic))
        {
            cJSON_Delete(msg);
            continue;
        }
        if (out_ord)
            *out_ord = i;
        return msg;
    }
    return NULL;
}

static cJSON *turn_user_message(struct edc_turn *turn)
{
    return turn_user_message_at(turn, NULL);
}

/* The row is the truth: a decoration not written back disappears on the next read (and after a
 * restart). Re-write at the same position, then drop the local copy. */
void edc_task_set_user_origin(struct edc_task *task, const char *mid, const struct edc_payload *payload)
{
    if (!task || !task->active_turn)
        return;
    if (!mid && edc_payload_empty(payload))
        return;

    int ord = -1;
    cJSON *msg = turn_user_message_at(task->active_turn, &ord);
    if (!msg)
        return;

    if (mid && *mid)
    {
        cJSON_DeleteItemFromObject(msg, "mid");
        cJSON_AddStringToObject(msg, "mid", mid);
    }
    if (!edc_payload_empty(payload))
    {
        cJSON *map = cJSON_CreateObject();
        if (!map)
        {
            cJSON_Delete(msg);
            return;
        }
        for (int k = 0; k < payload->n; k++)
            cJSON_AddStringToObject(map, payload->items[k].key, payload->items[k].text);
        cJSON_DeleteItemFromObject(msg, "payload");
        cJSON_AddItemToObject(msg, "payload", map);
    }

    if (ord >= 0)
        edc_msg_append(task->active_turn->task_id, task->active_turn->turn_ord, ord, msg,
                       edc_token_estimate_msg(msg));
    cJSON_Delete(msg);
}

cJSON *edc_task_user_payload(struct edc_task *task)
{
    if (!task)
        return NULL;

    char *text = NULL;
    bool found = false;
    struct edc_turn *active = task->active_turn;
    if (active)
        text = edc_msg_user_payload_in_span(active->task_id, active->turn_ord, 0, active->msg_count, &found);
    if (!found)
    {
        for (size_t i = task->turns.tail; i > task->turns.head && !found; i--)
        {
            struct edc_turn *turn = (struct edc_turn *)task->turns.data[i - 1];
            if (turn)
                text = edc_msg_user_payload_in_span(turn->task_id, turn->turn_ord, 0, turn->msg_count, &found);
        }
    }
    if (!text)
        return NULL;

    cJSON *out = cJSON_Parse(text);
    free(text);
    return out;
}

cJSON *edc_task_find_user_payload(struct edc_task *task, const char *mid)
{
    if (!task || !mid || !*mid)
        return NULL;

    struct edc_turn *active = task->active_turn;
    if (active)
    {
        cJSON *msg = turn_user_message(active);
        if (msg)
        {
            const char *found = cJSON_GetStringValue(cJSON_GetObjectItem(msg, "mid"));
            cJSON *payload = cJSON_GetObjectItem(msg, "payload");
            cJSON *out = (found && strcmp(found, mid) == 0 && payload) ? cJSON_Duplicate(payload, 1) : NULL;
            cJSON_Delete(msg);
            if (out)
                return out;
        }
    }
    for (size_t i = task->turns.tail; i > task->turns.head; i--)
    {
        cJSON *msg = turn_user_message((struct edc_turn *)task->turns.data[i - 1]);
        if (!msg)
            continue;
        const char *found = cJSON_GetStringValue(cJSON_GetObjectItem(msg, "mid"));
        cJSON *payload = cJSON_GetObjectItem(msg, "payload");
        cJSON *out = (found && strcmp(found, mid) == 0 && payload) ? cJSON_Duplicate(payload, 1) : NULL;
        cJSON_Delete(msg);
        if (out)
            return out;
    }
    return NULL;
}

/* task_id 0 = "the store assigns one": the caller persists the child and reads the id back. The
 * child lands at READY, like edc_task_new. */
struct edc_task *edc_task_fork(struct edc_task *parent, int64_t task_id, const char *desc,
                               uint32_t fork_point_completion_seq, edc_channel_type channel_type)
{
    if (!parent)
        return NULL;

    struct edc_task *child = edc_task_new(task_id, parent->session_id, parent->group_id, desc, channel_type);
    child->forked_from = parent;
    child->fork_point_completion_seq = fork_point_completion_seq;
    return child;
}

struct edc_turn *edc_task_snapshot_turns(struct edc_task *task, int64_t dst_session_id,
                                         int64_t dst_group_id, int64_t dst_task_id,
                                         int dst_turn_ord)
{
    if (!task)
        return NULL;

    struct edc_turn *snap = edc_turn_new_for(dst_session_id, dst_group_id, dst_task_id, dst_turn_ord);

    for (size_t qi = task->turns.head; qi < task->turns.tail; qi++)
    {
        struct edc_turn *turn = task->turns.data[qi];
        if (!turn)
            continue;

        cJSON *arr = edc_turn_msgs(turn, 0, turn->msg_count);
        if (!arr)
            continue;
        while (cJSON_GetArraySize(arr) > 0)
        {
            cJSON *copy = cJSON_DetachItemFromArray(arr, 0);
            /* A copied message MUST NOT keep the source's identity: messages.id is the primary key,
             * so re-inserting the same id would REPLACE the original row and the parent would lose
             * that message. Dropping the field makes edc_turn_add_message mint a fresh one. */
            cJSON_DeleteItemFromObject(copy, "id");
            edc_turn_add_message(snap, copy);
        }
        cJSON_Delete(arr);
    }

    if (snap->msg_count == 0)
    {
        edc_turn_free(snap);
        return NULL;
    }
    return snap;
}

static void edc_task_free_turns(struct edc_task *task)
{
    struct edc_turn *turn;
    while ((turn = edc_queue_pop(&task->turns)) != NULL)
    {
        edc_turn_free(turn);
    }

    if (task->active_turn)
    {
        edc_turn_free(task->active_turn);
        task->active_turn = NULL;
    }

    edc_queue_destroy(&task->turns);
}

static void edc_task_free_deps(struct edc_task *task)
{
    struct edc_task_dep *dep, *tmp;

    LL_FOREACH_SAFE(task->deps, dep, tmp)
    {
        if (dep->source)
        {
            struct edc_task_dep *sd, *sd_tmp;
            LL_FOREACH_SAFE(dep->source->dependents, sd, sd_tmp)
            {
                if (sd->target == task)
                {
                    LL_DELETE(dep->source->dependents, sd);
                    free(sd);
                }
            }
        }
        LL_DELETE(task->deps, dep);
        free(dep);
    }

    LL_FOREACH_SAFE(task->dependents, dep, tmp)
    {
        if (dep->target)
        {
            struct edc_task_dep *td, *td_tmp;
            LL_FOREACH_SAFE(dep->target->deps, td, td_tmp)
            {
                if (td->source == task)
                {
                    LL_DELETE(dep->target->deps, td);
                    free(td);
                }
            }
            dep->target->deps_total--;

            if (edc_task_awaits_deps(dep->target) && dep->target->deps_completed >= dep->target->deps_total)
                edc_task_mark_ready(dep->target);
        }
        LL_DELETE(task->dependents, dep);
        free(dep);
    }

    if (task->blocked_by)
    {
        free(task->blocked_by);
        task->blocked_by = NULL;
    }
}

void edc_task_free(struct edc_task *task)
{
    if (!task)
        return;

    edc_task_free_turns(task);
    edc_task_free_deps(task);
    edc_task_tool_calls_clear(task);
    edc_task_drain_moves(task, NULL, NULL);

    free(task->description);

    if (task->raw_input)
        sdsfree(task->raw_input);

    if (task->output)
        sdsfree(task->output);
    edc_fold_files_free(task->fold_files);

    if (task->redirect_stdout)
        sdsfree(task->redirect_stdout);
    if (task->redirect_stderr)
        sdsfree(task->redirect_stderr);

    if (task->todos)
        cJSON_Delete(task->todos);

    free(task);
}

/* Position IS the storage key. Only a turn with a PLACEHOLDER owner is re-keyed: one that already
 * names this task was created with the ordinal its caller wanted (a fork snapshot parked at 1
 * beside the in-flight turn at 0), and the queue length would move it onto another turn's rows. */
void edc_task_add_turn(struct edc_task *task, struct edc_turn *turn)
{
    if (!task || !turn)
        return;
    if (turn->task_id == 0 || turn->task_id != task->task_id)
    {
        /* Its message rows move with it -- rebinding without moving would orphan the conversation. */
        const int ord = (int)edc_queue_length(&task->turns);
        edc_msg_turn_move(turn->task_id, turn->turn_ord, task->session_id, task->group_id,
                          task->task_id, ord);
        edc_turn_set_key(turn, task->session_id, task->group_id, task->task_id, ord);
    }
    edc_queue_push(&task->turns, turn);
}

/* Committing a turn means every tool of that round is done (records are removed on response), so
 * the ledger is cleared here. */
void edc_task_commit_active_turn(struct edc_task *task)
{
    if (!task || !task->active_turn)
        return;
    edc_task_tool_calls_clear(task);
    edc_queue_push(&task->turns, task->active_turn);
    task->active_turn = NULL;
}

size_t edc_task_message_count(const struct edc_task *task)
{
    if (!task)
        return 0;
    size_t n = 0;
    for (size_t i = task->turns.head; i < task->turns.tail; i++)
    {
        struct edc_turn *turn = (struct edc_turn *)task->turns.data[i];
        if (turn)
            n += (size_t)turn->msg_count;
    }
    if (task->active_turn)
        n += (size_t)task->active_turn->msg_count;
    return n;
}

static void append_user_msg(const cJSON *msg, sds *out)
{
    if (!msg || !out)
        return;
    const char *role = cJSON_GetStringValue(cJSON_GetObjectItem(msg, "role"));
    if (!role || strcmp(role, "user") != 0)
        return;
    const char *content = cJSON_GetStringValue(cJSON_GetObjectItem(msg, "content"));
    if (!content)
        return;
    *out = *out ? sdscatprintf(*out, "\n%s", content) : sdsnew(content);
}

static void collect_user_msgs(const struct edc_turn *turn, sds *out)
{
    if (!turn || !out)
        return;
    for (int j = 0; j < turn->msg_count; j++)
    {
        cJSON *msg = edc_turn_msg_at(turn, j);
        if (!msg)
            continue;
        append_user_msg(msg, out);
        cJSON_Delete(msg);
    }
}

sds edc_task_user_input(const struct edc_task *task, const cJSON *session_messages)
{
    (void)session_messages;
    if (!task)
        return NULL;
    sds out = NULL;
    for (size_t i = task->turns.head; i < task->turns.tail; i++)
        collect_user_msgs((const struct edc_turn *)task->turns.data[i], &out);
    collect_user_msgs(task->active_turn, &out);
    return out;
}

void edc_task_note_todo_sync(struct edc_task *task)
{
    if (!task)
        return;
    task->todo_sync_gap = 0;
}

/* At the threshold this request appends the reminder once and resets the count, so it is not
 * repeated every request until the model calls todowrite or the gap grows again. */
bool edc_task_llm_request_poke(struct edc_task *task)
{
    if (!task)
        return false;
    task->todo_sync_gap++;
    if (task->todo_sync_gap >= EDC_TODO_SYNC_REMIND_GAP)
    {
        task->todo_sync_gap = 0;
        return true;
    }
    return false;
}

/* All-zero = the provider gave no usage (or the response was an error): write nothing, so a
 * provider that reports nothing cannot erase the current context width. */
void edc_task_add_usage(struct edc_task *task, int64_t prompt_tokens, int64_t completion_tokens,
                        int64_t total_tokens, int64_t cached_tokens)
{
    if (!task)
        return;

    if (prompt_tokens <= 0 && completion_tokens <= 0 && total_tokens <= 0 && cached_tokens <= 0)
        return;

    if (prompt_tokens < 0)
        prompt_tokens = 0;
    if (completion_tokens < 0)
        completion_tokens = 0;
    if (cached_tokens < 0)
        cached_tokens = 0;
    if (total_tokens <= 0)
        total_tokens = prompt_tokens + completion_tokens;

    task->tokens_prompt += prompt_tokens;
    task->tokens_completion += completion_tokens;
    task->tokens_total += total_tokens;
    task->tokens_cached += cached_tokens;

    if (total_tokens > 0)
    {
        task->last_total_tokens = total_tokens;
        task->last_fold_epoch = task->group ? task->group->fold_epoch : 0;
        task->last_hist_len = edc_task_group_history_count(task->group);
        task->last_turn_len = task->active_turn ? task->active_turn->msg_count : 0;
    }
}

void edc_task_memo_commit(struct edc_task *task)
{
    if (!task)
        return;
    if (task->memo_notice_seq > task->memo_seen_seq)
        task->memo_seen_seq = task->memo_notice_seq;
    if (task->memo_notice_catalogue)
    {
        task->memo_baseline_done = true;
        task->memo_notice_catalogue = false;
    }
}

#define EDC_TASK_MAX_DEPTH 64

static bool edc_task_can_reach(struct edc_task *from, struct edc_task *to, int depth)
{
    if (depth > EDC_TASK_MAX_DEPTH)
        return false;
    if (from == to)
        return true;

    struct edc_task_dep *dep;
    LL_FOREACH(from->deps, dep)
    {
        if (dep->cancelled)
            continue;
        if (edc_task_can_reach(dep->source, to, depth + 1))
            return true;
    }
    return false;
}

static void task_recount_deps(struct edc_task *task)
{
    size_t total = 0, completed = 0;
    struct edc_task_dep *dep;
    LL_FOREACH(task->deps, dep)
    {
        if (dep->cancelled)
            continue;
        total++;
        if (dep->completed)
            completed++;
    }
    task->deps_total = total;
    task->deps_completed = completed;
}

/* DFS cycle detection: if `source` can reach `target`, adding target->source would deadlock. A
 * VOIDED edge imposes no order, so it is not counted -- re-queueing the stopped task behind the
 * one that took its place must stay possible. */
bool edc_task_add_dependency(struct edc_task *target, struct edc_task *source, edc_task_dep_type type)
{
    if (!target || !source || target == source)
        return false;

    if (edc_task_can_reach(source, target, 0))
        return false;

    struct edc_task_dep *existing;
    LL_FOREACH(target->deps, existing)
    {
        if (existing->source == source)
            break;
    }
    if (existing && !existing->cancelled)
        return false;
    if (existing)
    {
        existing->cancelled = false;
        existing->type = type;
        struct edc_task_dep *sd;
        LL_FOREACH(source->dependents, sd)
        {
            if (sd->target == target)
            {
                sd->cancelled = false;
                sd->type = type;
                break;
            }
        }
        task_recount_deps(target);

        if (edc_task_is_completed(source))
            edc_task_on_dep_completed(target, source);
        else if (edc_task_is_ready(target))
            edc_task_mark_waiting_deps(target);
        return true;
    }

    struct edc_task_dep *dep_t = g_new0(struct edc_task_dep, 1);
    dep_t->source = source;
    dep_t->target = target;
    dep_t->type = type;
    EDC_LL_APPEND(struct edc_task_dep, target->deps, dep_t);

    struct edc_task_dep *dep_s = g_new0(struct edc_task_dep, 1);
    dep_s->source = source;
    dep_s->target = target;
    dep_s->type = type;
    EDC_LL_APPEND(struct edc_task_dep, source->dependents, dep_s);

    target->deps_total++;

    if (edc_task_is_completed(source))
    {
        edc_task_on_dep_completed(target, source);
    }
    else if (edc_task_is_ready(target))
    {
        edc_task_mark_waiting_deps(target);
    }

    return true;
}

bool edc_task_depends_on(const struct edc_task *target, const struct edc_task *source)
{
    if (!target || !source)
        return false;
    struct edc_task_dep *dep;
    LL_FOREACH(target->deps, dep)
    {
        if (dep->source == source && !dep->cancelled)
            return true;
    }
    return false;
}

bool edc_task_has_unresolved_deps(const struct edc_task *task){
    if (!task)
        return false;
    struct edc_task_dep *dep;
    LL_FOREACH(task->deps, dep)
    {
        if (!dep->completed && !dep->cancelled)
            return true;
    }
    return false;
}

static void task_record_move(struct edc_task *source, struct edc_task *moved, edc_task_move_kind kind, sds notice);

void edc_task_on_dep_completed(struct edc_task *target, struct edc_task *source)
{
    if (!target || !source)
        return;

    struct edc_task_dep *hold_check;
    LL_FOREACH(target->deps, hold_check)
    {
        if (hold_check->source == source && hold_check->type == TASK_DEP_FOLD_HOLD &&
            !hold_check->completed && !hold_check->cancelled &&
            source->sink == EDC_SINK_GROUP_MEMORY)
            return;
    }

    struct edc_task_dep *found = NULL;
    struct edc_task_dep *dep;
    LL_FOREACH(target->deps, dep)
    {
        if (dep->source == source && !dep->completed && !dep->cancelled)
        {
            found = dep;
            dep->completed = true;
            target->deps_completed++;

            struct edc_task_dep *sd;
            LL_FOREACH(source->dependents, sd)
            {
                if (sd->target == target && !sd->completed)
                {
                    sd->completed = true;
                    break;
                }
            }
            break;
        }
    }

    if (found && found->type == TASK_DEP_UNLESS)
    {
        if (edc_task_awaits_deps(target))
        {
            edc_task_step step_before = target->step;
            edc_task_life life_before = target->life;
            edc_task_mark_skipped(target);
            if (target->step != step_before || target->life != life_before)
                task_record_move(source, target, EDC_MOVE_CASCADED, NULL);
        }
        return;
    }

    char source_id_text[32];
    snprintf(source_id_text, sizeof(source_id_text), "%" PRId64, source->task_id);
    if (target->end == EDC_END_BLOCKED && target->blocked_by && source->task_id > 0 &&
        strcmp(target->blocked_by, source_id_text) == 0 && !edc_task_awaits_deps(target))
    {
        edc_task_set_output(target, NULL);
        edc_task_step step_before = target->step;
        edc_task_life life_before = target->life;
        edc_task_mark_waiting_deps(target);
        if (target->step != step_before || target->life != life_before)
            task_record_move(source, target, EDC_MOVE_UNBLOCKED,
                             sdscatprintf(sdsempty(), "`%" PRId64 "` is running again — its dependency `%" PRId64 "` produced.",
                                          (int64_t)target->task_id, (int64_t)source->task_id));
    }

    if (target->deps_completed >= target->deps_total && edc_task_awaits_deps(target))
    {
        edc_task_step step_before = target->step;
        edc_task_life life_before = target->life;
        edc_task_mark_ready(target);
        if (target->step != step_before || target->life != life_before)
            task_record_move(source, target, EDC_MOVE_RELEASED, NULL);
    }
}

static void task_record_move(struct edc_task *source, struct edc_task *moved, edc_task_move_kind kind, sds notice)
{
    if (!source || !moved)
    {
        if (notice)
            sdsfree(notice);
        return;
    }
    struct edc_task_move_report *r = malloc(sizeof(*r));
    if (!r)
    {
        if (notice)
            sdsfree(notice);
        return;
    }
    r->task = moved;
    r->kind = kind;
    r->notice = notice;
    r->next = source->moved_report;
    source->moved_report = r;
}

static void task_void_dep(struct edc_task_dep *dep, struct edc_task *target, struct edc_task *source)
{
    dep->cancelled = true;

    struct edc_task_dep *sd;
    LL_FOREACH(source->dependents, sd)
    {
        if (sd->target == target && !sd->cancelled)
        {
            sd->cancelled = true;
            break;
        }
    }

    size_t active_deps = 0;
    struct edc_task_dep *d;
    LL_FOREACH(target->deps, d)
    {
        if (!d->cancelled)
            active_deps++;
    }
    target->deps_total = active_deps;

    if (target->deps_completed >= target->deps_total && edc_task_awaits_deps(target))
    {
        edc_task_step step_before = target->step;
        edc_task_life life_before = target->life;
        edc_task_mark_ready(target);
        if (target->step != step_before || target->life != life_before)
            task_record_move(source, target, EDC_MOVE_RELEASED, NULL);
    }
}

/* Re-decide the dependent NOW. Dropping an edge is the one way a task can lose its last
 * unsatisfied dependency without anything producing, and nothing would ever look at it again: it
 * would sit in dep-wait forever, holding the group's front. Only a still-waiting task is released
 * -- one that already ENDED keeps its state and its reason (it is resumable). */
bool edc_task_drop_dep(struct edc_task *target, struct edc_task *source)
{
    if (!target || !source)
        return false;
    struct edc_task_dep *dep;
    LL_FOREACH(target->deps, dep)
    {
        if (dep->source != source || dep->completed || dep->cancelled)
            continue;
        task_void_dep(dep, target, source);
        return true;
    }
    return false;
}

void edc_task_drain_moves(struct edc_task *task,
                          void (*cb)(void *ctx, struct edc_task *moved, edc_task_move_kind kind, const char *notice),
                          void *ctx)
{
    if (!task)
        return;
    while (task->moved_report)
    {
        struct edc_task_move_report *r = task->moved_report;
        task->moved_report = r->next;
        if (cb)
            cb(ctx, r->task, r->kind, r->notice);
        if (r->notice)
            sdsfree(r->notice);
        free(r);
    }
}

void edc_task_on_dep_cancelled(struct edc_task *target, struct edc_task *source)
{
    if (!target || !source)
        return;

    struct edc_task_dep *dep = NULL;
    LL_FOREACH(target->deps, dep)
    {
        if (dep->source == source && !dep->completed && !dep->cancelled)
            break;
    }
    if (!dep)
        return;

    if (dep->type == TASK_DEP_BARRIER || dep->type == TASK_DEP_UNLESS)
    {
        task_void_dep(dep, target, source);
        return;
    }
    if (dep->type == TASK_DEP_FOLD_HOLD)
        return;

    edc_task_step step_before = target->step;
    edc_task_life life_before = target->life;
    edc_task_mark_blocked(target, EDC_LIFE_CANCELLED, source);
    if (target->step != step_before || target->life != life_before)
        task_record_move(source, target, EDC_MOVE_CASCADED, NULL);
}

void edc_task_on_dep_failed(struct edc_task *target, struct edc_task *source)
{
    if (!target || !source)
        return;

    struct edc_task_dep *dep = NULL;
    LL_FOREACH(target->deps, dep)
    {
        if (dep->source == source && !dep->completed && !dep->cancelled)
            break;
    }
    if (!dep)
        return;

    if (dep->type == TASK_DEP_BARRIER || dep->type == TASK_DEP_UNLESS)
    {
        task_void_dep(dep, target, source);
        return;
    }
    if (dep->type == TASK_DEP_FOLD_HOLD)
        return;

    edc_task_step step_before = target->step;
    edc_task_life life_before = target->life;

    const char *what = edc_task_is_interrupted(source) ? "was interrupted" : "failed";
    const char *why = (dep->type == TASK_DEP_JOIN)
                          ? "so the output it was waiting for is not available -- resume that one to get it"
                          : "so this task cannot go on -- resume that one first";
    if (source->task_id)
        edc_task_set_output(target, sdscatprintf(sdsempty(), "[failed: its dependency %s %s, %s]", edc_id_str(source->task_id),
                                                 what, why));
    else
        edc_task_set_output(target, sdscatprintf(sdsempty(), "[failed: a dependency %s, %s]", what, why));

    edc_task_mark_blocked(target, EDC_LIFE_ERROR, source);
    if (target->step != step_before || target->life != life_before)
        task_record_move(source, target, EDC_MOVE_CASCADED, NULL);
}

int edc_task_rebind_fold_holds(struct edc_task *old, struct edc_task *fresh)
{
    if (!old || !fresh || old == fresh)
        return 0;

    size_t n = 0;
    struct edc_task_dep *dep;
    LL_FOREACH(old->dependents, dep)
    {
        if (!dep->cancelled && !dep->completed && dep->type == TASK_DEP_FOLD_HOLD)
            n++;
    }
    if (n == 0)
        return 0;

    struct edc_task **targets = malloc(n * sizeof(*targets));
    if (!targets)
        return 0;
    size_t i = 0;
    LL_FOREACH(old->dependents, dep)
    {
        if (!dep->cancelled && !dep->completed && dep->type == TASK_DEP_FOLD_HOLD)
            targets[i++] = dep->target;
    }

    for (size_t k = 0; k < i; k++)
    {
        struct edc_task *target = targets[k];
        struct edc_task_dep *t_dep = NULL, *s_dep = NULL;
        LL_FOREACH(target->deps, dep)
        {
            if (dep->source == old && dep->type == TASK_DEP_FOLD_HOLD && !dep->cancelled &&
                !dep->completed)
            {
                t_dep = dep;
                break;
            }
        }
        LL_FOREACH(old->dependents, dep)
        {
            if (dep->target == target && dep->type == TASK_DEP_FOLD_HOLD && !dep->cancelled &&
                !dep->completed)
            {
                s_dep = dep;
                break;
            }
        }
        if (!t_dep || !s_dep)
            continue;

        struct edc_task_dep **link = &old->dependents;
        while (*link && *link != s_dep)
            link = &(*link)->next;
        if (*link == s_dep)
        {
            *link = s_dep->next;
            s_dep->next = NULL;
            s_dep->source = fresh;
            t_dep->source = fresh;
            struct edc_task_dep **tail = &fresh->dependents;
            while (*tail)
                tail = &(*tail)->next;
            *tail = s_dep;
        }
    }
    free(targets);
    return (int)i;
}

void edc_group_fold_release_holds(struct edc_task *fold)
{
    if (!fold)
        return;
    size_t n = 0;
    struct edc_task_dep *dep;
    LL_FOREACH(fold->dependents, dep)
    {
        if (!dep->cancelled && !dep->completed && dep->type == TASK_DEP_FOLD_HOLD)
            n++;
    }
    if (n == 0)
        return;
    struct edc_task **targets = malloc(n * sizeof(*targets));
    if (!targets)
        return;
    size_t i = 0;
    LL_FOREACH(fold->dependents, dep)
    {
        if (!dep->cancelled && !dep->completed && dep->type == TASK_DEP_FOLD_HOLD)
            targets[i++] = dep->target;
    }
    for (size_t k = 0; k < i; k++)
    {
        struct edc_task *target = targets[k];
        struct edc_task_dep *t_dep = NULL, *s_dep = NULL;
        LL_FOREACH(target->deps, dep)
        {
            if (dep->source == fold && dep->type == TASK_DEP_FOLD_HOLD && !dep->completed &&
                !dep->cancelled)
            {
                t_dep = dep;
                break;
            }
        }
        LL_FOREACH(fold->dependents, dep)
        {
            if (dep->target == target && dep->type == TASK_DEP_FOLD_HOLD && !dep->completed &&
                !dep->cancelled)
            {
                s_dep = dep;
                break;
            }
        }
        if (!t_dep || !s_dep)
            continue;
        t_dep->completed = s_dep->completed = true;
        target->deps_completed++;
        if (target->deps_completed >= target->deps_total && edc_task_awaits_deps(target))
            edc_task_mark_ready(target);
    }
    free(targets);
}

static void task_notify_dependents_failed(struct edc_task *task)
{
    if (!task)
        return;

    size_t n = 0;
    struct edc_task_dep *dep;
    LL_FOREACH(task->dependents, dep)
    n++;
    if (n == 0)
        return;

    struct edc_task **targets = malloc(n * sizeof(*targets));
    if (!targets)
        return;
    size_t i = 0;
    LL_FOREACH(task->dependents, dep)
    targets[i++] = dep->target;
    for (size_t k = 0; k < i; k++)
        edc_task_on_dep_failed(targets[k], task);
    free(targets);
}

void edc_task_notify_dependents(struct edc_task *task)
{
    if (!task)
        return;

    struct edc_task_dep *dep, *tmp;
    LL_FOREACH_SAFE(task->dependents, dep, tmp)
    {
        if (!dep->cancelled && !dep->completed)
        {
            if (dep->type == TASK_DEP_FOLD_HOLD && task->sink == EDC_SINK_GROUP_MEMORY)
                continue;
            dep->completed = true;
            edc_task_on_dep_completed(dep->target, task);
        }
    }
}

static void task_notify_dependents_cancelled(struct edc_task *task)
{
    size_t n = 0;
    struct edc_task_dep *dep;
    LL_FOREACH(task->dependents, dep)
    n++;
    if (n == 0)
        return;
    struct edc_task **targets = malloc(n * sizeof(*targets));
    if (!targets)
        return;
    size_t i = 0;
    LL_FOREACH(task->dependents, dep)
    targets[i++] = dep->target;
    for (size_t k = 0; k < i; k++)
        edc_task_on_dep_cancelled(targets[k], task);
    free(targets);
}

bool edc_task_is_running(const struct edc_task *task)
{
    return edc_task_awaits_exec(task) || edc_task_awaits_tools(task);
}

void edc_task_send_signal(struct edc_task *task, edc_task_signal sig)
{
    if (!task)
        return;

    task->cancelled_request = 1;

    /* State first, then tell dependents: a cascade records what became of its source.
     * SIGKILL is a host-level force stop -- same local cancellation, no cascade by design. */
    if (sig == TASK_SIGTERM)
    {
        edc_task_mark_cancelled(task);
        edc_task_tool_calls_clear(task);
        task_notify_dependents_cancelled(task);
    }
    else
    {
        edc_task_tool_calls_clear(task);
        edc_task_mark_cancelled(task);
    }
    /* Our own deps stay: cancel is stop, not reclaim. Detaching them would let resume
     * run as if the input it was owed never existed. */
}

static void edc_task_tool_call_record_free(struct edc_tool_call_record *rec)
{
    if (!rec)
        return;
    if (rec->call_id)
        sdsfree(rec->call_id);
    if (rec->name)
        sdsfree(rec->name);
    if (rec->args)
        cJSON_Delete(rec->args);
    free(rec);
}

struct edc_tool_call_record *edc_task_tool_call_add(struct edc_task *task, const char *call_id, const char *name,
                                                    cJSON *args)
{
    if (!task)
        return NULL;
    struct edc_tool_call_record *rec = g_new0(struct edc_tool_call_record, 1);
    rec->call_id = call_id ? sdsnew(call_id) : NULL;
    rec->name = name ? sdsnew(name) : NULL;
    rec->args = args ? cJSON_Duplicate(args, 1) : NULL;
    rec->status = TOOL_CALL_PENDING;
    EDC_LL_APPEND(struct edc_tool_call_record, task->tool_calls, rec);
    return rec;
}

struct edc_tool_call_record *edc_task_tool_call_find(struct edc_task *task, const char *call_id)
{
    if (!task || !call_id)
        return NULL;
    struct edc_tool_call_record *rec;
    LL_FOREACH(task->tool_calls, rec)
    {
        if (rec->call_id && strcmp(rec->call_id, call_id) == 0)
            return rec;
    }
    return NULL;
}

struct edc_tool_call_record *edc_task_tool_call_mark_executing(struct edc_task *task, const char *call_id)
{
    struct edc_tool_call_record *rec = edc_task_tool_call_find(task, call_id);
    if (rec)
        rec->status = TOOL_CALL_EXECUTING;
    return rec;
}

bool edc_task_tool_call_remove(struct edc_task *task, const char *call_id)
{
    if (!task || !call_id)
        return false;
    struct edc_tool_call_record *rec, *tmp;
    LL_FOREACH_SAFE(task->tool_calls, rec, tmp)
    {
        if (rec->call_id && strcmp(rec->call_id, call_id) == 0)
        {
            LL_DELETE(task->tool_calls, rec);
            edc_task_tool_call_record_free(rec);
            return true;
        }
    }
    return false;
}

void edc_task_tool_calls_clear(struct edc_task *task)
{
    if (!task)
        return;
    struct edc_tool_call_record *rec, *tmp;
    LL_FOREACH_SAFE(task->tool_calls, rec, tmp)
    {
        LL_DELETE(task->tool_calls, rec);
        edc_task_tool_call_record_free(rec);
    }
    task->tool_calls = NULL;
}

bool edc_task_has_pending_tool_calls(const struct edc_task *task)
{
    return task && task->tool_calls != NULL;
}

static const char *const kInterruptedToolNote =
    "[interrupted: this tool was still running when the process restarted; it did not produce a result]";

const char *edc_task_interrupted_tool_note(void)
{
    return kInterruptedToolNote;
}

static bool task_turn_has_tool_response(struct edc_turn *turn, size_t upto, const char *call_id)
{
    for (size_t i = 0; i < upto; i++)
    {
        cJSON *m = edc_turn_msg_at(turn, (int)i);
        if (!m)
            continue;
        cJSON *role = cJSON_GetObjectItem(m, "role");
        cJSON *tcid = cJSON_GetObjectItem(m, "tool_call_id");
        const bool hit = role && cJSON_IsString(role) && strcmp(role->valuestring, "tool") == 0 && tcid &&
                         cJSON_IsString(tcid) && strcmp(tcid->valuestring, call_id) == 0;
        cJSON_Delete(m);
        if (hit)
            return true;
    }
    return false;
}

void edc_task_repair_dangling_tool_calls(struct edc_task *task)
{
    struct edc_turn *turn = (task && task->active_turn) ? task->active_turn : NULL;
    if (!turn)
        return;

    size_t n = (size_t)turn->msg_count;
    for (size_t i = 0; i < n; i++)
    {
        cJSON *m = edc_turn_msg_at(turn, (int)i);
        if (!m)
            continue;
        cJSON *role = cJSON_GetObjectItem(m, "role");
        cJSON *tcs = cJSON_GetObjectItem(m, "tool_calls");
        if (!role || !cJSON_IsString(role) || strcmp(role->valuestring, "assistant") != 0 || !tcs ||
            !cJSON_IsArray(tcs))
        {
            cJSON_Delete(m);
            continue;
        }

        cJSON *tc = NULL;
        cJSON_ArrayForEach(tc, tcs)
        {
            cJSON *id = cJSON_GetObjectItem(tc, "id");
            if (!id || !cJSON_IsString(id) || !id->valuestring || !*id->valuestring)
                continue;

            const struct edc_tool_call_record *rec = edc_task_tool_call_find(task, id->valuestring);
            if (rec && rec->status != TOOL_CALL_EXECUTING)
                continue;
            if (task_turn_has_tool_response(turn, n, id->valuestring))
            {
                edc_task_tool_call_remove(task, id->valuestring);
                continue;
            }

            cJSON *fn = cJSON_GetObjectItem(tc, "function");
            cJSON *nm = fn ? cJSON_GetObjectItem(fn, "name") : NULL;
            edc_turn_add_tool_message(turn, id->valuestring, (nm && cJSON_IsString(nm)) ? nm->valuestring : "",
                                      kInterruptedToolNote);
            edc_task_tool_call_remove(task, id->valuestring);
        }
        cJSON_Delete(m);
    }
}

bool edc_task_recover_unanswered_tool_turn(struct edc_task *task)
{
    if (task->active_turn || edc_queue_length(&task->turns) == 0)
        return false;

    struct edc_turn *last = (struct edc_turn *)task->turns.data[task->turns.tail - 1];
    cJSON *tail = edc_turn_msg_at(last, last->msg_count - 1);
    const cJSON *role = cJSON_GetObjectItem(tail, "role");
    const cJSON *tcs = cJSON_GetObjectItem(tail, "tool_calls");
    const bool unanswered =
        role && cJSON_IsString(role) && strcmp(role->valuestring, "assistant") == 0 && cJSON_IsArray(tcs);
    if (!unanswered)
    {
        cJSON_Delete(tail);
        return false;
    }

    task->turns.tail--;
    task->active_turn = last;

    const cJSON *tc = NULL;
    cJSON_ArrayForEach(tc, tcs)
    {
        const cJSON *id = cJSON_GetObjectItem(tc, "id");
        const char *cid = (id && cJSON_IsString(id)) ? id->valuestring : NULL;
        if (cid && *cid && !edc_task_tool_call_find(task, cid) &&
            !task_turn_has_tool_response(last, last->msg_count, cid))
            edc_task_tool_call_add(task, cid, NULL, NULL)->status = TOOL_CALL_EXECUTING;
    }
    cJSON_Delete(tail);
    return true;
}

void edc_task_set_output(struct edc_task *task, sds output)
{
    if (!task)
        return;
    if (task->output)
        sdsfree(task->output);
    task->output = output;
}

sds edc_task_get_output(struct edc_task *task)
{
    if (!task)
        return NULL;
    return task->output;
}

void edc_task_set_completion_seq(struct edc_task *task, uint32_t seq)
{
    if (!task)
        return;
    task->completion_seq = seq;
}

bool edc_task_is_memory_sink(const struct edc_task *task)
{
    return task && (task->sink == EDC_SINK_GROUP_MEMORY || task->sink == EDC_SINK_SESSION_MEMORY ||
                    task->sink == EDC_SINK_GROUP_TITLE);
}

bool edc_task_is_foldable(struct edc_task *task)
{
    return task && !edc_task_is_memory_sink(task) && edc_task_is_completed(task) &&
           edc_task_unfolded_msg_count(task) > 0;
}

size_t edc_task_turn_msg_count(struct edc_task *task)
{
    if (!task)
        return 0;

    size_t n = 0;
    for (size_t qi = task->turns.head; qi < task->turns.tail; qi++)
    {
        struct edc_turn *turn = task->turns.data[qi];
        n += (size_t)turn->msg_count;
    }
    return n;
}

size_t edc_task_unfolded_msg_count(struct edc_task *task)
{
    if (!task)
        return 0;

    size_t n = 0;
    for (size_t qi = task->turns.head; qi < task->turns.tail; qi++)
    {
        struct edc_turn *turn = task->turns.data[qi];
        size_t len = (size_t)turn->msg_count;
        size_t folded = (turn->folded_prefix > 0) ? (size_t)turn->folded_prefix : 0;
        if (folded > len)
            folded = len;
        n += len - folded;
    }
    return n;
}

bool edc_task_has_folded_turns(struct edc_task *task)
{
    if (!task)
        return false;

    for (size_t qi = task->turns.head; qi < task->turns.tail; qi++)
    {
        struct edc_turn *turn = task->turns.data[qi];
        if (turn->folded_prefix > 0)
            return true;
    }
    return false;
}

cJSON *edc_task_get_context_messages(struct edc_task *task, struct edc_config *config)
{
    if (!task)
        return cJSON_CreateArray();

    cJSON *messages = cJSON_CreateArray();

    if (config)
    {
        sds default_prompt = edc_context_build_system_prompt(config, NULL);
        cJSON *sys_msg = cJSON_CreateObject();
        cJSON_AddStringToObject(sys_msg, "role", "system");
        cJSON_AddStringToObject(sys_msg, "content", default_prompt);
        cJSON_AddItemToArray(messages, sys_msg);
        sdsfree(default_prompt);
    }

    for (size_t qi = task->turns.head; qi < task->turns.tail; qi++)
    {
        struct edc_turn *turn = task->turns.data[qi];
        cJSON *arr = edc_turn_msgs(turn, 0, turn->msg_count);
        if (arr)
        {
            while (cJSON_GetArraySize(arr) > 0)
                cJSON_AddItemToArray(messages, cJSON_DetachItemFromArray(arr, 0));
            cJSON_Delete(arr);
        }
    }

    struct edc_task_dep *dep;
    LL_FOREACH(task->deps, dep)
    {
        if (dep->completed && dep->source->output)
        {
            sds note = sdscatprintf(sdsempty(), "[subtask %s result]:\n%s", dep->source->description, dep->source->output);
            cJSON *sys = cJSON_CreateObject();
            cJSON_AddStringToObject(sys, "role", "system");
            cJSON_AddStringToObject(sys, "content", note);
            cJSON_AddItemToArray(messages, sys);
            sdsfree(note);
        }
    }

    return messages;
}

struct edc_session *edc_task_session(const struct edc_task *task)
{
    if (!task || !task->group)
        return NULL;
    return task->group->session;
}

void edc_task_flush_redirects(struct edc_task *task)
{
    if (!task)
        return;

    if (task->redirect_stdout)
    {
        FILE *f = fopen(task->redirect_stdout, task->redirect_append ? "a" : "w");
        if (f)
        {
            if (task->output)
                fputs(task->output, f);
            fclose(f);
        }
    }
    if (task->redirect_stderr)
    {
        FILE *f = fopen(task->redirect_stderr, task->redirect_stderr_append ? "a" : "w");
        if (f)
        {
            if (task->output)
                fputs(task->output, f);
            fclose(f);
        }
    }
}
