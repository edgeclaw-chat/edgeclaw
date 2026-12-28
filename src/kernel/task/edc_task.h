#ifndef __BC_TASK_H__
#define __BC_TASK_H__

#include "edc_config.h"
#include "edc_containers.h"
#include "edc_fold_files.h"
#include "edc_task_types.h"
#include "edc_turn.h"
#include "sds.h"
#include <cJSON.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>

struct edc_session;
struct edc_config;
struct edc_task;
struct edc_task_move_report;

typedef enum
{
    EDC_TASKSTEP_READY,          /* ready to run */
    EDC_TASKSTEP_AWAIT_DEPS,
    EDC_TASKSTEP_AWAIT_EXEC,
    EDC_TASKSTEP_AWAIT_TOOLS,
    EDC_TASKSTEP_AWAIT_RESOURCE,
    EDC_TASKSTEP_DONE,
} edc_task_step;

typedef enum
{
    EDC_LIFE_ALIVE,
    EDC_LIFE_INTERRUPTED,
    EDC_LIFE_COMPLETED,
    EDC_LIFE_CANCELLED,
    EDC_LIFE_ERROR,
} edc_task_life;

extern const char *edc_task_step_name(edc_task_step step);
extern const char *edc_task_life_name(edc_task_life life);
extern edc_task_step edc_task_classify_step(const char *name);
extern edc_task_life edc_task_classify_life(const char *name);

extern const char *edc_task_end_name(edc_task_end end);
extern edc_task_end edc_task_classify_end(const char *name);

extern void edc_task_set_fail(struct edc_task *task, edc_task_fail fail);

typedef enum
{
    EDC_SINK_CHANNEL,
    EDC_SINK_GROUP_MEMORY,
    EDC_SINK_SESSION_MEMORY,
    EDC_SINK_GROUP_TITLE,
} edc_sink;

extern const char *edc_task_sink_name(edc_sink sink);
extern void edc_task_memo_commit(struct edc_task *task);
extern edc_sink edc_task_classify_sink(const char *name);

typedef enum
{
    EDC_MEMO_KIND_CURATE = 0,
    EDC_MEMO_KIND_COMPACT,
    EDC_MEMO_KIND_EXTRACT,
    EDC_MEMO_KIND_EXTRACT_SUMMARY,
} edc_memo_kind;
extern const char *edc_task_memo_kind_name(edc_memo_kind kind);
extern edc_memo_kind edc_task_classify_memo_kind(const char *name);

extern bool edc_task_is_memory_sink(const struct edc_task *task);

typedef enum
{
    TASK_SIGTERM,
    TASK_SIGKILL,
} edc_task_signal;

struct edc_task_dep
{
    struct edc_task *source;
    struct edc_task *target;
    edc_task_dep_type type;
    bool completed;
    bool cancelled;
    bool injected;
    struct edc_task_dep *next;
};

typedef enum
{
    TOOL_CALL_PENDING = 0,
    TOOL_CALL_EXECUTING = 1,
} edc_tool_call_status;

struct edc_tool_call_record
{
    sds call_id;
    sds name;
    cJSON *args;
    edc_tool_call_status status;
    struct edc_tool_call_record *next;
};

static inline const char *edc_id_str(int64_t id)
{
    static char bufs[4][24];
    static int next;
    char *b = bufs[next];
    next = (next + 1) % 4;
    if (id > 0)
        snprintf(b, sizeof(bufs[0]), "%" PRId64, id);
    else
        snprintf(b, sizeof(bufs[0]), "(none)");
    return b;
}

struct edc_task
{
    int64_t task_id;
    int64_t group_id;
    int64_t session_id;

    char *description;
    sds raw_input;
    edc_task_step step;
    edc_task_life life;

    edc_sink sink;

    int is_group_leader;
    bool is_background;

    bool tool_only;

    edc_memo_kind memo_kind;

    struct edc_task_group *group;

    EdcQueue turns;
    struct edc_turn *active_turn;

    void *current_request_id;
    int cancelled_request;

    int llm_rounds;

    bool net_retried;

    int64_t tokens_prompt;
    int64_t tokens_completion;
    int64_t tokens_total;
    int64_t tokens_cached;

    int64_t last_total_tokens;

    uint32_t last_fold_epoch;
    int last_hist_len;
    int last_turn_len;

    uint64_t memo_seen_seq;
    uint64_t last_prefix_tokens;

    bool memo_baseline_done;

    bool memo_notice_catalogue;

    uint64_t memo_notice_seq;

    edc_channel_type channel_type;

    cJSON *todos;

    int todo_sync_gap;

    struct edc_task *forked_from;
    uint32_t fork_point_completion_seq;
    int64_t cache_lineage_group_id; /* fork 时继承父 group_id，供 OpenAI prompt_cache_key 复用前缀缓存 */

    struct edc_task_dep *deps;
    struct edc_task_dep *dependents;
    size_t deps_total;
    size_t deps_completed;
    sds output;

    uint32_t completion_seq;
    int has_deferred_vars;

    edc_task_end end;
    char *blocked_by;
    edc_task_end blocked_end;

    edc_task_fail fail;

    struct edc_tool_call_record *tool_calls;

    sds redirect_stdout;
    sds redirect_stderr;
    bool redirect_append;
    bool redirect_stderr_append;

    struct edc_task_group *sink_group;
    int64_t fold_cut_task_id;
    uint32_t fold_cut_turn;
    uint32_t fold_cut_prefix;
    struct edc_fold_files *fold_files;

    int64_t memo_cut_task_id;
    uint32_t memo_cut_turn;
    uint32_t memo_cut_prefix;

    struct edc_task_move_report *moved_report;

    struct edc_task *group_next;
    struct edc_task *prev, *next;
};

extern struct edc_task *edc_task_new(int64_t task_id, int64_t session_id, int64_t group_id,
                                     const char *desc, edc_channel_type channel_type);
struct edc_payload;
extern void edc_task_set_user_origin(struct edc_task *task, const char *mid, const struct edc_payload *payload);

extern cJSON *edc_task_find_user_payload(struct edc_task *task, const char *mid);

extern cJSON *edc_task_user_payload(struct edc_task *task);

extern struct edc_task *edc_task_fork(struct edc_task *parent, int64_t task_id, const char *desc,
                                      uint32_t fork_point_completion_seq, edc_channel_type channel_type);
extern void edc_task_free(struct edc_task *task);

extern struct edc_turn *edc_task_snapshot_turns(struct edc_task *task, int64_t dst_session_id,
                                                int64_t dst_group_id, int64_t dst_task_id,
                                                int dst_turn_ord);

extern bool edc_task_await_exec(struct edc_task *task);
extern bool edc_task_await_tools(struct edc_task *task);
extern bool edc_task_mark_ready(struct edc_task *task);
extern bool edc_task_mark_waiting_deps(struct edc_task *task);
extern bool edc_task_mark_completed(struct edc_task *task);
extern bool edc_task_mark_failed(struct edc_task *task);
extern bool edc_task_mark_cancelled(struct edc_task *task);
extern bool edc_task_mark_skipped(struct edc_task *task);
extern bool edc_task_mark_blocked(struct edc_task *task, edc_task_life life, const struct edc_task *source);

extern bool edc_task_mark_interrupted(struct edc_task *task);

extern bool edc_task_move(struct edc_task *task, edc_task_step step, edc_task_life life);
extern void edc_task_force_move(struct edc_task *task, edc_task_step step, edc_task_life life);

static inline bool edc_task_is_alive(const struct edc_task *task)
{
    return task && task->life == EDC_LIFE_ALIVE;
}
static inline bool edc_task_is_ready(const struct edc_task *task)
{
    return task && task->life == EDC_LIFE_ALIVE && task->step == EDC_TASKSTEP_READY;
}
static inline bool edc_task_awaits_deps(const struct edc_task *task)
{
    return task && task->life == EDC_LIFE_ALIVE && task->step == EDC_TASKSTEP_AWAIT_DEPS;
}
static inline bool edc_task_is_completed(const struct edc_task *task)
{
    return task && task->life == EDC_LIFE_COMPLETED;
}
static inline bool edc_task_is_cancelled(const struct edc_task *task)
{
    return task && task->life == EDC_LIFE_CANCELLED;
}
static inline bool edc_task_has_failed(const struct edc_task *task)
{
    return task && task->life == EDC_LIFE_ERROR;
}
static inline bool edc_task_is_interrupted(const struct edc_task *task)
{
    return task && task->life == EDC_LIFE_INTERRUPTED;
}
static inline bool edc_task_is_finished(const struct edc_task *task)
{
    return edc_task_is_completed(task) || edc_task_is_cancelled(task) || edc_task_has_failed(task) ||
           edc_task_is_interrupted(task);
}
static inline bool edc_task_awaits_exec(const struct edc_task *task)
{
    return task && task->life == EDC_LIFE_ALIVE && task->step == EDC_TASKSTEP_AWAIT_EXEC;
}
static inline bool edc_task_awaits_tools(const struct edc_task *task)
{
    return task && task->life == EDC_LIFE_ALIVE && task->step == EDC_TASKSTEP_AWAIT_TOOLS;
}
static inline bool edc_task_is_parked(const struct edc_task *task)
{
    return edc_task_is_ready(task) || edc_task_awaits_deps(task);
}
static inline bool edc_task_is_resumable(const struct edc_task *task)
{
    return task && task->end != EDC_END_SKIPPED &&
           (task->life == EDC_LIFE_INTERRUPTED || task->life == EDC_LIFE_ERROR ||
            task->life == EDC_LIFE_CANCELLED);
}

extern const char *edc_task_state_str(const struct edc_task *task);

#define EDC_TODO_SYNC_REMIND_GAP 10

extern void edc_task_note_todo_sync(struct edc_task *task);

extern bool edc_task_llm_request_poke(struct edc_task *task);

extern void edc_task_add_usage(struct edc_task *task, int64_t prompt_tokens, int64_t completion_tokens,
                               int64_t total_tokens, int64_t cached_tokens);

extern void edc_task_add_turn(struct edc_task *task, struct edc_turn *turn);
extern void edc_task_commit_active_turn(struct edc_task *task);

extern size_t edc_task_message_count(const struct edc_task *task);

extern sds edc_task_user_input(const struct edc_task *task, const cJSON *session_messages);

extern bool edc_task_add_dependency(struct edc_task *target, struct edc_task *source, edc_task_dep_type type);
extern void edc_task_on_dep_completed(struct edc_task *target, struct edc_task *source);
extern bool edc_task_has_unresolved_deps(const struct edc_task *task);
extern bool edc_task_depends_on(const struct edc_task *target, const struct edc_task *source);

extern bool edc_task_drop_dep(struct edc_task *target, struct edc_task *source);
extern int edc_task_rebind_fold_holds(struct edc_task *old, struct edc_task *fresh);
extern void edc_group_fold_release_holds(struct edc_task *fold);
extern void edc_task_on_dep_cancelled(struct edc_task *target, struct edc_task *source);
extern void edc_task_on_dep_failed(struct edc_task *target, struct edc_task *source);
extern void edc_task_notify_dependents(struct edc_task *task);

extern bool edc_task_is_running(const struct edc_task *task);

extern void edc_task_send_signal(struct edc_task *task, edc_task_signal sig);

typedef enum
{
    EDC_MOVE_CASCADED,
    EDC_MOVE_RELEASED,
    EDC_MOVE_UNBLOCKED,
} edc_task_move_kind;

struct edc_task_move_report
{
    struct edc_task *task;
    edc_task_move_kind kind;
    sds notice;
    struct edc_task_move_report *next;
};

extern void edc_task_drain_moves(struct edc_task *task,
                                 void (*cb)(void *ctx, struct edc_task *moved, edc_task_move_kind kind,
                                            const char *notice),
                                 void *ctx);

extern struct edc_tool_call_record *edc_task_tool_call_add(struct edc_task *task, const char *call_id, const char *name,
                                                           cJSON *args);
extern struct edc_tool_call_record *edc_task_tool_call_find(struct edc_task *task, const char *call_id);
extern struct edc_tool_call_record *edc_task_tool_call_mark_executing(struct edc_task *task, const char *call_id);
extern bool edc_task_tool_call_remove(struct edc_task *task, const char *call_id);
extern void edc_task_tool_calls_clear(struct edc_task *task);
extern bool edc_task_has_pending_tool_calls(const struct edc_task *task);

extern const char *edc_task_interrupted_tool_note(void);

extern void edc_task_repair_dangling_tool_calls(struct edc_task *task);

extern bool edc_task_recover_unanswered_tool_turn(struct edc_task *task);

extern void edc_task_set_output(struct edc_task *task, sds output);
extern sds edc_task_get_output(struct edc_task *task);

extern void edc_task_set_completion_seq(struct edc_task *task, uint32_t seq);

extern struct edc_session *edc_task_session(const struct edc_task *task);

extern void edc_task_flush_redirects(struct edc_task *task);

extern bool edc_task_is_foldable(struct edc_task *task);
extern size_t edc_task_turn_msg_count(struct edc_task *task);
extern size_t edc_task_unfolded_msg_count(struct edc_task *task);
extern bool edc_task_has_folded_turns(struct edc_task *task);

extern cJSON *edc_task_get_context_messages(struct edc_task *task, struct edc_config *config);

#endif
