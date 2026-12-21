#ifndef __EDC_MCP_TRANSPORT_H__
#define __EDC_MCP_TRANSPORT_H__

#include "sds.h"
#include <cJSON.h>
#include <stdbool.h>
#include <stdint.h>

struct uv_loop_s;
struct edc_mcp_transport;

struct edc_mcp_reply
{
    int64_t id;
    cJSON *result;
    sds error;
    bool is_protocol_error;
};

typedef void (*edc_mcp_reply_fn)(void *ctx, struct edc_mcp_reply *reply);

#define EDC_MCP_SESSION_EXPIRED_METHOD "notifications/session-expired"

typedef void (*edc_mcp_notify_fn)(void *ctx, const char *method, cJSON *params);

typedef void (*edc_mcp_disconnect_fn)(void *ctx, const char *reason);

extern struct edc_mcp_transport *edc_mcp_transport_http_new(struct uv_loop_s *loop, const char *cacert_path,
                                                            const char *url, cJSON *headers, int timeout_ms,
                                                            edc_mcp_reply_fn reply_fn, edc_mcp_notify_fn notify_fn,
                                                            void *ctx);
extern struct edc_mcp_transport *edc_mcp_transport_stdio_new(struct uv_loop_s *loop, const char *command,
                                                             cJSON *args, cJSON *env, const char *cwd,
                                                             int timeout_ms, void *conf,
                                                             edc_mcp_reply_fn reply_fn, edc_mcp_notify_fn notify_fn,
                                                             void *ctx);

extern bool edc_mcp_transport_send(struct edc_mcp_transport *t, const char *frame);

extern void edc_mcp_transport_cancel(struct edc_mcp_transport *t, int64_t id);

extern void edc_mcp_transport_set_callbacks(struct edc_mcp_transport *t, edc_mcp_reply_fn reply_fn,
                                            edc_mcp_notify_fn notify_fn, edc_mcp_disconnect_fn disconnect_fn,
                                            void *ctx);

extern void edc_mcp_transport_free(struct edc_mcp_transport *t);

extern struct uv_loop_s *edc_mcp_transport_loop(struct edc_mcp_transport *t);

extern bool edc_mcp_transport_inject_reply_for_test(struct edc_mcp_transport *t, struct edc_mcp_reply *reply);
extern bool edc_mcp_transport_inject_notify_for_test(struct edc_mcp_transport *t, const char *method, cJSON *params);
extern bool edc_mcp_transport_inject_disconnect_for_test(struct edc_mcp_transport *t, const char *reason);

#endif
