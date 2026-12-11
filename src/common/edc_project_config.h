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

/* Stable tool id for an enum bit, or NULL. Used as the JSON key in the session decision. */
const char *edc_project_tool_name(unsigned bit);

/* Render the persisted decision JSON for a set of chosen tool bits: every known tool gets a key,
 * true when chosen, false otherwise, e.g. {"edgeclaw":true,"pi":false,...}. |buf| must hold at
 * least 128 bytes. Returns |buf|. */
char *edc_project_decision_json(unsigned chosen, char *buf, size_t cap);

#endif /* __EDC_PROJECT_CONFIG_H__ */
