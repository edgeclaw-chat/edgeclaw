#ifndef __BC_SESSION_H__
#define __BC_SESSION_H__

#include "edc_error.h"
#include "sds.h"
#include <stdint.h>
#include <cJSON.h>
#include <stdbool.h>

struct edc_config;
struct edc_session_memory;
struct edc_turn;

struct edc_timestamp_node
{
    sds ts;
    struct edc_timestamp_node *prev, *next;
};

struct edc_task;
struct edc_task_group;

struct edc_session
{
    int64_t session_id;
    char *name;
    uint64_t created_at;
    uint64_t last_active;

    struct edc_task_group *groups;
    struct edc_task *active_task;

    struct edc_task_group *foreground_group;

    bool state_loaded;

    bool state_quarantined;

    bool legacy_state_warned;

    struct edc_config *config;

    struct edc_session_memory *memo;

    sds history_dir;

    sds last_local_cmd;

    sds workdir;

    sds project_mcp_decision;

    uint32_t next_completion_seq;
};

extern struct edc_session *edc_session_new(struct edc_config *config, int64_t session_id, const char *name);

extern struct edc_session *edc_session_new_with_workdir(struct edc_config *config, int64_t session_id,
                                                        const char *name, const char *workdir);

extern sds edc_session_dir_name(int64_t session_id);

extern const char *edc_session_get_workdir(struct edc_session *session);

extern sds edc_session_resolve_workdir(const char *base, const char *workdir, EdcError **error);

extern bool edc_session_set_workdir(struct edc_session *session, const char *workdir, EdcError **error);

extern const char *edc_session_get_project_mcp_decision(const struct edc_session *session);
extern void edc_session_set_project_mcp_decision(struct edc_session *session, const char *json);

extern void edc_session_free(struct edc_session *session);

extern sds edc_session_status_text(struct edc_session *session, bool is_current, const char *foreground_group_id);

extern void edc_session_reset(struct edc_session *session);

extern const char *edc_session_get_name(struct edc_session *session);

extern size_t edc_session_get_message_count(struct edc_session *session);

extern void edc_session_add_group(struct edc_session *session, struct edc_task_group *group);
extern void edc_session_remove_group(struct edc_session *session, struct edc_task_group *group);
extern struct edc_task_group *edc_session_find_group(struct edc_session *session, int64_t group_id);

extern struct edc_task_group *edc_session_find_system_group(struct edc_session *session);

extern struct edc_task *edc_session_find_task(struct edc_session *session, int64_t task_id);

extern void edc_session_set_active_task(struct edc_session *session, struct edc_task *task);
extern struct edc_task *edc_session_get_active_task(struct edc_session *session);

struct edc_scheduler;

extern bool edc_session_save_state(struct edc_session *session, struct edc_scheduler *sched);

extern bool edc_session_save_state_tagged(struct edc_session *session, struct edc_scheduler *sched,
                                          const char *tag);

extern bool edc_session_load_state(struct edc_session *session, struct edc_scheduler *sched);

#endif
