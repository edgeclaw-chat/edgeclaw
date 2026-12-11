#include "edc_mcp_project_parse.h"

#include "edc_project_config.h" /* EDC_PROJECT_* bits */
#include "edc_file_utils.h"     /* edc_path_join, edc_file_exists, edc_file_read */
#include "edc_path.h"
#include "log.h"
#include "sds.h"

#include <cJSON.h>
#include <stdlib.h>
#include <string.h>

/* Strip // line comments and /* block comments * / from JSONC, preserving comment-like text
 * inside strings. Returns a new NUL-terminated buffer (caller frees). */
static char *strip_jsonc(const char *in)
{
    if (!in)
        return NULL;
    size_t n = strlen(in);
    char *out = malloc(n + 1);
    if (!out)
        return NULL;
    size_t o = 0;
    bool in_string = false, escaped = false, line_comment = false, block_comment = false;
    for (size_t i = 0; i < n; i++)
    {
        char c = in[i];
        if (line_comment)
        {
            if (c == '\n')
            {
                line_comment = false;
                out[o++] = c;
            }
            continue;
        }
        if (block_comment)
        {
            if (c == '*' && i + 1 < n && in[i + 1] == '/')
            {
                block_comment = false;
                i++;
            }
            continue;
        }
        if (in_string)
        {
            out[o++] = c;
            if (escaped)
                escaped = false;
            else if (c == '\\')
                escaped = true;
            else if (c == '"')
                in_string = false;
            continue;
        }
        if (c == '"')
        {
            in_string = true;
            out[o++] = c;
        }
        else if (c == '/' && i + 1 < n && in[i + 1] == '/')
        {
            line_comment = true;
            i++;
        }
        else if (c == '/' && i + 1 < n && in[i + 1] == '*')
        {
            block_comment = true;
            i++;
        }
        else
            out[o++] = c;
    }
    out[o] = '\0';
    return out;
}

/* Normalise one server entry in place from a tool's dialect to EdgeClaw's:
 *   - pi/claude: "timeout" (seconds) -> "timeout_ms" (ms).
 *   - opencode: "command" is an array -> command=first element, args=rest;
 *               "type":"local" selects stdio; "disabled" -> enabled inverse.
 * cJSON object is mutated; borrowed. */
static void normalise_entry(cJSON *entry, unsigned tool_bit)
{
    if (!cJSON_IsObject(entry))
        return;
    if (tool_bit == EDC_PROJECT_OPENCODE)
    {
        cJSON *disabled = cJSON_GetObjectItem(entry, "disabled");
        cJSON_AddBoolToObject(entry, "enabled", !(disabled && cJSON_IsTrue(disabled)));
        cJSON *cmd = cJSON_GetObjectItem(entry, "command");
        if (cJSON_IsArray(cmd) && cJSON_GetArraySize(cmd) > 0)
        {
            /* Copy out BEFORE detaching the old array: cJSON_Add* on a duplicate key frees the
             * old value, so holding |cmd| across the add would read freed memory. */
            char *program = cJSON_IsString(cJSON_GetArrayItem(cmd, 0))
                                ? strdup(cJSON_GetArrayItem(cmd, 0)->valuestring)
                                : NULL;
            cJSON *args = cJSON_CreateArray();
            for (int i = 1; i < cJSON_GetArraySize(cmd); i++)
            {
                cJSON *a = cJSON_GetArrayItem(cmd, i);
                if (cJSON_IsString(a))
                    cJSON_AddItemToArray(args, cJSON_CreateString(a->valuestring));
            }
            cJSON_DeleteItemFromObject(entry, "command");
            if (program)
            {
                cJSON_AddStringToObject(entry, "command", program);
                free(program);
            }
            cJSON_AddItemToObject(entry, "args", args);
        }
        /* opencode remote servers use type:"remote" with url; pass url through as-is. */
    }
    /* pi, claude and opencode all express timeout in seconds; convert for the shared parser. */
    cJSON *timeout = cJSON_GetObjectItem(entry, "timeout");
    if (cJSON_IsNumber(timeout) && timeout->valuedouble > 0)
        cJSON_AddNumberToObject(entry, "timeout_ms", timeout->valuedouble * 1000);
}

/* Common: read |path| (optionally JSONC) and parse a servers object from |section| (NULL =
 * top-level "mcpServers"). */
static struct edc_mcp_config *load_section(const char *path, const char *section, bool jsonc,
                                           unsigned tool_bit, EdcError **error)
{
    if (!edc_file_exists(path))
        return NULL;
    sds content = edc_file_read(path, error);
    if (!content)
        return NULL;
    char *json = jsonc ? strip_jsonc(content) : NULL;
    const char *text = jsonc ? json : content;
    const char *err_at = NULL;
    cJSON *root = cJSON_ParseWithOpts(text, &err_at, 0);
    free(json);
    sdsfree(content);
    if (!root)
    {
        edc_error_set(error, EDC_ERR_INVAL, "project MCP config %s: parse error", path);
        return NULL;
    }
    cJSON *servers = section ? cJSON_GetObjectItem(root, section) : cJSON_GetObjectItem(root, "mcpServers");
    if (!cJSON_IsObject(servers))
    {
        cJSON_Delete(root);
        edc_error_set(error, EDC_ERR_INVAL, "project MCP config %s: missing '%s'",
                      path, section ? section : "mcpServers");
        return NULL;
    }
    for (cJSON *entry = servers->child; entry; entry = entry->next)
        normalise_entry(entry, tool_bit);
    struct edc_mcp_config *cfg = edc_mcp_config_parse_object(servers, error);
    cJSON_Delete(root);
    return cfg;
}

struct edc_mcp_config *edc_mcp_project_load(const char *workdir, unsigned tool_bit, EdcError **error)
{
    if (!workdir || !workdir[0])
        return NULL;
    char rel[256] = {0};
    const char *section = NULL;
    bool jsonc = false;
    switch (tool_bit)
    {
    case EDC_PROJECT_EDGECLAW:
        snprintf(rel, sizeof rel, ".edgeclaw/mcp.json");
        break;
    case EDC_PROJECT_PI:
        snprintf(rel, sizeof rel, ".pi/mcp.json");
        break;
    case EDC_PROJECT_CLAUDE:
        /* Claude Code reads the project-root .mcp.json first. */
        snprintf(rel, sizeof rel, ".mcp.json");
        break;
    case EDC_PROJECT_OPENCODE:
        /* Prefer .opencode/opencode.jsonc, then the root form; both use the "mcp" section. */
        snprintf(rel, sizeof rel, ".opencode/opencode.jsonc");
        section = "mcp";
        jsonc = true;
        break;
    default:
        return NULL;
    }
    sds path = edc_path_join(workdir, rel, NULL);
    if (!path)
        return NULL;
    struct edc_mcp_config *cfg = load_section(path, section, jsonc, tool_bit, error);
    /* opencode fallback to the non-jsonc root form. */
    if (!cfg && tool_bit == EDC_PROJECT_OPENCODE && !(error && *error))
    {
        sdsfree(path);
        path = edc_path_join(workdir, "opencode.json", NULL);
        jsonc = false;
        if (path)
            cfg = load_section(path, "mcp", false, tool_bit, error);
    }
    sdsfree(path);
    return cfg;
}

struct edc_project_server_list *edc_mcp_project_discover(const char *workdir)
{
    struct edc_project_server_list *list = calloc(1, sizeof(*list));
    if (!list || !workdir || !workdir[0])
        return list;
    static const unsigned kBits[] = {EDC_PROJECT_EDGECLAW, EDC_PROJECT_PI, EDC_PROJECT_OPENCODE, EDC_PROJECT_CLAUDE};
    for (size_t b = 0; b < sizeof(kBits) / sizeof(kBits[0]); b++)
    {
        EdcError *error = NULL;
        struct edc_mcp_config *cfg = edc_mcp_project_load(workdir, kBits[b], &error);
        if (error)
            edc_error_free(error);
        if (!cfg)
            continue;
        for (int i = 0; i < cfg->count; i++)
        {
            const char *name = cfg->servers[i].name;
            if (!name || !name[0])
                continue;
            list->items = realloc(list->items, (size_t)(list->count + 1) * sizeof(*list->items));
            if (!list->items)
                break;
            struct edc_project_server *item = &list->items[list->count++];
            item->tool_bit = kBits[b];
            item->name = sdsnew(name);
            item->key = sdscatprintf(sdsempty(), "%s/%s", edc_project_tool_name(kBits[b]), name);
        }
        edc_mcp_config_free(cfg);
    }
    return list;
}
