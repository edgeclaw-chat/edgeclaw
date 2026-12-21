#include "edc_mcp_transport_internal.h"
#include "edc_compat.h"
#include "log.h"
#include "uv.h"
#include <stdlib.h>
#include <string.h>

struct reply_node
{
    struct edc_mcp_reply *reply;
    struct reply_node *next;
};

struct notify_node
{
    sds method;
    cJSON *params; /* owned copy */
    struct notify_node *next;
};

struct disconnect_node
{
    sds reason; /* owned copy */
    struct disconnect_node *next;
};

struct edc_mcp_transport
{
    uv_loop_t *loop;
    uv_async_t async;
    uv_mutex_t queue_lock;
    struct reply_node *replies;
    struct notify_node *notifies;
    struct disconnect_node *disconnects;
    bool closing;

    edc_mcp_reply_fn reply_fn;
    edc_mcp_notify_fn notify_fn;
    edc_mcp_disconnect_fn disconnect_fn;
    void *ctx;

    mcp_transport_send_fn send_fn;
    mcp_transport_cancel_fn cancel_fn;
    mcp_transport_close_fn close_fn;
    void *impl;
};

void edc_mcp_reply_free(struct edc_mcp_reply *r)
{
    if (!r)
        return;
    if (r->result)
        cJSON_Delete(r->result);
    if (r->error)
        sdsfree(r->error);
    free(r);
}

bool edc_mcp_transport_enqueue_reply(struct edc_mcp_transport *t, struct edc_mcp_reply *reply)
{
    if (!t || !reply)
        return false;
    uv_mutex_lock(&t->queue_lock);
    if (t->closing)
    {
        uv_mutex_unlock(&t->queue_lock);
        return false;
    }
    struct reply_node *node = calloc(1, sizeof(*node));
    if (!node)
    {
        uv_mutex_unlock(&t->queue_lock);
        return false;
    }
    node->reply = reply;
    node->next = t->replies;
    t->replies = node;
    uv_mutex_unlock(&t->queue_lock);
    uv_async_send(&t->async);
    return true;
}

bool edc_mcp_transport_enqueue_notify(struct edc_mcp_transport *t, const char *method, cJSON *params)
{
    if (!t || !method)
        return false;
    uv_mutex_lock(&t->queue_lock);
    if (t->closing)
    {
        uv_mutex_unlock(&t->queue_lock);
        return false;
    }
    struct notify_node *node = calloc(1, sizeof(*node));
    if (!node)
    {
        uv_mutex_unlock(&t->queue_lock);
        return false;
    }
    node->method = sdsnew(method);
    node->params = params ? cJSON_Duplicate(params, 1) : NULL;
    node->next = t->notifies;
    t->notifies = node;
    uv_mutex_unlock(&t->queue_lock);
    uv_async_send(&t->async);
    return true;
}

bool edc_mcp_transport_enqueue_disconnect(struct edc_mcp_transport *t, const char *reason)
{
    if (!t || !t->disconnect_fn)
        return false;
    uv_mutex_lock(&t->queue_lock);
    if (t->closing)
    {
        uv_mutex_unlock(&t->queue_lock);
        return false;
    }
    struct disconnect_node *node = calloc(1, sizeof(*node));
    if (!node)
    {
        uv_mutex_unlock(&t->queue_lock);
        return false;
    }
    node->reason = sdsnew(reason ? reason : "disconnected");
    node->next = t->disconnects;
    t->disconnects = node;
    uv_mutex_unlock(&t->queue_lock);
    uv_async_send(&t->async);
    return true;
}

static void on_async(uv_async_t *handle)
{
    struct edc_mcp_transport *t = (struct edc_mcp_transport *)handle->data;

    uv_mutex_lock(&t->queue_lock);
    struct notify_node *n = t->notifies;
    t->notifies = NULL;
    struct reply_node *r = t->replies;
    t->replies = NULL;
    struct disconnect_node *d = t->disconnects;
    t->disconnects = NULL;
    uv_mutex_unlock(&t->queue_lock);

    for (struct notify_node *cur = n; cur;)
    {
        struct notify_node *next = cur->next;
        if (t->notify_fn) t->notify_fn(t->ctx, cur->method, cur->params);
        sdsfree(cur->method);
        if (cur->params)
            cJSON_Delete(cur->params);
        free(cur);
        cur = next;
    }
    for (struct reply_node *cur = r; cur;)
    {
        struct reply_node *next = cur->next;
        if (t->reply_fn) t->reply_fn(t->ctx, cur->reply);
        edc_mcp_reply_free(cur->reply);
        free(cur);
        cur = next;
    }
    for (struct disconnect_node *cur = d; cur;)
    {
        struct disconnect_node *next = cur->next;
        if (t->disconnect_fn) t->disconnect_fn(t->ctx, cur->reason);
        sdsfree(cur->reason);
        free(cur);
        cur = next;
    }
}

struct edc_mcp_transport *edc_mcp_transport_base_new(struct uv_loop_s *loop, edc_mcp_reply_fn reply_fn,
                                                     edc_mcp_notify_fn notify_fn, void *ctx)
{
    struct edc_mcp_transport *t = calloc(1, sizeof(*t));
    if (!t)
        return NULL;
    t->loop = (uv_loop_t *)loop;
    t->reply_fn = reply_fn;
    t->notify_fn = notify_fn;
    t->ctx = ctx;
    uv_mutex_init(&t->queue_lock);
    t->async.data = t;
    if (uv_async_init((uv_loop_t *)loop, &t->async, on_async) != 0)
    {
        uv_mutex_destroy(&t->queue_lock);
        free(t);
        return NULL;
    }
    return t;
}

static void on_async_close(uv_handle_t *handle)
{
    struct edc_mcp_transport *t = (struct edc_mcp_transport *)handle->data;
    uv_mutex_destroy(&t->queue_lock);
    free(t);
}

void edc_mcp_transport_base_free(struct edc_mcp_transport *t)
{
    if (!t)
        return;
    uv_mutex_lock(&t->queue_lock);
    t->closing = true;
    struct reply_node *r = t->replies;
    t->replies = NULL;
    struct notify_node *n = t->notifies;
    t->notifies = NULL;
    struct disconnect_node *d = t->disconnects;
    t->disconnects = NULL;
    uv_mutex_unlock(&t->queue_lock);
    if (t->close_fn)
        t->close_fn(t);
    for (struct reply_node *cur = r; cur;)
    {
        struct reply_node *next = cur->next;
        edc_mcp_reply_free(cur->reply);
        free(cur);
        cur = next;
    }
    for (struct notify_node *cur = n; cur;)
    {
        struct notify_node *next = cur->next;
        sdsfree(cur->method);
        if (cur->params)
            cJSON_Delete(cur->params);
        free(cur);
        cur = next;
    }
    for (struct disconnect_node *cur = d; cur;)
    {
        struct disconnect_node *next = cur->next;
        sdsfree(cur->reason);
        free(cur);
        cur = next;
    }
    if (!uv_is_closing((uv_handle_t *)&t->async))
        uv_close((uv_handle_t *)&t->async, on_async_close);
}

bool edc_mcp_transport_send(struct edc_mcp_transport *t, const char *frame)
{
    if (!t || t->closing || !t->send_fn || !frame)
        return false;
    t->send_fn(t, frame);
    return true;
}

void edc_mcp_transport_cancel(struct edc_mcp_transport *t, int64_t id)
{
    if (t && !t->closing && t->cancel_fn)
        t->cancel_fn(t, id);
}

void edc_mcp_transport_set_callbacks(struct edc_mcp_transport *t, edc_mcp_reply_fn reply_fn,
                                     edc_mcp_notify_fn notify_fn, edc_mcp_disconnect_fn disconnect_fn, void *ctx)
{
    if (!t)
        return;
    uv_mutex_lock(&t->queue_lock);
    t->reply_fn = reply_fn;
    t->notify_fn = notify_fn;
    t->disconnect_fn = disconnect_fn;
    t->ctx = ctx;
    uv_mutex_unlock(&t->queue_lock);
}

void edc_mcp_transport_set_impl(struct edc_mcp_transport *t, void *impl, mcp_transport_send_fn send_fn,
                                mcp_transport_cancel_fn cancel_fn, mcp_transport_close_fn close_fn)
{
    if (!t)
        return;
    t->impl = impl;
    t->send_fn = send_fn;
    t->cancel_fn = cancel_fn;
    t->close_fn = close_fn;
}

void *edc_mcp_transport_impl(struct edc_mcp_transport *t)
{
    return t ? t->impl : NULL;
}

void edc_mcp_transport_free(struct edc_mcp_transport *t)
{
    edc_mcp_transport_base_free(t);
}

struct uv_loop_s *edc_mcp_transport_loop(struct edc_mcp_transport *t)
{
    return t ? (struct uv_loop_s *)t->loop : NULL;
}

bool edc_mcp_transport_inject_reply_for_test(struct edc_mcp_transport *t, struct edc_mcp_reply *reply)
{
    return edc_mcp_transport_enqueue_reply(t, reply);
}

bool edc_mcp_transport_inject_notify_for_test(struct edc_mcp_transport *t, const char *method, cJSON *params)
{
    return edc_mcp_transport_enqueue_notify(t, method, params);
}

bool edc_mcp_transport_inject_disconnect_for_test(struct edc_mcp_transport *t, const char *reason)
{
    return edc_mcp_transport_enqueue_disconnect(t, reason);
}
