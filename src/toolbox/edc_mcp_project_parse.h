#ifndef __EDC_MCP_PROJECT_PARSE_H__
#define __EDC_MCP_PROJECT_PARSE_H__

/* Load MCP servers from a third-party tool's project config into EdgeClaw's unified config.
 * Each tool has a slightly different schema; this module normalises it to the `mcpServers`
 * shape that edc_mcp_config_parse_object() understands. Detection/permission gating happened
 * earlier (edc_project_config_detect); this is only called after the user opted in. */
#include "edc_mcp_config.h"
#include "edc_project_config.h" /* edc_project_server_list */
#include "edc_error.h"

/* |tool_bit| is one of EDC_PROJECT_* from edc_project_config.h. Returns NULL with no error when
 * the tool's config file is absent; NULL with |error| set on a malformed file. */
struct edc_mcp_config *edc_mcp_project_load(const char *workdir, unsigned tool_bit, EdcError **error);

/* Discover every MCP server named in any supported tool's project config under |workdir|.
 * This READS config files (to learn server names) but never connects or spawns anything. The
 * returned list is owned by the caller (edc_project_server_list_free). Returns an empty list
 * when nothing is configured. */
struct edc_project_server_list *edc_mcp_project_discover(const char *workdir);

#endif /* __EDC_MCP_PROJECT_PARSE_H__ */
