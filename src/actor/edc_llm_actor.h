#include "sds.h"
#include "utarray.h"
#ifndef __BC_LLM_ACTOR_H__
#define __BC_LLM_ACTOR_H__
#include "edc_actor.h"
#include "edc_config.h"
#include "edc_containers.h"
#include "edc_error.h"
#include "edc_exec_io.h"
#include "edc_https_client.h"
#include <cJSON.h>
typedef struct
{
    struct llm_api_conf api_conf;
    struct edc_https_client *client;
} edc_llm_actor_state_t;

struct edc_llm_actor_req
{
    /* OWNED: the in-flight turn's messages still to be sent, from folded_prefix to the end.
     * NULL = nothing to append. */
    cJSON *turn_tail;
    cJSON *history;
    cJSON *tools;
    /* The provider's prefix-cache key (`prompt_cache_key`), set from the group id so one
     * conversation keeps one cache shard. NULL = the field is not sent. Freed with the request. */
    sds cache_key;
    bool history_owned; /* true = history needs cJSON_Delete */
    cJSON *tail_parts;  /* owned: ARRAY of role=system reminders appended after the turn, valid
                           for this call only -- [0] session-memory notice, [1] todo reminder */
    int max_tokens;     /* > 0 = the body carries "max_tokens" (only the fold's summary call
                           needs it, to fit the reserve); 0 = omit the field */
};


/* Payload for BC_ACTOR_MSG_LLM_SET_CONFIG. A NULL/empty field is left unchanged. Owned by
 * the message. */
struct edc_llm_api_conf_update
{
    sds api_url;
    sds model;
    sds api_key;
};
void edc_llm_api_conf_update_free(void *ptr);

extern edc_actor_t *edc_llm_actor_new(struct edc_config *config);
extern void edc_llm_actor_free(edc_actor_t *actor);
/* Release process-lifetime scratch owned by the wire builder (g_wire_dropped). Idempotent;
 * called by edc_llm_actor_free() and registered with atexit() so CLI/short-lived paths that
 * never build an actor still clean up. */
extern void edc_llm_actor_global_cleanup(void);
extern struct edc_llm_actor_req *edc_llm_actor_req_new(cJSON *msg_lst, cJSON *tools);
extern void edc_llm_actor_req_free(struct edc_llm_actor_req *req);
extern struct edc_llm_actor_resp *edc_llm_actor_resp_new();
extern void edc_llm_actor_resp_free(struct edc_llm_actor_resp *resp);

/* Whether a chat-completions message key may travel to the provider: everything else in a
 * stored message is ours and is dropped on the way out (see llm_add_wire_message). */
extern bool edc_llm_wire_key_is_standard(const char *key);

#endif
