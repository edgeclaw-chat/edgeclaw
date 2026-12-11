#ifndef __EDC_PROJECT_CONFIG_H__
#define __EDC_PROJECT_CONFIG_H__

/* Detection of project-level agent configuration in a session's workdir.
 *
 * This module ONLY stats paths -- it never parses a config file, spawns a process, or
 * registers a tool. Parsing and connecting happen after the user explicitly opts in (the
 * project-MCP dialog). Keeping detection separate from loading is what makes the
 * "no execution before approval" rule testable.
 *
 * Tool ids are fixed so they can be used as keys in the session's persisted decision JSON. */
#include "sds.h"

#include <stdbool.h>
#include <stddef.h>

enum
{
    EDC_PROJECT_EDGECLAW = 1u << 0,
    EDC_PROJECT_PI       = 1u << 1,
    EDC_PROJECT_OPENCODE = 1u << 2,
    EDC_PROJECT_CLAUDE   = 1u << 3,
};

/* Which tools have project config in |workdir|. Returns 0 when none. An individual tool whose
 * config file exists but is group/world-writable is skipped and reported through |warn| (may be
 * NULL), so a hostile writable file cannot be loaded -- but its mere presence is otherwise not
 * enough to execute anything. */
unsigned edc_project_config_detect(const char *workdir, char *warn, size_t warn_cap);

/* Stable tool id for an enum bit, or NULL. */
const char *edc_project_tool_name(unsigned bit);

/* One discovered MCP server in a project config. |key| is "tool/name" and is the stable key used
 * in the persisted decision JSON (two tools can both have a server named "filesystem"); |name|
 * is the bare server name for display. Both owned by the list. */
struct edc_project_server
{
    unsigned tool_bit;
    sds key;  /* "edgeclaw/everything" */
    sds name; /* "everything" */
};

/* Owned list of discovered project servers. */
struct edc_project_server_list
{
    struct edc_project_server *items;
    int count;
};

void edc_project_server_list_free(struct edc_project_server_list *list);

/* Build the decision JSON for a set of selected server keys. |selected| is a NULL-terminated
 * array of keys (tool/name); every key known to |discovered| gets true when selected, false
 * otherwise, e.g. {"edgeclaw/everything":true,"pi/filesystem":false}. |buf| should be 512 bytes.
 * Returns |buf|. */
char *edc_project_decision_json(const struct edc_project_server_list *discovered,
                                const char *const *selected, char *buf, size_t cap);

/* Parse the decision JSON previously written by edc_project_decision_json: for each discovered
 * key, set checked[i] when the JSON has that key true. Returns the number of checked keys. */
int edc_project_decision_parse(const struct edc_project_server_list *discovered, const char *json,
                               bool *checked);

#endif /* __EDC_PROJECT_CONFIG_H__ */
