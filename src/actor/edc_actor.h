#ifndef __BC_ACTOR_H__
#define __BC_ACTOR_H__

#include "edc_containers.h"
#include "sds.h"
#include <stdbool.h>
#include <stddef.h>
#include <uv.h>

#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))

typedef struct edc_actor edc_actor_t;
typedef struct edc_actor_msg edc_actor_msg_t;

typedef enum
{
    BC_ACTOR_MSG_START = 0,
    BC_ACTOR_MSG_USER_INPUT,
    BC_ACTOR_MSG_LLM_REQUEST,
    BC_ACTOR_MSG_LLM_RESPONSE,
    BC_ACTOR_MSG_TOOL_REQUEST,
    BC_ACTOR_MSG_TOOL_RESPONSE,
    BC_ACTOR_MSG_CHANNEL_SEND,
    BC_ACTOR_MSG_CHANNEL_RECV,
    BC_ACTOR_MSG_TASK_SNAPSHOT,
    BC_ACTOR_MSG_MESSAGE_PAYLOAD, /* TUI asks for a user message's folded-paste payload by its mid
                                   * (data = the mid); the store is touched only by this thread */
    BC_ACTOR_MSG_TOOL_EMIT,
    BC_ACTOR_MSG_TOOL_STARTED,    /* toolbox -> scheduler: the tool really started (data = strdup(call_id)),
                                   * so the resume ledger can tell PENDING from EXECUTING */
    BC_ACTOR_MSG_LLM_SET_CONFIG,  /* app -> llm_actor: update api_url/model/key (data = conf_update *) */
    BC_ACTOR_MSG_SERVICE_PUMP,    /* timer -> scheduler: a service is due (data = NULL); deferred so the
                                   * timer callback never mutates state itself */
    BC_ACTOR_MSG_CHAT_BUBBLE_PAGE, /* TUI asks for one page of its chat log (data = JSON {session_id,
                                   * before_seq, limit}); answered as CHAT_BUBBLE_PAGE. The store
                                   * lives on this thread, so the UI never reads it. */
    BC_ACTOR_MSG_SESSION_TABS,     /* TUI asks for the open-session tab list; answered as
                                   * SESSION_TABS. Read on this thread (store invariant). */
    BC_ACTOR_MSG_APP_OP,    /* app-level deferred operation that must run on the runner thread
                             * (e.g. upgrade run start/stop: libuv handles must be created on
                             * the thread that owns the loop). data = opaque app op, freed by
                             * the port installed on the scheduler. */
} edc_actor_msg_type_t;

typedef void (*edc_actor_data_free_fn)(void *);

struct edc_actor_msg
{
    edc_actor_msg_type_t type;
    int sub_type;
    edc_actor_t *from;
    void *request_id;
    void *data;
    edc_actor_data_free_fn data_free_fn;
};

typedef void (*edc_actor_handler_t)(edc_actor_t *actor, edc_actor_msg_t *msg);

struct edc_actor
{
    EdcQueue mailbox;
    uv_mutex_t mailbox_lock;
    uv_loop_t *loop;
    uv_async_t wakeup;
    edc_actor_handler_t handler;
    void *state;
    sds name;
};

typedef struct
{
    uv_thread_t thread;
    uv_loop_t loop;
    edc_actor_t **actors;
    int actor_count;
    int actor_capacity;
    /* Set by the CREATING thread once uv_thread_create succeeds, cleared by the join.
     * `running` cannot guard this: it is set inside the thread, so a runner stopped right
     * after start would look "not running", skip the join and free a live thread's state. */
    volatile int thread_started;
    volatile int running;
} edc_actor_runner_t;

edc_actor_runner_t *edc_actor_runner_new();
void edc_actor_runner_free(edc_actor_runner_t *runner);
void edc_actor_runner_start(edc_actor_runner_t *runner);
void edc_actor_runner_stop(edc_actor_runner_t *runner);
void edc_actor_runner_add(edc_actor_runner_t *runner, edc_actor_t *actor);
/* True when the calling thread IS the runner thread (the one driving runner->loop). Used by
 * callers that must do libuv handle init on the loop's owning thread: if already on it they
 * act directly, otherwise they defer through edc_actor_send to avoid a self-deadlock. */
bool edc_actor_runner_is_on_thread(const edc_actor_runner_t *runner);

edc_actor_t *edc_actor_new(const char *name, edc_actor_handler_t handler, void *state);
void edc_actor_free(edc_actor_t *actor);
void edc_actor_send(edc_actor_t *actor, edc_actor_msg_t *msg);
edc_actor_msg_t *edc_actor_msg_new(edc_actor_msg_type_t type, edc_actor_t *from, void *request_id, void *data,
                                   edc_actor_data_free_fn fn);
edc_actor_msg_t *edc_actor_msg_new_sub_type(edc_actor_msg_type_t type, int sub_type, edc_actor_t *from,
                                            void *request_id, void *data, edc_actor_data_free_fn fn);
void edc_actor_msg_free(edc_actor_msg_t *msg);

#endif
