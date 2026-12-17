#ifndef __BC_CHANNEL_ACTOR_H__
#define __BC_CHANNEL_ACTOR_H__

#include "cJSON.h"
#include "edc_actor.h"
#include "edc_config.h"
#include "sds.h"
#include <stdint.h>

/* There is one adapter (the TUI's path through edc_app_channel_adapter_init), so the actor
 * holds a single send callback and no handler registry. edc_channel_type has one value and
 * is still written to disk as format compatibility, not as "other channels exist". */

struct edc_payload; /* folded paste blocks: placeholder -> real bytes (common/edc_payload.h) */

struct edc_channel_message
{
    sds content;
    sds header;     /* optional short description shown above content (command / tool name) */
    sds task_id;    /* NULL when the sender is not a task (user input, snapshot) */
    sds session_id; /* NULL when the sender is not a task; lets the frontend route a
                     * background session's output into that session's own transcript */
    /* A fired scheduled job carries the group it was created in (>0). The scheduler
     * pins the resulting task to that group in |session_id|, falling back to the active
     * foreground group when the session/group no longer exists. 0 = ordinary input. */
    int64_t place_group_id;
    /* A fired scheduler job (timer tick or `/jobs run`). Its task must run in the
     * background: it never steals the session's foreground group/active task. Distinct
     * from place_group_id -- an old/API-created job may have no pin yet still be a job. */
    bool scheduled_job;
    edc_channel_type type;
    edc_channel_message_type message_type;
    edc_render_pref_t render_pref; /* declared by the sender; 0 = PLAIN */
    sds highlight_lang;            /* language tag for tool/code output; NULL when none */
    /* The label to give a task created from this message when it must differ from the
     * content (a template path sets the typed line while the content is the expanded body).
     * NULL = derive the label from the content. */
    sds task_desc;
    /* The user input's own id, on USER messages only. Opaque to the kernel. */
    sds mid;
    /* The sender's folded paste blocks (user input only). |content| is already EXPANDED:
     * this rides along as provenance and is stored on the task's user message. NULL when
     * nothing was folded, which is the ordinary case. Owned by this message. */
    struct edc_payload *payload;
    bool interface_feedback; /* authored by the interface, not a task: shown on the current tab */
    bool from_active_task;   /* declaration only: the kernel drops nothing on it; the frontend
                              * shows the active task's output and stays silent for the rest */
};

typedef struct
{
    edc_actor_t *actor;
    edc_actor_t *observer;
    struct
    {
        void *instance;
        void (*on_actor_message_send_fn)(void *instance, struct edc_channel_message *msg);
    } adapter;
} edc_channel_actor_state_t;

extern edc_actor_t *edc_channel_actor_new(void);
extern void edc_channel_actor_free(edc_actor_t *actor);
extern void edc_channel_actor_set_observer(edc_actor_t *actor, edc_actor_t *observer);

/* Receive BC_ACTOR_MSG_CHANNEL_SEND: the messages to show. */
extern void edc_channel_adapter_init(struct edc_actor *channel_actor, void *instance,
                                     void (*on_actor_message_send_fn)(void *, struct edc_channel_message *));

/* Where one message goes. The four travel together everywhere, so they travel as a name. */
struct edc_reply_to
{
    struct edc_actor *channel_actor; /* whom to deliver to */
    struct edc_actor *actor;         /* in whose name (task output = the scheduler actor) */
    edc_channel_message_type type;   /* routing key */
    const char *session_id;          /* NOT owned; copied into the message */
};

/* Ownership of |content| goes to the message, on success and failure alike. */
extern void edc_channel_publish(struct edc_reply_to to, const char *session_id, sds content);
extern void edc_channel_publish_keyed(struct edc_reply_to to, const char *header, sds content);

/* "the active session became X", after a successful /session switch|new. */
extern void edc_channel_notify_active_session(struct edc_actor *channel_actor, const char *session_id);

/* "the open-tab set changed" (open/close/remove/rename), v23. The reason string is "sessions";
 * the frontend refreshes its tab strip without touching the chat. */
extern void edc_channel_notify_sessions_changed(struct edc_actor *channel_actor, const char *session_id);

/* publish = ready-made content; send_task_reply = one round of a task's output;
 * send_task_tool_message = a task's tool output with a header. The latter two fill
 * task_id / session_id / from_active_task / render_pref, because that is the message shape.
 * |content| ownership goes to the message, taken here on the failure path. */
struct edc_task; /* fwd: appears only as a pointer */
extern void edc_channel_send_task_reply(struct edc_reply_to to, struct edc_task *task, const char *content,
                                        void *request_id);
extern void edc_channel_send_task_tool_message(struct edc_reply_to to, struct edc_task *task, const char *header,
                                               const char *content, edc_render_pref_t render_pref,
                                               const char *highlight_lang, void *request_id);

/* Installs the outbound ports onto the scheduler at assembly time. */
struct edc_scheduler; /* fwd */
extern void edc_channel_actor_bind_scheduler(edc_actor_t *actor, struct edc_scheduler *sched);

extern void edc_channel_message_free(struct edc_channel_message *msg);
extern struct edc_channel_message *edc_channel_message_new(edc_channel_type type, edc_channel_message_type message_type,
                                                           sds content);

/* Translation between the channel's vocabulary and struct edc_sched_input, which is why it
 * lives here (adapter layer -> core).
 *
 * edc_channel_input_new TAKES OWNERSHIP of |msg|, so it serves directly as the actor msg's
 * data_free_fn:
 *   edc_actor_msg_new(..., edc_channel_input_new(msg), (edc_actor_data_free_fn)edc_channel_input_free) */
struct edc_sched_input;
extern struct edc_sched_input *edc_channel_input_new(struct edc_channel_message *msg);
extern void edc_channel_input_free(struct edc_sched_input *input);

#endif
