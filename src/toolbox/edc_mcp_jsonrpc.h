#ifndef __EDC_MCP_JSONRPC_H__
#define __EDC_MCP_JSONRPC_H__

#include "sds.h"
#include <cJSON.h>
#include <stdbool.h>
#include <stdint.h>

extern sds edc_mcp_jsonrpc_request(int64_t id, const char *method, cJSON *params);

extern sds edc_mcp_jsonrpc_notify(const char *method, cJSON *params);

extern sds edc_mcp_jsonrpc_initialize(int64_t id, const char *protocol_version);
extern sds edc_mcp_jsonrpc_initialized(void);
extern sds edc_mcp_jsonrpc_tools_list(int64_t id, const char *cursor);
extern sds edc_mcp_jsonrpc_tools_call(int64_t id, const char *name, cJSON *arguments);
extern sds edc_mcp_jsonrpc_cancelled(int64_t request_id);

extern cJSON *edc_mcp_jsonrpc_parse(const char *text, size_t len);

extern bool edc_mcp_jsonrpc_is_response(cJSON *root);
extern bool edc_mcp_jsonrpc_is_notification(cJSON *root);
extern bool edc_mcp_jsonrpc_response_id(cJSON *root, int64_t *out_id);
extern cJSON *edc_mcp_jsonrpc_result(cJSON *root);
extern cJSON *edc_mcp_jsonrpc_error(cJSON *root);

extern const char *edc_mcp_jsonrpc_error_message(cJSON *error, int *out_code);

extern sds edc_mcp_jsonrpc_content_to_text(cJSON *result, bool *out_is_error);

extern cJSON *edc_mcp_jsonrpc_tools_from_list(cJSON *result);

extern const char *edc_mcp_jsonrpc_next_cursor(cJSON *result);

extern sds edc_mcp_jsonrpc_sanitize_description(const char *desc, size_t max_len);

extern sds edc_mcp_jsonrpc_param_signature(cJSON *input_schema, size_t max_len);

#endif
