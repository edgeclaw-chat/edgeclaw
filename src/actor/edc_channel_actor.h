#ifndef __BC_CHANNEL_ACTOR_H__
#define __BC_CHANNEL_ACTOR_H__

#include "cJSON.h"
#include "edc_actor.h"
#include "edc_config.h"
#include "sds.h"
#include <stdint.h>

struct edc_payload;

struct edc_channel_message
{
    sds content;
    sds header;
    sds task_id;
    sds session_id;
    int64_t place_group_id;
    bool scheduled_job;
    edc_channel_type type;
    edc_channel_message_type message_type;
    edc_render_pref_t render_pref;
    sds highlight_lang;
    sds task_desc;
    sds mid;
    struct edc_payload *payload;
    bool interface_feedback;
    bool from_active_task;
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

extern void edc_channel_adapter_init(struct edc_actor *channel_actor, void *instance,
                                     void (*on_actor_message_send_fn)(void *, struct edc_channel_message *));

struct edc_reply_to
{
    struct edc_actor *channel_actor;
    struct edc_actor *actor;
    edc_channel_message_type type;   /* routing key */
    const char *session_id;
};

extern void edc_channel_publish(struct edc_reply_to to, const char *session_id, sds content);
extern void edc_channel_publish_keyed(struct edc_reply_to to, const char *header, sds content);

extern void edc_channel_notify_active_session(struct edc_actor *channel_actor, const char *session_id);

extern void edc_channel_notify_sessions_changed(struct edc_actor *channel_actor, const char *session_id);

struct edc_task;
extern void edc_channel_send_task_reply(struct edc_reply_to to, struct edc_task *task, const char *content,
                                        void *request_id);
extern void edc_channel_send_task_tool_message(struct edc_reply_to to, struct edc_task *task, const char *header,
                                               const char *content, edc_render_pref_t render_pref,
                                               const char *highlight_lang, void *request_id);

struct edc_scheduler; /* fwd */
extern void edc_channel_actor_bind_scheduler(edc_actor_t *actor, struct edc_scheduler *sched);

extern void edc_channel_message_free(struct edc_channel_message *msg);
extern struct edc_channel_message *edc_channel_message_new(edc_channel_type type, edc_channel_message_type message_type,
                                                           sds content);

struct edc_sched_input;
extern struct edc_sched_input *edc_channel_input_new(struct edc_channel_message *msg);
extern void edc_channel_input_free(struct edc_sched_input *input);

#endif
