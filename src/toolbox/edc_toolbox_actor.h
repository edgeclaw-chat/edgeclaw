#include "sds.h"
#ifndef __BC_LLM_TOOLBOX_ACTOR_H__
#define __BC_LLM_TOOLBOX_ACTOR_H__

#include "edc_actor.h"
#include "edc_toolbox.h"

typedef struct
{
    struct edc_toolbox *toolbox;
    struct edc_toolbox_call_ctx **inflight;
    size_t inflight_count;
    size_t inflight_cap;
} edc_toolbox_actor_state_t;

struct edc_task; /* fwd */

extern edc_actor_t *edc_toolbox_actor_new(struct edc_toolbox *toolbox);
extern void edc_toolbox_actor_free(edc_actor_t *actor);
extern struct edc_toolbox_actor_req *edc_toolbox_actor_req_new(sds name, cJSON *args, sds call_id,
                                                               edc_channel_type call_from_type, struct edc_task *task);
extern void edc_toolbox_actor_req_free(struct edc_toolbox_actor_req *req);

struct edc_scheduler; /* fwd */
extern void edc_toolbox_actor_dispatch(edc_actor_t *actor, struct edc_scheduler *sched, struct edc_task *task,
                                       void *llm_resp, void *request_id);
extern int edc_toolbox_actor_redispatch(edc_actor_t *actor, struct edc_scheduler *sched, struct edc_task *task,
                                        void *request_id);

extern void edc_toolbox_actor_bind_scheduler(edc_actor_t *actor, struct edc_scheduler *sched);
#endif
