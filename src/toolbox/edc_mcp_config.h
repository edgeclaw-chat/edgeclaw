#ifndef __EDC_MCP_CONFIG_H__
#define __EDC_MCP_CONFIG_H__

#include "sds.h"
#include "edc_error.h"
#include <cJSON.h>
#include <stdbool.h>
#include <stdint.h>

/* One user-level MCP server entry from ~/.edgeclaw/mcp.json. All strings/objects are owned
 * copies; freeing the config frees them. */
#define EDC_MCP_TRANSPORT_HTTP 0
#define EDC_MCP_TRANSPORT_STDIO 1
#define EDC_MCP_EXPOSURE_DEFERRED 0
#define EDC_MCP_EXPOSURE_DIRECT 1

struct edc_mcp_server_cfg
{
    sds name;        /* config key; also the mcp__<name>__<tool> namespace component */
    int transport;   /* EDC_MCP_TRANSPORT_* */
    sds url;         /* HTTP only */
    sds command;     /* stdio only: executable */
    cJSON *args;     /* stdio only: JSON array of strings (owned) */
    cJSON *headers;  /* HTTP only: JSON object of string->string (owned, secrets expanded) */
    cJSON *env;      /* stdio only: JSON object of string->string (owned, secrets expanded) */
    int timeout_ms;  /* per-call deadline, 0 = use default 15000 */
    int exposure;    /* EDC_MCP_EXPOSURE_* */
    bool enabled;
};

struct edc_mcp_config
{
    struct edc_mcp_server_cfg *servers;
    int count;
};

/* Load <edc_home>/mcp.json. Returns:
 *   - a config object (possibly with count==0) on success;
 *   - NULL with no error set when the file does not exist (MCP simply has no servers);
 *   - NULL with *error set on a malformed/invalid file (caller should log and continue with
 *     no MCP servers -- a bad MCP config must never prevent the app from starting).
 * The file is always user-level; this function never looks at the working directory. */
extern struct edc_mcp_config *edc_mcp_config_load(const char *edc_home, EdcError **error);

/* Load MCP servers from an explicit config file path (project-level configs). A missing file
 * returns NULL with no error; a malformed/invalid file returns NULL with |error| set. The caller
 * is responsible for any permission policy on the file (project configs are lighter-gated). */
extern struct edc_mcp_config *edc_mcp_config_load_path(const char *path, EdcError **error);

/* Parse an already-parsed `mcpServers`-shaped JSON object into a config. The object is borrowed
 * (not deleted). Used by project-format adapters that first normalise their own schema. */
extern struct edc_mcp_config *edc_mcp_config_parse_object(cJSON *servers, EdcError **error);
extern void edc_mcp_config_free(struct edc_mcp_config *cfg);

/* Expand $VAR and ${VAR} in a string from the process environment. Returns an owned sds; when
 * a referenced variable is unset, returns NULL and writes a clear message to *error. Literal
 * '$' not followed by a name is kept. Exposed for unit testing with a controlled env. */
extern sds edc_mcp_expand_env(const char *value, EdcError **error);

#endif /* __EDC_MCP_CONFIG_H__ */
