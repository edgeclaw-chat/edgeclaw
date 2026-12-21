#ifndef __EDC_MCP_PROJECT_PARSE_H__
#define __EDC_MCP_PROJECT_PARSE_H__

#include "edc_mcp_config.h"
#include "edc_project_config.h"
#include "edc_error.h"

struct edc_mcp_config *edc_mcp_project_load(const char *workdir, unsigned tool_bit, EdcError **error);

struct edc_project_server_list *edc_mcp_project_discover(const char *workdir);

#endif
