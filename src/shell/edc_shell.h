#ifndef __EDC_SHELL_H__
#define __EDC_SHELL_H__

#include "edc_ast.h"
#include "edc_channel_actor.h"
#include "edc_config.h"
#include "edc_task_types.h"
#include "edc_shell_vars.h"
#include "sds.h"
#include <stdbool.h>

struct edc_session;
struct edc_session_manager;
struct edc_scheduler;

struct edc_config;
struct edc_scheduler;
struct edc_session_manager;
struct edc_actor;
struct edc_channel_message;
struct edc_cmd_task_opts;
struct edc_msg_payload;
struct edc_task;
struct edc_task_group;

struct edc_task_group *edc_shell_resolve_named_group(struct edc_session_manager *sm, struct edc_scheduler *sched,
                                                     struct edc_session *session, const char *text);

bool edc_shell_execute(struct edc_session_manager *sm, struct edc_scheduler *sched, struct edc_reply_to to,
                       struct edc_channel_message *message);

bool edc_shell_spawn_plain_task(struct edc_session_manager *sm, struct edc_scheduler *sched, struct edc_reply_to to,
                                struct edc_channel_message *message, const struct edc_msg_payload *payload);

bool edc_shell_handle_builtin(struct edc_config *cfg, struct edc_session_manager *sm,
                              struct edc_reply_to to, const struct edc_ast_cmd *cmd);

sds edc_shell_whoami_text(struct edc_config *cfg, struct edc_session_manager *sm);

sds edc_shell_model_text(struct edc_config *cfg);

sds edc_shell_model_search_text(const char *query);

sds edc_shell_sandbox_text(struct edc_config *conf);

struct edc_prev_dep
{
    struct edc_task *task;
    edc_task_dep_type type;
};

struct edc_task *edc_shell_spawn_task(struct edc_session_manager *sm, struct edc_scheduler *sched,
                                      edc_channel_type channel_type, struct edc_session *session,
                                      struct edc_cmd_task_opts *opts,
                                      const struct edc_prev_dep *prev, struct edc_task_group *target_group,
                                      const char *reply_prefix, struct edc_task_group **out_group,
                                      sds redirect_stdout, bool redirect_append, sds redirect_stderr,
                                      sds *out_error);

sds edc_shell_collect_var_refs(struct edc_session_manager *sm, struct edc_scheduler *sched, const char *input,
                               sds **out_deps, int *out_dep_count,
                               sds *out_error);

#endif
