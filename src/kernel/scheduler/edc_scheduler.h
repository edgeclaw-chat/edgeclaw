#ifndef __BC_SCHEDULER_H__
#define __BC_SCHEDULER_H__

#include "edc_actor.h"
#include "edc_config.h"
#include "edc_executor.h"
#include "edc_msg_part.h"
#include "edc_task.h"
#include "edc_task_group.h"
#include "sds.h"
#include <stdbool.h>
#include <stdint.h>

struct edc_session;
struct edc_session_manager;
struct edc_config;
struct edc_service;

/* Core's own inbound vocabulary: the channel boundary translates a channel message into this,
 * so the scheduler never sees `struct edc_channel_message`. */
struct edc_sched_input
{
    const char *session_id; /* owning session label; NULL/empty = active session */
    const char *content;
    edc_channel_type type; /* today only adapter (TUI) */
    void *origin;          /* original channel message, passed to the command handler */
    /* A fired scheduled job pins the group it was created in: >0 = that group in the
     * session named by session_id. If that session or group is gone, the input falls
     * back to the active session's foreground group. 0 = ordinary input, no fallback
     * (an unknown explicit session label is still rejected, as before). */
    int64_t place_group_id;
    /* True for a fired scheduler job (timer tick or `/jobs run`). The task it creates
     * runs in the background -- no foreground take, no active-task switch -- regardless
     * of where it lands. Ordinary user input leaves this false. */
    bool scheduled_job;
};

struct edc_sched_task_entry;

struct edc_scheduler;

typedef void (*edc_scheduler_send_llm_fn)(struct edc_scheduler *sched, struct edc_task *task, void *request_id);
typedef void (*edc_scheduler_send_reply_fn)(struct edc_scheduler *sched, struct edc_task *task, const char *content,
                                            edc_channel_message_type message_type, void *request_id);
typedef void (*edc_scheduler_send_tool_fn)(struct edc_scheduler *sched, struct edc_task *task, const char *header,
                                           const char *content, edc_render_pref_t render_pref,
                                           const char *highlight_lang, void *request_id);
typedef void (*edc_scheduler_dispatch_tools_fn)(struct edc_scheduler *sched, struct edc_task *task, void *llm_resp,
                                                void *request_id);
/* redispatch replays the task's PENDING ledger; returns how many requests were posted. */
typedef int (*edc_scheduler_redispatch_tools_fn)(struct edc_scheduler *sched, struct edc_task *task, void *request_id);
/* Abort every tool still running for |request_id| (the task was cancelled). Provided by the
 * toolbox, which owns the in-flight calls: a cancelled `!cmd` has no timeout and would
 * otherwise run forever. */
typedef void (*edc_scheduler_abort_tools_fn)(struct edc_scheduler *sched, void *request_id);
typedef bool (*edc_scheduler_command_fn)(struct edc_scheduler *sched, struct edc_actor *actor,
                                         const struct edc_sched_input *input);
typedef void (*edc_scheduler_snapshot_fn)(struct edc_scheduler *sched, sds serialized);
/* |mid| names the user message, |payload| is its folded-paste map as JSON ("" = gone).
 * Never rendered as chat text. */
typedef void (*edc_scheduler_message_payload_fn)(struct edc_scheduler *sched, const char *mid, sds payload);
typedef void (*edc_scheduler_snapshot_changed_fn)(struct edc_scheduler *sched, const char *session_id,
                                                  const char *reason);
/* |payload| is the page JSON; the store is read here (scheduler thread) and the UI only
 * renders. */
typedef void (*edc_scheduler_chat_bubble_page_fn)(struct edc_scheduler *sched, const char *session_id,
                                                  sds payload);
/* |payload| is the open-session tab list as JSON; read here on the scheduler thread. */
typedef void (*edc_scheduler_session_tabs_fn)(struct edc_scheduler *sched, sds payload);
/* Runs an app-level deferred operation on the runner thread (msg->data owns the op and is
 * consumed/freed by the port). Installed by the composition root for operations that must
 * touch a libuv loop handle on its owning thread (e.g. upgrade start/stop). */
typedef void (*edc_scheduler_app_op_fn)(struct edc_scheduler *sched, void *op);

struct edc_sched_dirty
{
    struct edc_session *session;
    const char *reason;
};

/* A cross-session dependency edge read from disk whose source task was missing from the loaded
 * session's id_map. Kept by id so it cannot dangle. */
struct edc_pending_dep
{
    int64_t target_task_id;
    int64_t source_task_id;
    edc_task_dep_type type;
    bool completed;
    bool cancelled;
    bool injected;
    struct edc_pending_dep *next;
};

struct edc_scheduler
{
    struct edc_config *config;

    struct edc_executor executor;

    struct edc_sched_task_entry *task_hash;

    /* Unresolved cross-session edges, drained on load; one that cannot be resolved holds its
     * target (the resume gate). `reconciling` keeps the drain from re-entering through a lazy
     * session load. */
    struct edc_pending_dep *pending_deps;
    bool reconciling;

    edc_actor_t *self;

    /* Owned only when edc_scheduler_open() created it (`sessions_owned`); otherwise borrowed --
     * tests hang their own fixture here and free it themselves, so free must not touch it. */
    struct edc_session_manager *sessions;
    bool sessions_owned;
    bool sessions_closed; /* edc_scheduler_close() already ran (idempotence) */

    edc_scheduler_send_llm_fn send_llm;
    edc_scheduler_send_reply_fn send_reply;
    edc_scheduler_send_tool_fn send_tool_message;
    edc_scheduler_dispatch_tools_fn dispatch_tools;
    edc_scheduler_redispatch_tools_fn redispatch_tools;
    edc_scheduler_abort_tools_fn abort_tools;
    edc_scheduler_command_fn handle_command;
    edc_scheduler_snapshot_fn snapshot_reply;
    edc_scheduler_message_payload_fn message_payload_reply;
    edc_scheduler_chat_bubble_page_fn chat_bubble_page_reply;
    edc_scheduler_session_tabs_fn session_tabs_reply;
    edc_scheduler_snapshot_changed_fn snapshot_changed;
    edc_scheduler_app_op_fn app_op;

    const char *input_raw; /* raw text of the input being handled (not owned, valid during the message) */

    /* Sessions whose tree changed, deduped by pointer, flushed at message end. */
    struct edc_sched_dirty *dirty;
    size_t dirty_count;
    size_t dirty_cap;

    int64_t next_task_id;

    /* Named "silent checks" sharing ONE uv_timer, re-armed to the earliest next_due. The timer
     * is closed by the actor runner's shutdown walk, so nothing here is heap-owned. */
    struct edc_service *services;
    uv_timer_t service_timer;
    bool service_timer_inited;

    void *ctx; /* opaque: tests hang a fixture session here */
};

/* Records an unresolved cross-session edge, copied by id; drained by the reconcile pass. */
extern void edc_scheduler_add_pending_dep(struct edc_scheduler *sched, int64_t target_task_id,
                                          int64_t source_task_id, edc_task_dep_type type, bool completed,
                                          bool cancelled, bool injected);

/* True while |task| has an unresolved cross-session dep, i.e. it must not be resumed yet. */
extern bool edc_scheduler_task_has_unresolved_deps(struct edc_scheduler *sched, struct edc_task *task);

extern int64_t edc_scheduler_first_unresolved_dep(struct edc_scheduler *sched, struct edc_task *task);

/* Walk |task_id|'s pending edges: pass NULL to start, then the returned node as |prev|.
 * Read-only, for `/task dep`'s listing. */
extern const struct edc_pending_dep *edc_scheduler_next_pending_dep(const struct edc_scheduler *sched,
                                                                   int64_t task_id,
                                                                   const struct edc_pending_dep *prev);

/* Forget |target| -> |source| (all of |target|'s when |source| is NULL): the session is gone
 * for good. Returns how many were removed. */
extern int edc_scheduler_drop_pending_dep(struct edc_scheduler *sched, int64_t target_task_id,
                                          int64_t source_task_id);

extern struct edc_scheduler *edc_scheduler_new(struct edc_config *config);
extern void edc_scheduler_free(struct edc_scheduler *sched);

/* Creates the store and loads the active session; once, at assembly time. False when the store
 * cannot be created or read -- disk I/O can fail, so edc_scheduler_new stays infallible. */
extern bool edc_scheduler_open(struct edc_scheduler *sched);

/* Registers the built-in services and arms the shared timer; needs the actor's loop (after
 * edc_actor_runner_add). No-op when services are disabled. */
extern void edc_scheduler_services_start(struct edc_scheduler *sched);

/* Terminal system-task reaper. Drops the oldest finished system tasks from every loaded
 * session, keeping the newest K normal terminal tasks and the newest K error/interrupted
 * tasks (a separate bucket so diagnostic samples are not squeezed out by normal ones). A
 * finished task whose dependents are not all finished is kept, so a JOIN / FOLD_HOLD edge
 * can never be cut out from under a live consumer. Returns the number of tasks reaped.
 * Exposed for tests; the "system-task-reaper" service calls it on every 60s tick. */
#define EDC_TASK_REAP_KEEP 50
extern int edc_scheduler_reap_system_tasks(struct edc_scheduler *sched);

/* Persists every session, then drops the in-flight turns; frees nothing. The caller MUST have
 * stopped its writers first (the app: after edc_actor_runner_free) or the save races the actor
 * thread. Idempotent; false when no store is open. */
extern bool edc_scheduler_close(struct edc_scheduler *sched);

extern edc_actor_t *edc_scheduler_get_actor(struct edc_scheduler *sched);

extern char *edc_scheduler_gen_task_id(struct edc_scheduler *sched);

/* `task_id` selects one task, else `group_id` selects every member. Returns a malloc'd string
 * (caller frees) or NULL when not found. */
extern char *edc_scheduler_task_history_json(struct edc_scheduler *sched, struct edc_session *session,
                                             int64_t group_id, int64_t task_id);

/* The bare object: id, owner session, L2 watermark, raw input. NO group, NO turn -- placement
 * is edc_scheduler_task_create's job. */
extern struct edc_task *edc_scheduler_task_new(struct edc_scheduler *sched, struct edc_session *session,
                                               const char *desc, edc_channel_type channel_type);

/* Where a new task lands. */
typedef enum
{
    EDC_TASK_PLACE_FOREGROUND, /* the session's foreground group, created (led by this task) when there is none or it is finished/orphaned */
    EDC_TASK_PLACE_GROUP,      /* the group named by spec->group_id, created when absent */
    EDC_TASK_PLACE_NEW_GROUP,  /* a fresh group led by this task */
    EDC_TASK_PLACE_SYSTEM,     /* the session's system group (fold / curation), created when absent */
} edc_task_place;

struct edc_task_spec
{
    const char *desc;
    edc_channel_type channel_type;

    const char *input;
    /* Extra messages beside |input|, in order; BORROWED, the turn copies each. A list so a new
     * pass appends, and kept apart from |input| because {{…}} is expanded only in USER messages. */
    const struct edc_msg_part *parts;
    int nparts;

    edc_task_place place;
    int64_t group_id; /* EDC_TASK_PLACE_GROUP; 0 = no named group */
    bool take_foreground; /* move the foreground group and active pointer onto this task */
    /* `&` / `--bg`: runs alongside, not queued behind the holder. Distinct from !take_foreground --
     * a task in a background group does not take the front but still queues. */
    bool background;
    edc_sink sink; /* TASK_PLACE_SYSTEM: where this task's output goes */

    /* TASK_DEP_JOIN sources, already resolved (the id may name another session's task, so
     * resolving is the front-end's job). */
    struct edc_task **deps;
    size_t dep_count;
    /* The ';' / '|' source: only the shell can pass it (the pointer exists only in its AST walk). */
    struct edc_task *prev;
    edc_task_dep_type prev_type;

    /* Seeds a `tool_only` task: one PENDING call plus the matching assistant(tool_calls), no LLM
     * round ever. First user: `!cmd`. |initial_tool_args| is copied. */
    const char *initial_tool_name;
    cJSON *initial_tool_args;
};

/* The one entry a front-end uses: object -> edges -> group -> foreground -> turn. NULL when
 * there is no session or the group cannot be made. */
extern struct edc_task *edc_scheduler_task_create(struct edc_scheduler *sched, struct edc_session *session,
                                                  const struct edc_task_spec *spec);

/* Once the object exists: edges -> group -> foreground -> turn. `spec->desc` is not read, so a
 * different creator (fork, system) settles through this one. False = not placed, nothing undone. */
extern bool edc_scheduler_task_adopt(struct edc_scheduler *sched, struct edc_session *session,
                                     struct edc_task *task, const struct edc_task_spec *spec);

/* A system task at (READY, ALIVE) with no input: the caller attaches a turn, the scheduler
 * decides when it runs. NULL when there is no session. */
extern struct edc_task *edc_scheduler_spawn_system_task_as(struct edc_scheduler *sched, struct edc_session *session,
                                                           const char *desc, edc_sink sink);
extern struct edc_task *edc_scheduler_spawn_system_task(struct edc_scheduler *sched, struct edc_session *session,
                                                        const char *desc);

extern bool edc_scheduler_has_pending_system_task(struct edc_session *session);

extern struct edc_task *edc_scheduler_fold_group_now(struct edc_scheduler *sched, struct edc_session *session,
                                                     struct edc_task_group *group, const char *focus);

extern bool edc_scheduler_attach_input(struct edc_scheduler *sched, struct edc_task *task, const char *input);

extern struct edc_task_group *edc_scheduler_create_group(struct edc_scheduler *sched, struct edc_session *session,
                                                         struct edc_task *leader);
extern void edc_scheduler_add_group(struct edc_scheduler *sched, struct edc_session *session,
                                    struct edc_task_group *group);

extern struct edc_task *edc_scheduler_find_task(struct edc_scheduler *sched, void *request_id);
extern struct edc_task *edc_scheduler_find_task_by_id(struct edc_scheduler *sched, struct edc_session *session,
                                                      int64_t task_id);

extern struct edc_task *edc_scheduler_current_task(struct edc_session *session);

extern void edc_scheduler_set_foreground(struct edc_session *session, struct edc_task_group *group);
extern struct edc_task_group *edc_scheduler_get_foreground(struct edc_session *session);

extern const char *edc_scheduler_task_workdir(struct edc_task *task);

extern void edc_scheduler_register_task(struct edc_scheduler *sched, struct edc_task *task, void *request_id);
extern void edc_scheduler_unregister_task(struct edc_scheduler *sched, void *request_id);

extern void edc_scheduler_task_moved(struct edc_scheduler *sched, struct edc_task *task);

extern void edc_scheduler_apply_advance(struct edc_scheduler *sched, struct edc_task *task, void *req_id,
                                       const struct edc_advance_result *res);

extern void edc_scheduler_send_signal_to_task(struct edc_scheduler *sched, struct edc_session *session,
                                              int64_t task_id, edc_task_signal sig);
extern void edc_scheduler_send_signal_to_task_ptr(struct edc_scheduler *sched, struct edc_task *task,
                                                  edc_task_signal sig);
extern void edc_scheduler_send_signal_to_group(struct edc_scheduler *sched, struct edc_session *session,
                                               int64_t group_id, edc_task_signal sig);
extern void edc_scheduler_send_signal_to_session(struct edc_scheduler *sched, struct edc_session *session,
                                                 edc_task_signal sig, bool running_only);
extern void edc_scheduler_send_signal_to_all(struct edc_scheduler *sched, struct edc_session *session,
                                             edc_task_signal sig);

extern void edc_scheduler_resume_task(struct edc_scheduler *sched, struct edc_task *task);

extern void edc_scheduler_schedule(struct edc_scheduler *sched);

#endif
