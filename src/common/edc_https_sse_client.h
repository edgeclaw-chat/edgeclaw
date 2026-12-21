#ifndef __EDC_HTTPS_SSE_CLIENT_H__
#define __EDC_HTTPS_SSE_CLIENT_H__

#include "sds.h"
#include <cJSON.h>
#include <stdbool.h>

struct edc_https_sse_client;
struct uv_loop_s;

#define EDC_SSE_EVENT_CONNECTED 0
#define EDC_SSE_EVENT_EVENT 1
#define EDC_SSE_EVENT_DISCONNECTED 2
typedef void (*edc_sse_event_fn)(void *ctx, int ev, sds data);

extern struct edc_https_sse_client *edc_https_sse_client_new(const char *url, const char *cacert,
                                                             struct cJSON *headers, edc_sse_event_fn fn, void *ctx);
extern void edc_https_sse_client_free(struct edc_https_sse_client *c);

extern void edc_https_sse_client_set_session_id(struct edc_https_sse_client *c, const char *session_id);

#endif
