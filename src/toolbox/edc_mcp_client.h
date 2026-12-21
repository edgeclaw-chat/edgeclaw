#ifndef __EDC_MCP_CLIENT_H__
#define __EDC_MCP_CLIENT_H__

#include "sds.h"
#include <cJSON.h>
#include <stdbool.h>
#include <stdint.h>

struct edc_mcp_transport;
struct edc_mcp_client;

enum edc_mcp_client_state
{
    EDC_MCP_CLIENT_DISCONNECTED = 0,
    EDC_MCP_CLIENT_INITIALIZING,
    EDC_MCP_CLIENT_READY,
    EDC_MCP_CLIENT_FAILED
};

struct edc_mcp_tool_def
{
    sds name;
    sds description;    /* sanitised */
    cJSON *input_schema;
};

struct edc_mcp_tool_list
{
    struct edc_mcp_tool_def *tools;
    int count;
};

typedef void (*edc_mcp_tools_fn)(void *ctx, struct edc_mcp_client *client, struct edc_mcp_tool_list *list);

typedef void (*edc_mcp_call_fn)(void *ctx, int64_t id, cJSON *result, const char *error);

typedef void (*edc_mcp_disconnected_fn)(void *ctx, const char *reason);

extern struct edc_mcp_client *edc_mcp_client_new(struct edc_mcp_transport *transport, const char *protocol_version,
                                                 edc_mcp_tools_fn tools_fn, edc_mcp_call_fn call_fn, void *ctx);
extern void edc_mcp_client_free(struct edc_mcp_client *c);

extern void edc_mcp_client_start(struct edc_mcp_client *c);

extern void edc_mcp_client_call(struct edc_mcp_client *c, int64_t id, const char *name, cJSON *arguments);

extern void edc_mcp_client_cancel(struct edc_mcp_client *c, int64_t id);

extern void edc_mcp_client_refresh_tools(struct edc_mcp_client *c);

extern enum edc_mcp_client_state edc_mcp_client_state(struct edc_mcp_client *c);

extern void edc_mcp_client_set_disconnect_cb(struct edc_mcp_client *c, edc_mcp_disconnected_fn fn, void *ctx);

extern void edc_mcp_client_refresh_tick_for_test(struct edc_mcp_client *c);

extern void edc_mcp_tool_list_free(struct edc_mcp_tool_list *list);

#endif
