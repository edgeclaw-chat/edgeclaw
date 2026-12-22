#ifndef __EDC_TOOL_SEARCH_H__
#define __EDC_TOOL_SEARCH_H__

#include "cJSON.h"
#include "sds.h"
#include <stdbool.h>
#include <stddef.h>

struct edc_toolbox;

/* Pi-style BM25 discovery over tools marked searchable (deferred MCP tools).
 * Returns at most `limit` names with non-zero score, sorted by descending score
 * then by tool name for deterministic output. */
extern sds edc_tool_search_query(struct edc_toolbox *tb, const char *query, size_t limit);

/* Tool registration for `tool_search`. */
extern void edc_tools_tool_search_register(struct edc_toolbox *tb);

#endif
