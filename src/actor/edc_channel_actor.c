#include "edc_channel_actor.h"
#include "edc_chat_bubble_line.h"
#include "edc_state_store.h"

#include "edc_payload.h"
#include "edc_actor.h"
#include "edc_compat.h"
#include "edc_config.h"
#include "edc_scheduler.h"
#include "edc_session.h"
#include "edc_task.h"
#include "edc_task_group.h"
#include "log.h"
#include "sds.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

/* Registered by edc_channel_actor_bind_scheduler. Cleared in edc_channel_actor_free, so no
 * dangling pointer is left after release. */
static edc_actor_t *g_channel = NULL;

struct edc_sched_input *edc_channel_input_new(struct edc_channel_message *msg)
{
    if (!msg)
        return NULL;
    struct edc_sched_input *input = calloc(1, sizeof(*input));
    if (!input)
    {
        edc_channel_message_free(msg);
        return NULL;
    }
    input->session_id = msg->session_id;
    input->content = msg->content;
    input->type = msg->type;
    input->origin = msg;
    input->place_group_id = msg->place_group_id;
    input->scheduled_job = msg->scheduled_job;
    return input;
}

void edc_channel_input_free(struct edc_sched_input *input)
{
    if (!input)
        return;
    struct edc_channel_message *msg = input->origin;
    free(input);
    if (msg)
        edc_channel_message_free(msg);
}

static bool chat_bubble_kind(edc_channel_message_type type, const char **kind)
{
    switch (type)
    {
    case EDC_CHANNEL_MESSAGE_USER_TYPE:     *kind = "user";    return true;
    case EDC_CHANNEL_MESSAGE_TOOL_TYPE:     *kind = "tool";    return true;
    case EDC_CHANNEL_MESSAGE_THOUGHT_TYPE:  *kind = "thought"; return true;
    case EDC_CHANNEL_MESSAGE_RESP_TYPE:     *kind = "reply";   return true;
    case EDC_CHANNEL_MESSAGE_SYS_TYPE:      *kind = "sys";     return true;
    default:                                *kind = NULL;      return false;
    }
}

/* Persist BEFORE displaying, so a page load after a restart reproduces exactly what was
 * rendered. Silent-task output and todowrite echoes stay out of the durable log. */
static void chat_bubble_persist(struct edc_channel_message *msg)
{
    const char *kind = NULL;
    if (!msg || !chat_bubble_kind(msg->message_type, &kind))
        return;
    if (msg->task_id && !msg->from_active_task && !msg->interface_feedback)
        return;
    if (msg->message_type == EDC_CHANNEL_MESSAGE_TOOL_TYPE && msg->header &&
        strcmp(msg->header, "todowrite") == 0)
        return;
    if (!msg->session_id || !*msg->session_id)
    {
        log_warn("chat bubble of type %d has no session_id -- refusing to persist it", (int)msg->message_type);
        return;
    }
    struct edc_chat_bubble_fields fields = {
        .kind = kind,
        .render_pref = (int)msg->render_pref,
        .task_id = msg->task_id ? msg->task_id : "",
        .header = msg->header ? msg->header : "",
        .content = msg->content ? msg->content : "",
        .highlight_lang = msg->highlight_lang ? msg->highlight_lang : "",
    };
    int64_t seq = 0;
    if (!edc_chat_bubble_append(msg->session_id, &fields, &seq))
        log_warn("chat bubble append failed for session %s", msg->session_id);
}

/* One channel: CHANNEL_SEND goes straight to the adapter callback. */
static void edc_channel_actor_handle(edc_actor_t *actor, edc_actor_msg_t *msg)
{
    edc_channel_actor_state_t *state = actor->state;

    if (msg->type == BC_ACTOR_MSG_CHANNEL_SEND && state->adapter.on_actor_message_send_fn)
    {
        chat_bubble_persist((struct edc_channel_message *)msg->data);
        state->adapter.on_actor_message_send_fn(state->adapter.instance, msg->data);
    }

    edc_actor_msg_free(msg);
}

void edc_channel_adapter_init(edc_actor_t *channel_actor, void *instance,
                              void (*on_actor_message_send_fn)(void *, struct edc_channel_message *))
{
    edc_channel_actor_state_t *state = channel_actor->state;
    state->adapter.instance = instance;
    state->adapter.on_actor_message_send_fn = on_actor_message_send_fn;
}

struct edc_channel_message *edc_channel_message_new(edc_channel_type type, edc_channel_message_type message_type,
                                                    sds content)
{
    struct edc_channel_message *message = g_new0(struct edc_channel_message, 1);
    message->type = type;
    message->message_type = message_type;
    message->content = content;
    return message;
}

void edc_channel_message_free(struct edc_channel_message *msg)
{
    if (!msg)
        return;
    if (msg->header)
        sdsfree(msg->header);
    if (msg->highlight_lang)
        sdsfree(msg->highlight_lang);
    if (msg->task_id)
        sdsfree(msg->task_id);
    if (msg->session_id)
        sdsfree(msg->session_id);
    if (msg->payload)
        edc_payload_free(msg->payload);
    if (msg->mid)
        sdsfree(msg->mid);
    if (msg->task_desc)
        sdsfree(msg->task_desc);
    sdsfree(msg->content);
    free(msg);
}

edc_actor_t *edc_channel_actor_new(void)
{
    edc_channel_actor_state_t *state = calloc(1, sizeof(edc_channel_actor_state_t));

    state->observer = NULL;

    edc_actor_t *actor = edc_actor_new("edc_channel_actor", edc_channel_actor_handle, state);
    state->actor = actor;

    state->adapter.instance = NULL;
    state->adapter.on_actor_message_send_fn = NULL;
    return actor;
}

void edc_channel_actor_free(edc_actor_t *actor)
{
    edc_channel_actor_state_t *state = (edc_channel_actor_state_t *)actor->state;

    /* The port provider's registration slot: leave no dangling pointer behind. */
    if (g_channel == actor)
        g_channel = NULL;
    free(state);
    edc_actor_free(actor);
}

void edc_channel_actor_set_observer(edc_actor_t *actor, edc_actor_t *observer)
{
    edc_channel_actor_state_t *state = (edc_channel_actor_state_t *)actor->state;
    state->observer = observer;
}

/* The single send exit: publish and both send_task_* go through here, so
 * BC_ACTOR_MSG_CHANNEL_SEND appears exactly once. */
static void edc_channel_send_msg(struct edc_reply_to to, struct edc_channel_message *msg, void *request_id)
{
    edc_actor_send(to.channel_actor,
                   edc_actor_msg_new_sub_type(BC_ACTOR_MSG_CHANNEL_SEND, edc_channel_adapter, to.actor, request_id, msg,
                                              (edc_actor_data_free_fn)edc_channel_message_free));
}

void edc_channel_publish(struct edc_reply_to to, const char *session_id, sds content)
{
    if (!to.channel_actor)
    {
        if (content)
            sdsfree(content);
        return;
    }
    struct edc_channel_message *msg = edc_channel_message_new(edc_channel_adapter, to.type, content);
    if (session_id && *session_id)
        msg->session_id = sdsnew(session_id);

    edc_channel_send_msg(to, msg, NULL);
}

void edc_channel_send_task_reply(struct edc_reply_to to, struct edc_task *task, const char *content, void *request_id)
{
    if (!to.channel_actor || !task || !content)
        return;

    struct edc_session *own = (task->group && task->group->session) ? task->group->session : NULL;
    if (!own)
    {
        log_warn("dropping %s from task %s: no owning session", "reply", edc_id_str(task->task_id));
        return;
    }

    struct edc_channel_message *reply = edc_channel_message_new(task->channel_type, to.type, sdsnew(content));
    if (task->task_id)
        reply->task_id = sdscatprintf(sdsempty(), "%" PRId64, task->task_id);
    reply->session_id = sdsnew(edc_id_str(own->session_id));
    reply->from_active_task = edc_session_get_active_task(own) == task;
    if (to.type == EDC_CHANNEL_MESSAGE_RESP_TYPE)
        reply->render_pref = EDC_RENDER_MARKDOWN;

    edc_channel_send_msg(to, reply, request_id);
}

void edc_channel_send_task_tool_message(struct edc_reply_to to, struct edc_task *task, const char *header,
                                        const char *content, edc_render_pref_t render_pref,
                                        const char *highlight_lang, void *request_id)
{
    if (!to.channel_actor || !task || !content)
        return;

    struct edc_channel_message *reply =
        edc_channel_message_new(task->channel_type, EDC_CHANNEL_MESSAGE_TOOL_TYPE, sdsnew(content));
    reply->render_pref = render_pref;
    if (task->task_id)
        reply->task_id = sdscatprintf(sdsempty(), "%" PRId64, task->task_id);
    {
        struct edc_session *own = (task->group && task->group->session) ? task->group->session : NULL;
        if (own && own->session_id > 0)
            reply->session_id = sdsnew(edc_id_str(own->session_id));
        reply->from_active_task = own && edc_session_get_active_task(own) == task;
    }
    if (header && *header)
        reply->header = sdsnew(header);
    if (highlight_lang && *highlight_lang)
        reply->highlight_lang = sdsnew(highlight_lang);

    edc_channel_send_msg(to, reply, request_id);
}

static void edc_channel_trace_active_session(const char *session_id)
{
    const char *path = getenv("EDGECLAW_SNAPSHOT_TRACE");
    if (!path || !*path)
        return;
    FILE *f = fopen(path, "a");
    if (!f)
        return;
    fprintf(f, "notify reason=active session=%s\n", session_id ? session_id : "?");
    fclose(f);
}

void edc_channel_notify_active_session(struct edc_actor *channel_actor, const char *session_id)
{
    edc_channel_trace_active_session(session_id);
    struct edc_reply_to to = {.channel_actor = channel_actor, .actor = channel_actor,
                              .type = EDC_CHANNEL_MESSAGE_TASK_TREE_CHANGED_TYPE,
                              .session_id = session_id};
    edc_channel_publish(to, session_id, sdsnew("active"));
}

void edc_channel_notify_sessions_changed(struct edc_actor *channel_actor, const char *session_id)
{
    /* v23: the tab strip (which sessions are open) changed without necessarily changing the
     * displayed one. Phase 4's dispatcher uses reason "sessions" to refresh the tab bar only. */
    struct edc_reply_to to = {.channel_actor = channel_actor, .actor = channel_actor,
                              .type = EDC_CHANNEL_MESSAGE_TASK_TREE_CHANGED_TYPE,
                              .session_id = session_id};
    const char *target = (session_id && *session_id) ? session_id : "sessions";
    edc_channel_publish(to, target, sdsnew("sessions"));
}

static struct edc_reply_to edc_channel_to(struct edc_scheduler *sched, edc_channel_message_type type)
{
    struct edc_reply_to to = {.channel_actor = g_channel, .actor = edc_scheduler_get_actor(sched),
                              .type = type, .session_id = NULL};
    return to;
}

void edc_channel_publish_keyed(struct edc_reply_to to, const char *header, sds content)
{
    if (!to.channel_actor)
    {
        if (content)
            sdsfree(content);
        return;
    }
    struct edc_channel_message *msg = edc_channel_message_new(edc_channel_adapter, to.type, content);
    if (header && *header)
        msg->header = sdsnew(header);
    edc_channel_send_msg(to, msg, NULL);
}

static void edc_channel_cb_send_reply(struct edc_scheduler *sched, struct edc_task *task, const char *content,
                                      edc_channel_message_type message_type, void *request_id)
{
    edc_channel_send_task_reply(edc_channel_to(sched, message_type), task, content, request_id);
}

static void edc_channel_cb_send_tool_message(struct edc_scheduler *sched, struct edc_task *task, const char *header,
                                             const char *content, edc_render_pref_t render_pref,
                                             const char *highlight_lang, void *request_id)
{
    edc_channel_send_task_tool_message(edc_channel_to(sched, EDC_CHANNEL_MESSAGE_TOOL_TYPE), task, header, content,
                                       render_pref, highlight_lang, request_id);
}

static void edc_channel_cb_snapshot_reply(struct edc_scheduler *sched, sds serialized)
{
    if (!serialized)
        return;
    edc_channel_publish(edc_channel_to(sched, EDC_CHANNEL_MESSAGE_TASK_SNAPSHOT_TYPE), NULL, serialized);
}

static void edc_channel_cb_snapshot_changed(struct edc_scheduler *sched, const char *session_id, const char *reason)
{
    edc_channel_publish(edc_channel_to(sched, EDC_CHANNEL_MESSAGE_TASK_TREE_CHANGED_TYPE), session_id,
                        sdsnew(reason ? reason : ""));
}

static void edc_channel_cb_message_payload(struct edc_scheduler *sched, const char *mid, sds payload)
{
    edc_channel_publish_keyed(edc_channel_to(sched, EDC_CHANNEL_MESSAGE_MESSAGE_PAYLOAD_TYPE), mid, payload);
}

static void edc_channel_cb_chat_bubble_page(struct edc_scheduler *sched, const char *session_id, sds payload)
{
    edc_channel_publish_keyed(edc_channel_to(sched, EDC_CHANNEL_MESSAGE_CHAT_BUBBLE_PAGE_TYPE), session_id,
                              payload);
}

static void edc_channel_cb_session_tabs(struct edc_scheduler *sched, sds payload)
{
    edc_channel_publish(edc_channel_to(sched, EDC_CHANNEL_MESSAGE_SESSION_TABS_TYPE), NULL, payload);
}

void edc_channel_actor_bind_scheduler(edc_actor_t *actor, struct edc_scheduler *sched)
{
    if (!actor || !sched)
        return;

    g_channel = actor;
    sched->send_reply = edc_channel_cb_send_reply;
    sched->send_tool_message = edc_channel_cb_send_tool_message;
    sched->snapshot_reply = edc_channel_cb_snapshot_reply;
    sched->snapshot_changed = edc_channel_cb_snapshot_changed;
    sched->message_payload_reply = edc_channel_cb_message_payload;
    sched->chat_bubble_page_reply = edc_channel_cb_chat_bubble_page;
    sched->session_tabs_reply = edc_channel_cb_session_tabs;
}
