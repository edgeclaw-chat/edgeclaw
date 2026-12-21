#ifndef __EDC_MCP_CONFIG_H__
#define __EDC_MCP_CONFIG_H__

#include "sds.h"
#include "edc_error.h"
#include <cJSON.h>
#include <stdbool.h>
#include <stdint.h>

#define EDC_MCP_TRANSPORT_HTTP 0
#define EDC_MCP_TRANSPORT_STDIO 1
#define EDC_MCP_EXPOSURE_DEFERRED 0
#define EDC_MCP_EXPOSURE_DIRECT 1

struct edc_mcp_server_cfg
{
    sds name;
    int transport;
    sds url;         /* HTTP only */
    sds command;
    cJSON *args;
    cJSON *headers;
    cJSON *env;
    int timeout_ms;
    int exposure;
    bool enabled;
};

struct edc_mcp_config
{
    struct edc_mcp_server_cfg *servers;
    int count;
};

extern struct edc_mcp_config *edc_mcp_config_load(const char *edc_home, EdcError **error);

extern struct edc_mcp_config *edc_mcp_config_load_path(const char *path, EdcError **error);

extern struct edc_mcp_config *edc_mcp_config_parse_object(cJSON *servers, EdcError **error);
extern void edc_mcp_config_free(struct edc_mcp_config *cfg);

extern sds edc_mcp_expand_env(const char *value, EdcError **error);

#endif
