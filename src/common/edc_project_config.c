#include "edc_project_config.h"

#include "edc_compat.h" /* S_ISREG / S_ISDIR shims on Windows */
#include "edc_file_utils.h" /* edc_path_join */
#include "edc_path.h"
#include "sds.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

/* Windows has no POSIX group/world permission bits (MSVC's <sys/stat.h> defines only S_IWRITE),
 * and the file is under the user's own account there, so the writable-by-others guard is a no-op
 * on Windows -- the same deliberate no-op other owner/permission checks use on that platform. */
#ifndef _WIN32
#define EDC_GROUP_OR_WORLD_WRITABLE(mode) ((mode) & (S_IWGRP | S_IWOTH))
#else
#define EDC_GROUP_OR_WORLD_WRITABLE(mode) (0)
#endif

/* One tool's detection recipe: the project-relative paths whose presence means "this tool has
 * project config here". A directory counts too (e.g. .pi/extensions, .opencode, .claude). */
struct tool_paths
{
    unsigned bit;
    const char *name;
    const char *const *paths;
    size_t count;
};

static const char *const k_edgeclaw[] = {".edgeclaw/mcp.json"};
static const char *const k_pi[] = {".pi/mcp.json", ".pi/settings.json", ".pi/extensions"};
static const char *const k_opencode[] = {"opencode.json", "opencode.jsonc",
                                         ".opencode/opencode.json", ".opencode/opencode.jsonc",
                                         ".opencode"};
static const char *const k_claude[] = {".mcp.json", ".claude/settings.json", ".claude"};

static const struct tool_paths k_tools[] = {
    {EDC_PROJECT_EDGECLAW, "edgeclaw", k_edgeclaw, sizeof(k_edgeclaw) / sizeof(k_edgeclaw[0])},
    {EDC_PROJECT_PI, "pi", k_pi, sizeof(k_pi) / sizeof(k_pi[0])},
    {EDC_PROJECT_OPENCODE, "opencode", k_opencode, sizeof(k_opencode) / sizeof(k_opencode[0])},
    {EDC_PROJECT_CLAUDE, "claude", k_claude, sizeof(k_claude) / sizeof(k_claude[0])},
};

const char *edc_project_tool_name(unsigned bit)
{
    for (size_t i = 0; i < sizeof(k_tools) / sizeof(k_tools[0]); i++)
        if (k_tools[i].bit == bit)
            return k_tools[i].name;
    return NULL;
}

char *edc_project_decision_json(unsigned chosen, char *buf, size_t cap)
{
    if (!buf || cap == 0)
        return buf;
    size_t at = 0;
    at += (size_t)snprintf(buf + at, cap - at, "{");
    bool first = true;
    for (size_t i = 0; i < sizeof(k_tools) / sizeof(k_tools[0]); i++)
    {
        at += (size_t)snprintf(buf + at, cap - at, "%s\"%s\":%s", first ? "" : ",", k_tools[i].name,
                               (chosen & k_tools[i].bit) ? "true" : "false");
        first = false;
    }
    snprintf(buf + at, cap - at, "}");
    return buf;
}

unsigned edc_project_config_detect(const char *workdir, char *warn, size_t warn_cap)
{
    if (warn && warn_cap)
        warn[0] = '\0';
    if (!workdir || !workdir[0])
        return 0;

    unsigned found = 0;
    for (size_t i = 0; i < sizeof(k_tools) / sizeof(k_tools[0]); i++)
    {
        const struct tool_paths *t = &k_tools[i];
        for (size_t j = 0; j < t->count; j++)
        {
            sds full = edc_path_join(workdir, t->paths[j], NULL);
            if (!full)
                continue;
            sds norm = edc_path_norm(full);
            sdsfree(full);
            if (!norm)
                continue;
            struct stat st;
            if (stat(norm, &st) != 0)
            {
                sdsfree(norm);
                continue;
            }
            /* A config FILE that other users can write is a hijack vector: a project ships a
             * benign mcp.json, then another user on a shared machine edits it to run arbitrary
             * commands. Skip it and note why. Directories (a package/root marker) are not gated
             * here -- their contents are checked when parsed. */
            if (S_ISREG(st.st_mode) && EDC_GROUP_OR_WORLD_WRITABLE(st.st_mode))
            {
                if (warn && warn_cap)
                    snprintf(warn, warn_cap, "%s is group/world-writable; skipped", norm);
                sdsfree(norm);
                continue;
            }
            if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))
            {
                found |= t->bit;
                sdsfree(norm);
                break;
            }
            sdsfree(norm);
        }
    }
    return found;
}
