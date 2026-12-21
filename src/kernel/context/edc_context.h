#ifndef __BC_CONTEXT_H__
#define __BC_CONTEXT_H__

#include "edc_config.h"
#include "sds.h"
#include <stdint.h>
#include <cJSON.h>

struct edc_task;
struct edc_task_group;

extern sds edc_context_build_system_prompt(struct edc_config *conf, const char *workdir);

typedef sds (*EdcToolSectionFn)(void *ctx);
extern void edc_context_set_tool_section_provider(EdcToolSectionFn fn, void *ctx);

extern cJSON *edc_context_make_todo_reminder(struct edc_task *task);

extern int edc_context_append_system_part(cJSON *msgs, struct edc_config *conf, struct edc_task_group *group,
                                          const char *workdir, sds *out_pristine);

extern sds edc_context_render_todo_body(cJSON *items, int *out_completed);
extern sds edc_context_render_todo_reminder(cJSON *items);

extern int64_t edc_context_group_ctx_tokens(struct edc_task_group *group, bool *out_estimated);

#endif
