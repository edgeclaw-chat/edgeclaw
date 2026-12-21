#ifndef __BC_COMMANDS_H__
#define __BC_COMMANDS_H__

#include "edc_channel_actor.h"
#include "edc_config.h"
#include "edc_interp.h"
#include "edc_task_types.h"
#include "sds.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
struct edc_actor;
struct edc_channel_message;
struct edc_config;
struct edc_scheduler;
struct edc_session;
struct edc_session_manager;
struct edc_task;
struct edc_task_group;

#define EDC_COMMANDS_CHANNEL edc_channel_adapter

extern int edc_commands_table_names(const char **out, int cap);

extern bool edc_commands_handler(struct edc_config *cfg, struct edc_session_manager *sm, struct edc_scheduler *sched,
                                 struct edc_reply_to to, struct edc_channel_message *);

extern edc_in_kind edc_commands_input_kind(const struct edc_config *cfg, const char *text, sds *err);
extern void edc_commands_reply(struct edc_reply_to to, const char *text);

extern sds edc_commands_group_info_text(struct edc_session *session, struct edc_task_group *group,
                                        const struct edc_config *conf);

extern sds edc_commands_session_info_text(struct edc_session *session);

extern sds edc_commands_group_files_text(struct edc_task_group *group);

extern sds edc_commands_group_memo_text(struct edc_session *session, struct edc_task_group *group);

extern sds edc_commands_help_text(const char *arg);

extern sds edc_commands_resume_text(const struct edc_task *t, edc_task_end was, edc_task_fail was_fail);

extern size_t edc_commands_doc_count(void);
extern const char *edc_commands_doc_cmd(size_t index);
extern const char *edc_commands_doc_brief(size_t index);
extern size_t edc_commands_family_count(void);
extern const char *edc_commands_family_name(size_t index);
extern const char *edc_commands_family_brief(size_t index);

extern void edc_commands_send_history(struct edc_reply_to to, const char *payload);

extern sds edc_commands_task_receipt_text(const struct edc_task *task);

extern sds edc_commands_tasks_receipt_text(struct edc_task *const *tasks, size_t count);

extern void edc_commands_announce_task(struct edc_reply_to to, const struct edc_task *task);

struct edc_scheduler; /* fwd */
extern void edc_commands_bind_scheduler(struct edc_scheduler *sched);

typedef bool (*edc_commands_project_config_offer)(int64_t session_id, const char *workdir, void *ud);
extern void edc_commands_set_project_config_offer(edc_commands_project_config_offer fn, void *ud);

#endif
