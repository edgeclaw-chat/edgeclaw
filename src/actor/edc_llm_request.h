#ifndef __EDC_LLM_REQUEST_H__
#define __EDC_LLM_REQUEST_H__

#include "edc_actor.h" /* edc_actor_t */
#include <cJSON.h>

struct edc_scheduler;
struct edc_task;

/* Which array a request carries is decided by the task's sink: tool_schemas for a normal
 * task, memory_schemas for SINK_SESSION_MEMORY (curation), neither for SINK_GROUP_MEMORY
 * (fold). Both arrays are read-only here and owned by the toolbox; |llm_actor| is owned by
 * the assembly root. */
extern void edc_llm_request_send(struct edc_scheduler *sched, struct edc_task *task, cJSON *tool_schemas,
                                 cJSON *memory_schemas, edc_actor_t *llm_actor, void *request_id);

/* All three values are read-only and live for the process; the arrays stay owned by the
 * toolbox. */
struct edc_scheduler; /* fwd */
struct edc_task;
extern void edc_llm_request_bind_scheduler(struct edc_scheduler *sched, edc_actor_t *llm_actor,
                                           cJSON *tool_schemas, cJSON *memory_schemas);

/* Teardown: drop the process-wide bindings while their owners are still alive. Without this,
 * a second edc_app in the same process can see dangling pointers in the gap between free and
 * rebind, and two concurrent apps silently share one provider set. */
extern void edc_llm_request_unbind(void);

/* The per-group declaration set: a normal reply must send the same `tools` bytes every turn
 * or the provider's cached prefix is lost. Returns an array owned by the group, NOT by the
 * request; NULL = fall back to the process-wide set. The resolver lives in the assembly root
 * because it needs the registry this package must not depend on. */
typedef cJSON *(*EdcGroupToolsFn)(void *ctx, struct edc_task *task);
extern void edc_llm_request_bind_group_tools(EdcGroupToolsFn fn, void *ctx);

#endif
