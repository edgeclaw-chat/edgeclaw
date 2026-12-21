#ifndef __EDC_LLM_REQUEST_H__
#define __EDC_LLM_REQUEST_H__

#include "edc_actor.h" /* edc_actor_t */
#include <cJSON.h>

struct edc_scheduler;
struct edc_task;

extern void edc_llm_request_send(struct edc_scheduler *sched, struct edc_task *task, cJSON *tool_schemas,
                                 cJSON *memory_schemas, edc_actor_t *llm_actor, void *request_id);

struct edc_scheduler; /* fwd */
struct edc_task;
extern void edc_llm_request_bind_scheduler(struct edc_scheduler *sched, edc_actor_t *llm_actor,
                                           cJSON *tool_schemas, cJSON *memory_schemas);

extern void edc_llm_request_unbind(void);

typedef cJSON *(*EdcGroupToolsFn)(void *ctx, struct edc_task *task);
extern void edc_llm_request_bind_group_tools(EdcGroupToolsFn fn, void *ctx);

#endif
