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

struct edc_sched_input
{
    const char *session_id;
    const char *content;
    edc_channel_type type;
    void *origin;
    int64_t place_group_id;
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
typedef int (*edc_scheduler_redispatch_tools_fn)(struct edc_scheduler *sched, struct edc_task *task, void *request_id);
typedef void (*edc_scheduler_abort_tools_fn)(struct edc_scheduler *sched, void *request_id);
typedef bool (*edc_scheduler_command_fn)(struct edc_scheduler *sched, struct edc_actor *actor,
                                         const struct edc_sched_input *input);
typedef void (*edc_scheduler_snapshot_fn)(struct edc_scheduler *sched, sds serialized);
typedef void (*edc_scheduler_message_payload_fn)(struct edc_scheduler *sched, const char *mid, sds payload);
typedef void (*edc_scheduler_snapshot_changed_fn)(struct edc_scheduler *sched, const char *session_id,
                                                  const char *reason);
typedef void (*edc_scheduler_chat_bubble_page_fn)(struct edc_scheduler *sched, const char *session_id,
                                                  sds payload);
typedef void (*edc_scheduler_session_tabs_fn)(struct edc_scheduler *sched, sds payload);
typedef void (*edc_scheduler_app_op_fn)(struct edc_scheduler *sched, void *op);

struct edc_sched_dirty
{
    struct edc_session *session;
    const char *reason;
};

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

    struct edc_pending_dep *pending_deps;
    bool reconciling;

    edc_actor_t *self;

    struct edc_session_manager *sessions;
    bool sessions_owned;
    bool sessions_closed;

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

    const char *input_raw;

    struct edc_sched_dirty *dirty;
    size_t dirty_count;
    size_t dirty_cap;

    int64_t next_task_id;

    struct edc_service *services;
    uv_timer_t service_timer;
    bool service_timer_inited;

    void *ctx;
};

extern void edc_scheduler_add_pending_dep(struct edc_scheduler *sched, int64_t target_task_id,
                                          int64_t source_task_id, edc_task_dep_type type, bool completed,
                                          bool cancelled, bool injected);

extern bool edc_scheduler_task_has_unresolved_deps(struct edc_scheduler *sched, struct edc_task *task);

extern int64_t edc_scheduler_first_unresolved_dep(struct edc_scheduler *sched, struct edc_task *task);

extern const struct edc_pending_dep *edc_scheduler_next_pending_dep(const struct edc_scheduler *sched,
                                                                   int64_t task_id,
                                                                   const struct edc_pending_dep *prev);

extern int edc_scheduler_drop_pending_dep(struct edc_scheduler *sched, int64_t target_task_id,
                                          int64_t source_task_id);

extern struct edc_scheduler *edc_scheduler_new(struct edc_config *config);
extern void edc_scheduler_free(struct edc_scheduler *sched);

extern bool edc_scheduler_open(struct edc_scheduler *sched);

extern void edc_scheduler_services_start(struct edc_scheduler *sched);

#define EDC_TASK_REAP_KEEP 50
extern int edc_scheduler_reap_system_tasks(struct edc_scheduler *sched);

extern bool edc_scheduler_close(struct edc_scheduler *sched);

extern edc_actor_t *edc_scheduler_get_actor(struct edc_scheduler *sched);

extern char *edc_scheduler_gen_task_id(struct edc_scheduler *sched);

extern char *edc_scheduler_task_history_json(struct edc_scheduler *sched, struct edc_session *session,
                                             int64_t group_id, int64_t task_id);

extern struct edc_task *edc_scheduler_task_new(struct edc_scheduler *sched, struct edc_session *session,
                                               const char *desc, edc_channel_type channel_type);

typedef enum
{
    EDC_TASK_PLACE_FOREGROUND,
    EDC_TASK_PLACE_GROUP,
    EDC_TASK_PLACE_NEW_GROUP,
    EDC_TASK_PLACE_SYSTEM,
} edc_task_place;

struct edc_task_spec
{
    const char *desc;
    edc_channel_type channel_type;

    const char *input;
    const struct edc_msg_part *parts;
    int nparts;

    edc_task_place place;
    int64_t group_id;
    bool take_foreground;
    bool background;
    edc_sink sink;

    struct edc_task **deps;
    size_t dep_count;
    struct edc_task *prev;
    edc_task_dep_type prev_type;

    const char *initial_tool_name;
    cJSON *initial_tool_args;
};

extern struct edc_task *edc_scheduler_task_create(struct edc_scheduler *sched, struct edc_session *session,
                                                  const struct edc_task_spec *spec);

extern bool edc_scheduler_task_adopt(struct edc_scheduler *sched, struct edc_session *session,
                                     struct edc_task *task, const struct edc_task_spec *spec);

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
