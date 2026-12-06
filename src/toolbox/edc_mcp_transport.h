#ifndef __EDC_MCP_TRANSPORT_H__
#define __EDC_MCP_TRANSPORT_H__

#include "sds.h"
#include <cJSON.h>
#include <stdbool.h>
#include <stdint.h>

struct uv_loop_s; /* uv_loop_t, forward-declared to keep this header light */
struct edc_mcp_transport;

/* A completed JSON-RPC exchange, delivered to the runner thread. Exactly one of |result| and
 * |error| is set: |result| is the response's "result" value (owned cJSON), |error| is a message
 * (owned sds) for a JSON-RPC error or a transport failure. |is_protocol_error| distinguishes a
 * JSON-RPC error object (server answered) from a transport-level failure (no answer). */
struct edc_mcp_reply
{
    int64_t id;
    cJSON *result;
    sds error;
    bool is_protocol_error;
};

/* Called on the RUNNER thread for every completed request. |ctx| is opaque caller context
 * passed at construction; |reply| is owned by the transport and freed right after the call. */
typedef void (*edc_mcp_reply_fn)(void *ctx, struct edc_mcp_reply *reply);

/* Notifications from the server (no id), also delivered on the runner thread. |method| and
 * |params| are borrowed for the duration of the call.
 *
 * The HTTP transport also uses this channel for one LOCAL control event (not from the server):
 * EDC_MCP_SESSION_EXPIRED_METHOD, emitted when a POST gets HTTP 404 because the session id is
 * stale. edc_mcp_client recognizes it and re-runs the initialize handshake to obtain a fresh
 * session. It is drained before replies, so the 404's own error reply becomes an orphan that the
 * client ignores. Servers must not send a notification with this reserved name. */
#define EDC_MCP_SESSION_EXPIRED_METHOD "notifications/session-expired"

typedef void (*edc_mcp_notify_fn)(void *ctx, const char *method, cJSON *params);

/* Called on the RUNNER thread when the transport loses its connection to the server (stdio
 * process exited unexpectedly; HTTP session expired). The client/registry uses this to trigger
 * a backoff reconnect. |reason| is a short human-readable cause. */
typedef void (*edc_mcp_disconnect_fn)(void *ctx, const char *reason);

/* Constructors. |loop| is the runner loop; |reply_fn| fires there. Both transports queue their
 * network work off-thread as needed and marshal replies back to |loop| via uv_async. */
extern struct edc_mcp_transport *edc_mcp_transport_http_new(struct uv_loop_s *loop, const char *cacert_path,
                                                            const char *url, cJSON *headers, int timeout_ms,
                                                            edc_mcp_reply_fn reply_fn, edc_mcp_notify_fn notify_fn,
                                                            void *ctx);
/* |cwd| is the session working dir the server inherits (stdio tools resolve relative paths
 * there). |conf| may be NULL in tests; when non-NULL and sandbox is enabled, the server is
 * spawned through the embedded sandbox helper, like exec_shell. */
extern struct edc_mcp_transport *edc_mcp_transport_stdio_new(struct uv_loop_s *loop, const char *command,
                                                             cJSON *args, cJSON *env, const char *cwd,
                                                             int timeout_ms, void *conf,
                                                             edc_mcp_reply_fn reply_fn, edc_mcp_notify_fn notify_fn,
                                                             void *ctx);

/* Send a JSON-RPC request frame (a complete, newline-free JSON object). Called on the runner
 * thread. The transport owns the frame string from here (copies it). Returns false on a
 * synchronous failure (transport already closed). */
extern bool edc_mcp_transport_send(struct edc_mcp_transport *t, const char *frame);

/* Cancel an in-flight request by id (best effort). Called on the runner thread. */
extern void edc_mcp_transport_cancel(struct edc_mcp_transport *t, int64_t id);

/* Replace the reply/notify callbacks and their ctx (used by edc_mcp_client to bind itself to a
 * transport that was constructed with placeholder callbacks). Called on the runner thread. */
extern void edc_mcp_transport_set_callbacks(struct edc_mcp_transport *t, edc_mcp_reply_fn reply_fn,
                                            edc_mcp_notify_fn notify_fn, edc_mcp_disconnect_fn disconnect_fn,
                                            void *ctx);

/* Close the transport: stop accepting replies, cancel in-flight work, release resources. Called
 * on the runner thread; pending queued replies are dropped (their reply structs freed). */
extern void edc_mcp_transport_free(struct edc_mcp_transport *t);

/* The loop this transport's callbacks fire on (the runner loop). Exposed so edc_mcp_client can
 * arm its periodic tools/list refresh timer on the same loop. */
extern struct uv_loop_s *edc_mcp_transport_loop(struct edc_mcp_transport *t);

/* Test seam: expose the shared reply-queue plumbing so a unit test can push a synthetic reply
 * onto a transport and assert it reaches reply_fn on the runner thread. Production never uses
 * this. Returns false if the transport is closing. */
extern bool edc_mcp_transport_inject_reply_for_test(struct edc_mcp_transport *t, struct edc_mcp_reply *reply);
extern bool edc_mcp_transport_inject_notify_for_test(struct edc_mcp_transport *t, const char *method, cJSON *params);
extern bool edc_mcp_transport_inject_disconnect_for_test(struct edc_mcp_transport *t, const char *reason);

#endif /* __EDC_MCP_TRANSPORT_H__ */
