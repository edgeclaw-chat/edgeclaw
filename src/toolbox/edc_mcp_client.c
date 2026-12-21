#include "edc_mcp_client.h"
#include "edc_mcp_transport.h"
#include "edc_mcp_jsonrpc.h"
#include "edc_compat.h"
#include "log.h"
#include "sds.h"
#include <stdlib.h>
#include <string.h>
#include "uv.h"

#define EDC_MCP_REFRESH_INTERVAL_MS 60000

struct edc_mcp_client;
static void client_refresh_tick(uv_timer_t *timer);

struct refresh_holder
{
    uv_timer_t timer;
    struct edc_mcp_client *client;
};
static void refresh_holder_closed(uv_handle_t *h)
{
    struct refresh_holder *holder = (struct refresh_holder *)h;
    free(holder);
}

enum pending_kind
{
    PENDING_INIT = 1,
    PENDING_LIST,
    PENDING_CALL
};

struct pending
{
    int64_t id;
    enum pending_kind kind;
    int page;
    struct edc_mcp_tool_list acc;
    cJSON *cursor;
    cJSON *all_tools;
    struct pending *next;
};

struct edc_mcp_client
{
    struct edc_mcp_transport *transport; /* not owned */
    sds protocol_version;
    enum edc_mcp_client_state state;
    int64_t next_id;
    struct pending *pending;
    struct edc_mcp_tool_list tools;
    bool have_tools;
    struct refresh_holder *refresh;

    edc_mcp_tools_fn tools_fn;
    edc_mcp_call_fn call_fn;
    edc_mcp_disconnected_fn disconnect_cb;
    void *disconnect_ctx;
    void *ctx;
};

static struct pending *pending_find(struct edc_mcp_client *c, int64_t id)
{
    for (struct pending *p = c->pending; p; p = p->next)
        if (p->id == id)
            return p;
    return NULL;
}

static void pending_remove_free(struct edc_mcp_client *c, struct pending *p)
{
    struct pending **pp = &c->pending;
    while (*pp && *pp != p)
        pp = &(*pp)->next;
    if (*pp == p)
        *pp = p->next;
    if (p->cursor) cJSON_Delete(p->cursor);
    if (p->all_tools) cJSON_Delete(p->all_tools);
    for (int i = 0; i < p->acc.count; i++)
    {
        sdsfree(p->acc.tools[i].name);
        sdsfree(p->acc.tools[i].description);
        if (p->acc.tools[i].input_schema) cJSON_Delete(p->acc.tools[i].input_schema);
    }
    free(p->acc.tools);
    free(p);
}

static int64_t next_id(struct edc_mcp_client *c)
{
    return ++c->next_id;
}

void edc_mcp_tool_list_free(struct edc_mcp_tool_list *list)
{
    if (!list)
        return;
    for (int i = 0; i < list->count; i++)
    {
        sdsfree(list->tools[i].name);
        sdsfree(list->tools[i].description);
        if (list->tools[i].input_schema) cJSON_Delete(list->tools[i].input_schema);
    }
    free(list->tools);
    list->tools = NULL;
    list->count = 0;
}

static void append_tools(struct edc_mcp_tool_list *out, cJSON *result)
{
    cJSON *tools = edc_mcp_jsonrpc_tools_from_list(result);
    if (!tools || cJSON_GetArraySize(tools) == 0)
        return;
    int n = cJSON_GetArraySize(tools);
    struct edc_mcp_tool_def *grown = realloc(out->tools, (size_t)(out->count + n) * sizeof(*out->tools));
    if (!grown)
        return;
    out->tools = grown;
    cJSON *t = NULL;
    cJSON_ArrayForEach(t, tools)
    {
        struct edc_mcp_tool_def *d = &out->tools[out->count];
        memset(d, 0, sizeof(*d));
        cJSON *name = cJSON_GetObjectItem(t, "name");
        cJSON *desc = cJSON_GetObjectItem(t, "description");
        cJSON *schema = cJSON_GetObjectItem(t, "inputSchema");
        d->name = cJSON_IsString(name) ? sdsnew(name->valuestring) : sdsnew("");
        d->description = cJSON_IsString(desc)
                             ? edc_mcp_jsonrpc_sanitize_description(desc->valuestring, 1000)
                             : sdsempty();
        d->input_schema = schema ? cJSON_Duplicate(schema, 1) : NULL;
        out->count++;
    }
}

static void send_list_page(struct edc_mcp_client *c, struct pending *p)
{
    sds frame = p->cursor
                    ? edc_mcp_jsonrpc_tools_list(p->id, p->cursor->valuestring)
                    : edc_mcp_jsonrpc_tools_list(p->id, NULL);
    edc_mcp_transport_send(c->transport, frame);
    sdsfree(frame);
}

static void fail_pending(struct edc_mcp_client *c, struct pending *p, const char *error)
{
    if (p->kind == PENDING_CALL && c->call_fn)
        c->call_fn(c->ctx, p->id, NULL, error);
    if (p->kind == PENDING_INIT || p->kind == PENDING_LIST)
        c->state = EDC_MCP_CLIENT_FAILED;
    pending_remove_free(c, p);
}

static void on_reply(void *ctx, struct edc_mcp_reply *reply)
{
    struct edc_mcp_client *c = (struct edc_mcp_client *)ctx;
    struct pending *p = pending_find(c, reply->id);
    if (!p) return;
    if (reply->error)
    {
        fail_pending(c, p, reply->error);
        return;
    }
    if (p->kind == PENDING_INIT)
    {
        c->state = EDC_MCP_CLIENT_READY;
        sds note = edc_mcp_jsonrpc_initialized();
        edc_mcp_transport_send(c->transport, note);
        sdsfree(note);
        pending_remove_free(c, p);
        p = NULL;
        struct pending *lp = calloc(1, sizeof(*lp));
        lp->id = next_id(c);
        lp->kind = PENDING_LIST;
        lp->next = c->pending;
        c->pending = lp;
        send_list_page(c, lp);
        return;
    }
    if (p->kind == PENDING_LIST)
    {
        append_tools(&p->acc, reply->result);
        const char *next = edc_mcp_jsonrpc_next_cursor(reply->result);
        if (next)
        {
            if (p->cursor) cJSON_Delete(p->cursor);
            p->cursor = cJSON_CreateString(next);
            if (p->page++ < 1000)
            {
                send_list_page(c, p);
                return;
            }
            log_warn("mcp: tools/list exceeded page cap");
        }
        struct edc_mcp_tool_list snapshot = p->acc;
        p->acc.tools = NULL;
        p->acc.count = 0;
        pending_remove_free(c, p);
        edc_mcp_tool_list_free(&c->tools);
        c->tools = snapshot;
        c->have_tools = true;
        if (c->tools_fn)
            c->tools_fn(c->ctx, c, &c->tools);
        return;
    }
    if (p->kind == PENDING_CALL)
    {
        if (c->call_fn)
            c->call_fn(c->ctx, p->id, reply->result, NULL);
        pending_remove_free(c, p);
        return;
    }
}

static void drop_all_pending(struct edc_mcp_client *c, const char *reason)
{
    struct pending *p = c->pending;
    while (p)
    {
        struct pending *next = p->next;
        if (p->kind == PENDING_CALL && c->call_fn)
            c->call_fn(c->ctx, p->id, NULL, reason);
        pending_remove_free(c, p);
        p = next;
    }
}

static void on_notify(void *ctx, const char *method, cJSON *params)
{
    (void)params;
    struct edc_mcp_client *c = (struct edc_mcp_client *)ctx;
    if (!c || !method)
        return;
    if (strcmp(method, EDC_MCP_SESSION_EXPIRED_METHOD) == 0)
    {
        drop_all_pending(c, "session expired");
        c->state = EDC_MCP_CLIENT_DISCONNECTED;
        edc_mcp_client_start(c);
        return;
    }
    if (strcmp(method, "notifications/tools/list_changed") == 0 && c->state == EDC_MCP_CLIENT_READY)
        edc_mcp_client_refresh_tools(c);
}

static void on_disconnect(void *ctx, const char *reason)
{
    struct edc_mcp_client *c = (struct edc_mcp_client *)ctx;
    if (!c || c->state == EDC_MCP_CLIENT_DISCONNECTED)
        return;
    drop_all_pending(c, reason);
    c->state = EDC_MCP_CLIENT_FAILED;
    if (c->disconnect_cb)
        c->disconnect_cb(c->disconnect_ctx, reason);
}

struct edc_mcp_client *edc_mcp_client_new(struct edc_mcp_transport *transport, const char *protocol_version,
                                          edc_mcp_tools_fn tools_fn, edc_mcp_call_fn call_fn, void *ctx)
{
    struct edc_mcp_client *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    c->transport = transport;
    c->protocol_version = sdsnew(protocol_version ? protocol_version : "2025-06-18");
    c->tools_fn = tools_fn;
    c->call_fn = call_fn;
    c->ctx = ctx;
    c->state = EDC_MCP_CLIENT_DISCONNECTED;
    c->refresh = calloc(1, sizeof(*c->refresh));
    if (c->refresh)
    {
        c->refresh->client = c;
        c->refresh->timer.data = c->refresh;
        uv_timer_init((uv_loop_t *)edc_mcp_transport_loop(transport), &c->refresh->timer);
        uv_timer_start(&c->refresh->timer, client_refresh_tick, EDC_MCP_REFRESH_INTERVAL_MS,
                       EDC_MCP_REFRESH_INTERVAL_MS);
    }
    edc_mcp_transport_set_callbacks(transport, on_reply, on_notify, on_disconnect, c);
    return c;
}

void edc_mcp_client_free(struct edc_mcp_client *c)
{
    if (!c)
        return;
    struct pending *p = c->pending;
    while (p)
    {
        struct pending *next = p->next;
        pending_remove_free(c, p);
        p = next;
    }
    if (c->refresh)
    {
        c->refresh->client = NULL;
        uv_timer_stop(&c->refresh->timer);
        if (!uv_is_closing((uv_handle_t *)&c->refresh->timer))
            uv_close((uv_handle_t *)&c->refresh->timer, refresh_holder_closed);
    }
    edc_mcp_tool_list_free(&c->tools);
    sdsfree(c->protocol_version);
    free(c);
}

void edc_mcp_client_start(struct edc_mcp_client *c)
{
    if (!c || c->state != EDC_MCP_CLIENT_DISCONNECTED)
        return;
    c->state = EDC_MCP_CLIENT_INITIALIZING;
    struct pending *p = calloc(1, sizeof(*p));
    p->id = next_id(c);
    p->kind = PENDING_INIT;
    p->next = c->pending;
    c->pending = p;
    sds frame = edc_mcp_jsonrpc_initialize(p->id, c->protocol_version);
    edc_mcp_transport_send(c->transport, frame);
    sdsfree(frame);
}

void edc_mcp_client_call(struct edc_mcp_client *c, int64_t id, const char *name, cJSON *arguments)
{
    if (!c || c->state != EDC_MCP_CLIENT_READY)
    {
        return;
    }
    struct pending *p = calloc(1, sizeof(*p));
    p->id = id;
    p->kind = PENDING_CALL;
    p->next = c->pending;
    c->pending = p;
    sds frame = edc_mcp_jsonrpc_tools_call(id, name, arguments);
    edc_mcp_transport_send(c->transport, frame);
    sdsfree(frame);
}

void edc_mcp_client_cancel(struct edc_mcp_client *c, int64_t id)
{
    if (!c)
        return;
    struct pending *p = pending_find(c, id);
    if (!p)
        return;
    pending_remove_free(c, p);
    edc_mcp_transport_cancel(c->transport, id);
}

void edc_mcp_client_refresh_tools(struct edc_mcp_client *c)
{
    if (!c || c->state != EDC_MCP_CLIENT_READY)
        return;
    for (struct pending *p = c->pending; p; p = p->next)
        if (p->kind == PENDING_LIST)
            return;
    struct pending *p = calloc(1, sizeof(*p));
    p->id = next_id(c);
    p->kind = PENDING_LIST;
    p->next = c->pending;
    c->pending = p;
    send_list_page(c, p);
}

static void client_refresh_tick(uv_timer_t *timer)
{
    struct refresh_holder *holder = (struct refresh_holder *)timer->data;
    struct edc_mcp_client *c = holder ? holder->client : NULL;
    if (c && c->state == EDC_MCP_CLIENT_READY)
        edc_mcp_client_refresh_tools(c);
}

void edc_mcp_client_refresh_tick_for_test(struct edc_mcp_client *c)
{
    if (c && c->state == EDC_MCP_CLIENT_READY)
        edc_mcp_client_refresh_tools(c);
}

void edc_mcp_client_set_disconnect_cb(struct edc_mcp_client *c, edc_mcp_disconnected_fn fn, void *ctx)
{
    if (!c)
        return;
    c->disconnect_cb = fn;
    c->disconnect_ctx = ctx;
}

enum edc_mcp_client_state edc_mcp_client_state(struct edc_mcp_client *c)
{
    return c ? c->state : EDC_MCP_CLIENT_FAILED;
}
