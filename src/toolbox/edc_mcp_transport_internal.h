#ifndef __EDC_MCP_TRANSPORT_INTERNAL_H__
#define __EDC_MCP_TRANSPORT_INTERNAL_H__

#include "edc_mcp_transport.h"
#include "uv.h"

struct edc_mcp_transport;

typedef void (*mcp_transport_send_fn)(struct edc_mcp_transport *t, const char *frame);
typedef void (*mcp_transport_cancel_fn)(struct edc_mcp_transport *t, int64_t id);
typedef void (*mcp_transport_close_fn)(struct edc_mcp_transport *t);

extern struct edc_mcp_transport *edc_mcp_transport_base_new(uv_loop_t *loop, edc_mcp_reply_fn reply_fn,
                                                            edc_mcp_notify_fn notify_fn, void *ctx);

extern void edc_mcp_transport_set_impl(struct edc_mcp_transport *t, void *impl, mcp_transport_send_fn send_fn,
                                       mcp_transport_cancel_fn cancel_fn, mcp_transport_close_fn close_fn);

extern bool edc_mcp_transport_enqueue_reply(struct edc_mcp_transport *t, struct edc_mcp_reply *reply);
extern bool edc_mcp_transport_enqueue_notify(struct edc_mcp_transport *t, const char *method, cJSON *params);
extern bool edc_mcp_transport_enqueue_disconnect(struct edc_mcp_transport *t, const char *reason);

extern void edc_mcp_transport_base_free(struct edc_mcp_transport *t);
extern void edc_mcp_reply_free(struct edc_mcp_reply *reply);

extern void *edc_mcp_transport_impl(struct edc_mcp_transport *t);

#endif
