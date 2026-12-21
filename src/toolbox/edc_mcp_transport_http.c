#include "edc_mcp_transport_internal.h"
#include "edc_mcp_jsonrpc.h"
#include "edc_compat.h"
#include "edc_https_client.h"
#include "edc_https_sse_client.h"
#include "log.h"
#include "sds.h"
#include "uv.h"
#include <stdlib.h>
#include <string.h>

struct http_impl
{
    struct edc_https_client *client;
    sds url;
    cJSON *headers;
    sds session_id;
    struct edc_https_sse_client *sse;
    struct edc_mcp_transport *transport;
    int timeout_ms;
    volatile int closing;
};

#define MCP_HTTP_DEFAULT_TIMEOUT_MS 15000

static void on_sse_event(void *ctx, int ev, sds data)
{
    struct http_impl *impl = (struct http_impl *)ctx;
    if (impl->closing)
        return;
    if (ev == EDC_SSE_EVENT_EVENT)
    {
        cJSON *root = cJSON_Parse(data);
        if (root && edc_mcp_jsonrpc_is_notification(root))
        {
            cJSON *method = cJSON_GetObjectItem(root, "method");
            cJSON *params = cJSON_GetObjectItem(root, "params");
            edc_mcp_transport_enqueue_notify(impl->transport,
                                             cJSON_IsString(method) ? method->valuestring : "",
                                             cJSON_IsObject(params) ? params : NULL);
        }
        if (root) cJSON_Delete(root);
    }
}

struct http_req
{
    int64_t id;
    sds body;
    bool is_sse;
    sds error;
    int status;
    struct http_impl *impl;
    bool delivered;
};

static void deliver_reply(struct http_req *hr, cJSON *result, sds error, bool protocol_error)
{
    if (hr->delivered || hr->impl->closing)
    {
        if (result) cJSON_Delete(result);
        if (error) sdsfree(error);
        return;
    }
    hr->delivered = true;
    struct edc_mcp_reply *reply = calloc(1, sizeof(*reply));
    if (!reply)
    {
        if (result) cJSON_Delete(result);
        if (error) sdsfree(error);
        return;
    }
    reply->id = hr->id;
    reply->result = result;
    reply->error = error;
    reply->is_protocol_error = protocol_error;
    if (!edc_mcp_transport_enqueue_reply(hr->impl->transport, reply))
        edc_mcp_reply_free(reply);
}

static void parse_and_deliver(struct http_req *hr)
{
    if (!hr || hr->delivered)
        return;
    if (hr->error)
    {
        deliver_reply(hr, NULL, sdsdup(hr->error), false);
        return;
    }
    cJSON *text = NULL;
    if (hr->is_sse)
    {
        int nlines = 0;
        char **lines = sdssplitlen(hr->body ? hr->body : "", (ssize_t)sdslen(hr->body ? hr->body : ""), "\n", 1, &nlines);
        sds payload = NULL;
        for (int i = 0; i < nlines; i++)
        {
            sds line = sdstrim(sdsnew(lines[i]), " \t\r");
            if (strncmp(line, "data:", 5) == 0)
            {
                sdsfree(payload);
                payload = sdstrim(sdscat(sdsempty(), line + 5), " ");
            }
            sdsfree(line);
        }
        if (lines) sdsfreesplitres(lines, nlines);
        if (payload && sdslen(payload) > 0)
            text = cJSON_Parse(payload);
        sdsfree(payload);
    }
    else if (hr->body)
        text = cJSON_Parse(hr->body);

    if (!text)
    {
        deliver_reply(hr, NULL, sdsnew("MCP: malformed JSON-RPC response"), false);
        return;
    }
    cJSON *err = edc_mcp_jsonrpc_error(text);
    if (err)
    {
        int code = 0;
        const char *msg = edc_mcp_jsonrpc_error_message(err, &code);
        deliver_reply(hr, NULL, sdscatprintf(sdsempty(), "MCP error %d: %s", code, msg ? msg : "unknown"), true);
        cJSON_Delete(text);
        return;
    }
    cJSON *result = edc_mcp_jsonrpc_result(text);
    cJSON *owned_result = result ? cJSON_Duplicate(result, 1) : NULL;
    cJSON_Delete(text);
    deliver_reply(hr, owned_result, NULL, false);
}

static void on_http_event(struct edc_https_request *req, int ev, void *data)
{
    struct http_req *hr = (struct http_req *)edc_https_request_get_priv(req);
    if (!hr)
        return;
    struct http_impl *impl = hr->impl;

    if (ev == EDC_HTTPS_EVENT_HS)
    {
        sds head = sdscatprintf(sdsempty(),
                                "POST %s HTTP/1.1\r\n"
                                "Host: %s\r\n"
                                "Content-Type: application/json\r\n"
                                "Accept: application/json, text/event-stream\r\n"
                                "Connection: close\r\n",
                                edc_https_request_get_path(req), edc_https_request_get_host(req));
        if (impl->session_id)
            head = sdscatprintf(head, "Mcp-Session-Id: %s\r\n", impl->session_id);
        if (impl->headers)
        {
            cJSON *h = NULL;
            cJSON_ArrayForEach(h, impl->headers)
            {
                if (cJSON_IsString(h) && h->string)
                    head = sdscatprintf(head, "%s: %s\r\n", h->string, h->valuestring);
            }
        }
        head = sdscatprintf(head, "Content-Length: %zu\r\n\r\n", sdslen(hr->body));
        edc_https_request_write(req, (const unsigned char *)head, sdslen(head));
        sdsfree(head);
        if (hr->body)
        {
            edc_https_request_write(req, (const unsigned char *)hr->body, sdslen(hr->body));
            sdsfree(hr->body);
            hr->body = NULL;
        }
        edc_https_request_set_timeout(req, impl->timeout_ms, true);
    }
    else if (ev == EDC_HTTPS_EVENT_HEADER)
    {
        struct edc_https_header *hdr = (struct edc_https_header *)data;
        if (hdr && hdr->field && hdr->value)
        {
            if (strcasecmp(hdr->field, "Content-Type") == 0 && strstr(hdr->value, "text/event-stream"))
                hr->is_sse = true;
            if (strcasecmp(hdr->field, "Mcp-Session-Id") == 0)
            {
                sdsfree(impl->session_id);
                impl->session_id = sdsnew(hdr->value);
                if (impl->sse)
                    edc_https_sse_client_set_session_id(impl->sse, impl->session_id);
            }
        }
    }
    else if (ev == EDC_HTTPS_EVENT_MSG)
    {
        uv_buf_t *buf = (uv_buf_t *)data;
        if (buf && buf->base)
        {
            if (!hr->body)
                hr->body = sdsempty();
            hr->body = sdscatlen(hr->body, buf->base, buf->len);
            free(buf->base);
        }
    }
    else if (ev == EDC_HTTPS_EVENT_ERROR)
    {
        if (!hr->error && data)
            hr->error = sdsnew((const char *)data);
    }
    else if (ev == EDC_HTTPS_EVENT_CLOSE)
    {
        hr->status = edc_https_request_get_status(req);
        if (hr->status == 404)
        {
            sdsfree(impl->session_id);
            impl->session_id = NULL;
            if (impl->sse)
                edc_https_sse_client_set_session_id(impl->sse, NULL);
            edc_mcp_transport_enqueue_notify(impl->transport, EDC_MCP_SESSION_EXPIRED_METHOD, NULL);
        }
        parse_and_deliver(hr);
        sdsfree(hr->body);
        if (hr->error) sdsfree(hr->error);
        free(hr);
    }
}

static void http_send(struct edc_mcp_transport *t, const char *frame)
{
    struct http_impl *impl = (struct http_impl *)edc_mcp_transport_impl(t);
    if (!impl || impl->closing)
        return;
    cJSON *root = cJSON_Parse(frame);
    int64_t id = 0;
    if (root)
        edc_mcp_jsonrpc_response_id(root, &id);
    cJSON *idnode = root ? cJSON_GetObjectItem(root, "id") : NULL;
    if (cJSON_IsNumber(idnode))
        id = (int64_t)idnode->valuedouble;
    if (root) cJSON_Delete(root);

    struct http_req *hr = calloc(1, sizeof(*hr));
    if (!hr)
        return;
    hr->id = id;
    hr->impl = impl;
    hr->body = sdsnew(frame);
    if (edc_https_client_connect(impl->client, impl->url, on_http_event, hr) != 0)
    {
        sdsfree(hr->body);
        free(hr);
        struct edc_mcp_reply *reply = calloc(1, sizeof(*reply));
        if (reply)
        {
            reply->id = id;
            reply->error = sdsnew("MCP HTTP: connect refused (check URL/scheme)");
            if (!edc_mcp_transport_enqueue_reply(t, reply))
                edc_mcp_reply_free(reply);
        }
    }
}

static void http_cancel(struct edc_mcp_transport *t, int64_t id)
{
    sds frame = edc_mcp_jsonrpc_cancelled(id);
    http_send(t, frame);
    sdsfree(frame);
}

static void http_close(struct edc_mcp_transport *t)
{
    struct http_impl *impl = (struct http_impl *)edc_mcp_transport_impl(t);
    if (!impl)
        return;
    impl->closing = 1;
    if (impl->sse)
        edc_https_sse_client_free(impl->sse);
    if (impl->client)
        edc_https_client_free(impl->client);
    sdsfree(impl->url);
    sdsfree(impl->session_id);
    if (impl->headers)
        cJSON_Delete(impl->headers);
    free(impl);
}

struct edc_mcp_transport *edc_mcp_transport_http_new(struct uv_loop_s *loop, const char *cacert_path,
                                                      const char *url, cJSON *headers, int timeout_ms,
                                                      edc_mcp_reply_fn reply_fn, edc_mcp_notify_fn notify_fn,
                                                      void *ctx)
{
    struct edc_mcp_transport *t = edc_mcp_transport_base_new(loop, reply_fn, notify_fn, ctx);
    if (!t)
        return NULL;
    struct http_impl *impl = calloc(1, sizeof(*impl));
    if (!impl)
    {
        edc_mcp_transport_base_free(t);
        return NULL;
    }
    impl->transport = t;
    impl->timeout_ms = timeout_ms > 0 ? timeout_ms : MCP_HTTP_DEFAULT_TIMEOUT_MS;
    impl->url = sdsnew(url);
    impl->headers = headers ? cJSON_Duplicate(headers, 1) : NULL;
    impl->client = edc_https_client_new(cacert_path);
    if (!impl->client)
    {
        sdsfree(impl->url);
        if (impl->headers) cJSON_Delete(impl->headers);
        free(impl);
        edc_mcp_transport_base_free(t);
        return NULL;
    }
    impl->sse = edc_https_sse_client_new(url, cacert_path, impl->headers, on_sse_event, impl);
    if (!impl->sse)
        log_warn("mcp: could not start GET SSE stream for %s (falling back to periodic refresh)", url);
    edc_mcp_transport_set_impl(t, impl, http_send, http_cancel, http_close);
    return t;
}
