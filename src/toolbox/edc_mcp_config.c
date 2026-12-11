#include "edc_mcp_config.h"
#include "edc_compat.h"
#include "edc_error.h"
#include "edc_file_utils.h"
#include "edc_path.h"
#include "log.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* ── $VAR expansion ──────────────────────────────────────────────────────── */

sds edc_mcp_expand_env(const char *value, EdcError **error)
{
    if (!value)
        return sdsempty();
    sds out = sdsempty();
    const char *p = value;
    while (*p)
    {
        if (*p != '$')
        {
            out = sdscatlen(out, p, 1);
            p++;
            continue;
        }
        /* '$' at end, or not followed by a name start: keep literal. */
        if (!p[1] || (!isalpha((unsigned char)p[1]) && p[1] != '_' && p[1] != '{'))
        {
            out = sdscat(out, "$");
            p++;
            continue;
        }
        const char *name_start = p + 1;
        const char *end = name_start;
        bool braced = false;
        if (*end == '{')
        {
            braced = true;
            end++;
            name_start = end;
            while (*end && *end != '}')
                end++;
            if (*end != '}')
            {
                /* Unterminated ${...: emit the '$' literally and let the rest be copied as
                 * ordinary characters on the following iterations. */
                out = sdscat(out, "$");
                p++;
                continue;
            }
        }
        else
        {
            while (*end && (isalnum((unsigned char)*end) || *end == '_'))
                end++;
        }
        if (end == name_start)
        {
            out = sdscat(out, "$");
            p++;
            continue;
        }
        size_t name_len = (size_t)(end - name_start);
        char *name = malloc(name_len + 1);
        if (!name)
        {
            sdsfree(out);
            edc_error_set(error, EDC_ERR_FAILED, "out of memory expanding $VAR");
            return NULL;
        }
        memcpy(name, name_start, name_len);
        name[name_len] = '\0';
        const char *replacement = getenv(name);
        if (!replacement)
        {
            sdsfree(out);
            edc_error_set(error, EDC_ERR_INVAL, "environment variable '%s' is not set", name);
            free(name);
            return NULL;
        }
        out = sdscat(out, replacement);
        free(name);
        p = braced ? (end + (*end == '}' ? 1 : 0)) : end;
    }
    return out;
}

/* Expand $VAR in every string value of a JSON object or array (recursively one level for
 * arrays of strings). Returns true on success; on failure sets error and leaves *out NULL. */
static bool expand_json_strings(cJSON *node, EdcError **error)
{
    if (!node)
        return true;
    if (cJSON_IsArray(node))
    {
        cJSON *item = NULL;
        cJSON_ArrayForEach(item, node)
        {
            if (!cJSON_IsString(item))
                continue;
            sds v = edc_mcp_expand_env(item->valuestring, error);
            if (!v)
                return false;
            /* cJSON_SetValuestring replaces the owned value in place. */
            cJSON_SetValuestring(item, v);
            sdsfree(v);
        }
        return true;
    }
    if (cJSON_IsObject(node))
    {
        cJSON *field = NULL;
        cJSON_ArrayForEach(field, node)
        {
            if (!cJSON_IsString(field))
                continue;
            sds v = edc_mcp_expand_env(field->valuestring, error);
            if (!v)
                return false;
            cJSON_SetValuestring(field, v);
            sdsfree(v);
        }
    }
    return true;
}

/* ── server entry parsing ────────────────────────────────────────────────── */

static void server_cfg_free(struct edc_mcp_server_cfg *s)
{
    sdsfree(s->name);
    sdsfree(s->url);
    sdsfree(s->command);
    if (s->args)
        cJSON_Delete(s->args);
    if (s->headers)
        cJSON_Delete(s->headers);
    if (s->env)
        cJSON_Delete(s->env);
}

void edc_mcp_config_free(struct edc_mcp_config *cfg)
{
    if (!cfg)
        return;
    for (int i = 0; i < cfg->count; i++)
        server_cfg_free(&cfg->servers[i]);
    free(cfg->servers);
    free(cfg);
}

/* Read a string field, expanding $VAR. Returns false on failure (missing env). */
static bool read_string(cJSON *obj, const char *key, sds *out, EdcError **error)
{
    cJSON *v = cJSON_GetObjectItem(obj, key);
    if (!cJSON_IsString(v))
        return true; /* absent: leave NULL */
    *out = edc_mcp_expand_env(v->valuestring, error);
    return *out != NULL;
}

static bool parse_server(const char *name, cJSON *entry, struct edc_mcp_server_cfg *out,
                         EdcError **error)
{
    memset(out, 0, sizeof(*out));
    out->enabled = true;
    out->timeout_ms = 15000;
    out->exposure = EDC_MCP_EXPOSURE_DEFERRED;
    out->name = sdsnew(name);

    if (!cJSON_IsObject(entry))
    {
        edc_error_set(error, EDC_ERR_INVAL, "MCP server '%s': entry must be an object", name);
        return false;
    }
    cJSON *enabled = cJSON_GetObjectItem(entry, "enabled");
    if (enabled && cJSON_IsBool(enabled))
        out->enabled = cJSON_IsTrue(enabled);
    cJSON *timeout = cJSON_GetObjectItem(entry, "timeout_ms");
    if (timeout && cJSON_IsNumber(timeout) && timeout->valuedouble > 0)
        out->timeout_ms = (int)timeout->valuedouble;

    cJSON *exposure = cJSON_GetObjectItem(entry, "exposure");
    if (exposure && cJSON_IsString(exposure))
    {
        if (strcmp(exposure->valuestring, "direct") == 0)
            out->exposure = EDC_MCP_EXPOSURE_DIRECT;
        else if (strcmp(exposure->valuestring, "deferred") != 0)
        {
            edc_error_set(error, EDC_ERR_INVAL, "MCP server '%s': unknown exposure '%s'", name,
                          exposure->valuestring);
            return false;
        }
    }

    cJSON *url = cJSON_GetObjectItem(entry, "url");
    cJSON *command = cJSON_GetObjectItem(entry, "command");
    bool has_url = cJSON_IsString(url);
    bool has_cmd = cJSON_IsString(command);
    if (has_url == has_cmd)
    {
        edc_error_set(error, EDC_ERR_INVAL,
                      "MCP server '%s': exactly one of url (HTTP) or command (stdio) is required", name);
        return false;
    }
    if (has_url)
    {
        out->transport = EDC_MCP_TRANSPORT_HTTP;
        if (!read_string(entry, "url", &out->url, error))
            return false;
        cJSON *headers = cJSON_GetObjectItem(entry, "headers");
        if (headers)
        {
            if (!cJSON_IsObject(headers))
            {
                edc_error_set(error, EDC_ERR_INVAL, "MCP server '%s': headers must be an object", name);
                return false;
            }
            out->headers = cJSON_Duplicate(headers, 1);
            if (!out->headers || !expand_json_strings(out->headers, error))
                return false;
        }
    }
    else
    {
        out->transport = EDC_MCP_TRANSPORT_STDIO;
        if (!read_string(entry, "command", &out->command, error))
            return false;
        cJSON *args = cJSON_GetObjectItem(entry, "args");
        if (args)
        {
            if (!cJSON_IsArray(args))
            {
                edc_error_set(error, EDC_ERR_INVAL, "MCP server '%s': args must be an array", name);
                return false;
            }
            out->args = cJSON_Duplicate(args, 1);
            if (!out->args || !expand_json_strings(out->args, error))
                return false;
            /* Every arg must be a string. */
            cJSON *item = NULL;
            cJSON_ArrayForEach(item, out->args)
            {
                if (!cJSON_IsString(item))
                {
                    edc_error_set(error, EDC_ERR_INVAL, "MCP server '%s': args must all be strings", name);
                    return false;
                }
            }
        }
        cJSON *env = cJSON_GetObjectItem(entry, "env");
        if (env)
        {
            if (!cJSON_IsObject(env))
            {
                edc_error_set(error, EDC_ERR_INVAL, "MCP server '%s': env must be an object", name);
                return false;
            }
            out->env = cJSON_Duplicate(env, 1);
            if (!out->env || !expand_json_strings(out->env, error))
                return false;
        }
    }
    return true;
}

struct edc_mcp_config *edc_mcp_config_load(const char *edc_home, EdcError **error)
{
    if (!edc_home)
        return NULL;
    sds path = edc_path_join(edc_home, "mcp.json", NULL);
    /* The user-level file may hold credentials in headers/env; 0600 is the right mode. */
    if (edc_file_exists(path) && !edc_file_restrict_owner(path))
        log_warn("mcp: cannot restrict mcp.json to its owner");
    struct edc_mcp_config *cfg = edc_mcp_config_load_path(path, error);
    sdsfree(path);
    return cfg;
}

struct edc_mcp_config *edc_mcp_config_load_path(const char *path, EdcError **error)
{
    if (!path || !path[0])
        return NULL;
    /* A missing file is the normal case (no MCP servers configured), not an error. */
    if (!edc_file_exists(path))
        return NULL;
    sds content = edc_file_read(path, error);
    if (!content)
    {
        log_warn("mcp: cannot read %s: %s", path, (error && *error) ? (*error)->message : "unknown");
        if (error && *error)
        {
            edc_error_free(*error);
            *error = NULL;
        }
        return NULL;
    }

    /* cJSON_GetErrorPtr() points INTO |content|, so it must never be formatted after the
     * buffer is freed. Capture the offending byte's offset first, then release the buffer. */
    const char *err_at = NULL;
    cJSON *root = cJSON_ParseWithOpts(content, &err_at, 0);
    size_t err_off = err_at ? (size_t)(err_at - content) : 0;
    sdsfree(content);
    if (!root)
    {
        edc_error_set(error, EDC_ERR_INVAL, "mcp.json: parse error near byte %zu", err_off);
        return NULL;
    }
    cJSON *servers = cJSON_GetObjectItem(root, "mcpServers");
    if (!cJSON_IsObject(servers))
    {
        cJSON_Delete(root);
        edc_error_set(error, EDC_ERR_INVAL, "mcp.json: missing 'mcpServers' object");
        return NULL;
    }

    struct edc_mcp_config *cfg = edc_mcp_config_parse_object(servers, error);
    cJSON_Delete(root);
    return cfg;
}

struct edc_mcp_config *edc_mcp_config_parse_object(cJSON *servers, EdcError **error)
{
    if (!cJSON_IsObject(servers))
    {
        edc_error_set(error, EDC_ERR_INVAL, "missing 'mcpServers' object");
        return NULL;
    }

    struct edc_mcp_config *cfg = calloc(1, sizeof(*cfg));
    if (!cfg)
    {
        edc_error_set(error, EDC_ERR_FAILED, "mcp.json: out of memory");
        return NULL;
    }
    int n = cJSON_GetArraySize(servers);
    cfg->servers = calloc((size_t)(n > 0 ? n : 1), sizeof(*cfg->servers));
    if (!cfg->servers)
    {
        free(cfg);
        edc_error_set(error, EDC_ERR_FAILED, "mcp.json: out of memory");
        return NULL;
    }
    int parsed = 0;
    cJSON *entry = servers->child;
    while (entry)
    {
        if (!parse_server(entry->string ? entry->string : "", entry, &cfg->servers[parsed], error))
        {
            /* One bad server entry invalidates the load: a partial config would silently
             * omit a server the user expects. The caller logs and runs with no MCP. */
            for (int i = 0; i < parsed; i++)
                server_cfg_free(&cfg->servers[i]);
            free(cfg->servers);
            free(cfg);
                return NULL;
        }
        parsed++;
        cfg->count = parsed;
        entry = entry->next;
    }
    return cfg;
}
