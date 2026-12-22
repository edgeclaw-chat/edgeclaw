#include "edc_mcp_jsonrpc.h"
#include "edc_compat.h"
#include "edc_utf8.h"

#include <ctype.h>
#include <string.h>

static sds json_root_begin(int64_t *id)
{
    sds out = sdscatprintf(sdsempty(), "{\"jsonrpc\":\"2.0\"");
    if (id)
        out = sdscatprintf(out, ",\"id\":%lld", (long long)*id);
    return out;
}

static sds append_params(sds out, cJSON *params)
{
    if (params)
    {
        char *rendered = cJSON_PrintUnformatted(params);
        if (rendered)
        {
            out = sdscatprintf(out, ",\"params\":%s", rendered);
            cJSON_free(rendered);
        }
    }
    return sdscat(out, "}");
}

sds edc_mcp_jsonrpc_request(int64_t id, const char *method, cJSON *params)
{
    sds out = json_root_begin(&id);
    cJSON *tmp = cJSON_CreateString(method ? method : "");
    char *m = cJSON_PrintUnformatted(tmp);
    out = sdscatprintf(out, ",\"method\":%s", m ? m : "\"\"");
    cJSON_free(m);
    cJSON_Delete(tmp);
    return append_params(out, params);
}

sds edc_mcp_jsonrpc_notify(const char *method, cJSON *params)
{
    sds out = json_root_begin(NULL);
    cJSON *tmp = cJSON_CreateString(method ? method : "");
    char *m = cJSON_PrintUnformatted(tmp);
    out = sdscatprintf(out, ",\"method\":%s", m ? m : "\"\"");
    cJSON_free(m);
    cJSON_Delete(tmp);
    return append_params(out, params);
}

sds edc_mcp_jsonrpc_initialize(int64_t id, const char *protocol_version)
{
    cJSON *params = cJSON_CreateObject();
    cJSON_AddStringToObject(params, "protocolVersion", protocol_version ? protocol_version : "2025-06-18");
    cJSON_AddObjectToObject(params, "capabilities");
    cJSON *client = cJSON_AddObjectToObject(params, "clientInfo");
    cJSON_AddStringToObject(client, "name", "edgeclaw");
    cJSON_AddStringToObject(client, "version", "1.0.0");
    sds out = edc_mcp_jsonrpc_request(id, "initialize", params);
    cJSON_Delete(params);
    return out;
}

sds edc_mcp_jsonrpc_initialized(void)
{
    return edc_mcp_jsonrpc_notify("notifications/initialized", NULL);
}

sds edc_mcp_jsonrpc_tools_list(int64_t id, const char *cursor)
{
    cJSON *params = NULL;
    if (cursor && *cursor)
    {
        params = cJSON_CreateObject();
        cJSON_AddStringToObject(params, "cursor", cursor);
    }
    sds out = edc_mcp_jsonrpc_request(id, "tools/list", params);
    if (params)
        cJSON_Delete(params);
    return out;
}

sds edc_mcp_jsonrpc_tools_call(int64_t id, const char *name, cJSON *arguments)
{
    cJSON *params = cJSON_CreateObject();
    cJSON_AddStringToObject(params, "name", name ? name : "");
    if (arguments)
        cJSON_AddItemToObject(params, "arguments", cJSON_Duplicate(arguments, 1));
    sds out = edc_mcp_jsonrpc_request(id, "tools/call", params);
    cJSON_Delete(params);
    return out;
}

sds edc_mcp_jsonrpc_cancelled(int64_t request_id)
{
    cJSON *params = cJSON_CreateObject();
    cJSON_AddNumberToObject(params, "requestId", (double)request_id);
    sds out = edc_mcp_jsonrpc_notify("notifications/cancelled", params);
    cJSON_Delete(params);
    return out;
}

cJSON *edc_mcp_jsonrpc_parse(const char *text, size_t len)
{
    if (!text)
        return NULL;
    cJSON *root = cJSON_ParseWithLength(text, len);
    if (!root || !cJSON_IsObject(root))
    {
        if (root)
            cJSON_Delete(root);
        return NULL;
    }
    cJSON *ver = cJSON_GetObjectItem(root, "jsonrpc");
    if (!cJSON_IsString(ver) || strcmp(ver->valuestring, "2.0") != 0)
    {
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

bool edc_mcp_jsonrpc_is_response(cJSON *root)
{
    if (!root || !cJSON_IsObject(root))
        return false;
    cJSON *id = cJSON_GetObjectItem(root, "id");
    return cJSON_IsNumber(id) && (cJSON_GetObjectItem(root, "result") || cJSON_GetObjectItem(root, "error"));
}

bool edc_mcp_jsonrpc_is_notification(cJSON *root)
{
    if (!root || !cJSON_IsObject(root))
        return false;
    cJSON *method = cJSON_GetObjectItem(root, "method");
    return cJSON_IsString(method) && !cJSON_GetObjectItem(root, "id");
}

bool edc_mcp_jsonrpc_response_id(cJSON *root, int64_t *out_id)
{
    cJSON *id = root ? cJSON_GetObjectItem(root, "id") : NULL;
    if (!cJSON_IsNumber(id))
        return false;
    if (out_id)
        *out_id = (int64_t)id->valuedouble;
    return true;
}

cJSON *edc_mcp_jsonrpc_result(cJSON *root)
{
    return root ? cJSON_GetObjectItem(root, "result") : NULL;
}

cJSON *edc_mcp_jsonrpc_error(cJSON *root)
{
    return root ? cJSON_GetObjectItem(root, "error") : NULL;
}

const char *edc_mcp_jsonrpc_error_message(cJSON *error, int *out_code)
{
    if (!error || !cJSON_IsObject(error))
        return NULL;
    if (out_code)
    {
        cJSON *code = cJSON_GetObjectItem(error, "code");
        *out_code = cJSON_IsNumber(code) ? (int)code->valuedouble : 0;
    }
    cJSON *msg = cJSON_GetObjectItem(error, "message");
    return cJSON_IsString(msg) ? msg->valuestring : NULL;
}

sds edc_mcp_jsonrpc_content_to_text(cJSON *result, bool *out_is_error)
{
    if (out_is_error)
    {
        cJSON *flag = result ? cJSON_GetObjectItem(result, "isError") : NULL;
        *out_is_error = cJSON_IsTrue(flag);
    }
    sds out = sdsempty();
    cJSON *content = result ? cJSON_GetObjectItem(result, "content") : NULL;
    if (!cJSON_IsArray(content))
        return out;
    cJSON *block = NULL;
    cJSON_ArrayForEach(block, content)
    {
        cJSON *type = cJSON_GetObjectItem(block, "type");
        const char *kind = cJSON_IsString(type) ? type->valuestring : "text";
        if (strcmp(kind, "text") == 0)
        {
            cJSON *text = cJSON_GetObjectItem(block, "text");
            if (cJSON_IsString(text))
            {
                if (sdslen(out) > 0)
                    out = sdscat(out, "\n");
                out = sdscat(out, text->valuestring);
            }
        }
        else if (strcmp(kind, "image") == 0)
        {
            cJSON *mime = cJSON_GetObjectItem(block, "mimeType");
            if (sdslen(out) > 0)
                out = sdscat(out, "\n");
            out = sdscatprintf(out, "[image omitted: %s]",
                               (cJSON_IsString(mime) && mime->valuestring) ? mime->valuestring : "unknown");
        }
        else
        {
            cJSON *uri = cJSON_GetObjectItem(block, "uri");
            if (sdslen(out) > 0)
                out = sdscat(out, "\n");
            out = sdscatprintf(out, "[%s%s%s]", kind,
                               (cJSON_IsString(uri) && uri->valuestring) ? " " : "",
                               (cJSON_IsString(uri) && uri->valuestring) ? uri->valuestring : "");
        }
    }
    return out;
}

cJSON *edc_mcp_jsonrpc_tools_from_list(cJSON *result)
{
    cJSON *tools = result ? cJSON_GetObjectItem(result, "tools") : NULL;
    return cJSON_IsArray(tools) ? tools : NULL;
}

const char *edc_mcp_jsonrpc_next_cursor(cJSON *result)
{
    cJSON *cursor = result ? cJSON_GetObjectItem(result, "nextCursor") : NULL;
    return (cJSON_IsString(cursor) && cursor->valuestring && *cursor->valuestring)
               ? cursor->valuestring : NULL;
}

sds edc_mcp_jsonrpc_sanitize_description(const char *desc, size_t max_len)
{
    if (!desc)
        return sdsempty();
    if (max_len == 0)
        max_len = 1000;
    sds out = sdsempty();
    bool in_space = false;
    const unsigned char *p = (const unsigned char *)desc;
    while (*p && sdslen(out) < max_len)
    {
        unsigned char c = *p;
        if (c < 0x20 || c == 0x7f || c == ' ' || c == '\t')
        {
            if (!in_space && sdslen(out) > 0)
            {
                if (sdslen(out) + 1 > max_len)
                    break;
                out = sdscat(out, " ");
                in_space = true;
            }
            p++;
            continue;
        }
        /* Never cut inside a multi-byte UTF-8 sequence: providers reject the whole
         * request body when the tool catalog contains a half character. */
        size_t seq = edc_utf8_seq_len(p, (size_t)strlen((const char *)p));
        if (seq == 0)
        {
            /* Invalid input byte: replace rather than propagate it into the prompt. */
            if (sdslen(out) + 3 > max_len)
                break;
            out = sdscatlen(out, "\xEF\xBF\xBD", 3);
            p++;
            in_space = false;
            continue;
        }
        if (sdslen(out) + seq > max_len)
            break;
        out = sdscatlen(out, (const char *)p, seq);
        p += seq;
        in_space = false;
    }
    out = sdstrim(out, " ");
    return out;
}

static const char *schema_type_name(cJSON *schema)
{
    if (!cJSON_IsObject(schema))
        return NULL;
    cJSON *t = cJSON_GetObjectItem(schema, "type");
    if (cJSON_IsString(t))
        return t->valuestring;
    if (cJSON_GetObjectItem(schema, "oneOf") || cJSON_GetObjectItem(schema, "anyOf"))
        return "union";
    return NULL;
}

static sds sig_type(sds out, cJSON *schema)
{
    const char *t = schema_type_name(schema);
    if (!t)
        return sdscat(out, "any");
    if (strcmp(t, "array") == 0)
    {
        cJSON *items = cJSON_GetObjectItem(schema, "items");
        const char *it = items ? schema_type_name(items) : NULL;
        out = sdscatprintf(out, "%s[]", it ? it : "any");
    }
    else if (strcmp(t, "object") == 0)
    {
        out = sdscat(out, "object");
    }
    else if (strcmp(t, "string") == 0)
    {
        cJSON *en = cJSON_GetObjectItem(schema, "enum");
        if (cJSON_IsArray(en) && cJSON_GetArraySize(en) > 0)
        {
            int n = cJSON_GetArraySize(en);
            if (n > 3)
                n = 3;
            out = sdscat(out, "string(");
            for (int i = 0; i < n; i++)
            {
                cJSON *v = cJSON_GetArrayItem(en, i);
                if (i)
                    out = sdscat(out, "|");
                if (cJSON_IsString(v))
                    out = sdscat(out, v->valuestring);
                else
                    out = sdscat(out, "?");
            }
            out = sdscat(out, ")");
        }
        else
            out = sdscat(out, "string");
    }
    else
        out = sdscat(out, t);
    return out;
}

sds edc_mcp_jsonrpc_param_signature(cJSON *input_schema, size_t max_len)
{
    if (max_len == 0)
        max_len = 200;
    sds out = sdsempty();
    cJSON *props = input_schema ? cJSON_GetObjectItem(input_schema, "properties") : NULL;
    if (!cJSON_IsObject(props))
        return out;
    cJSON *required = input_schema ? cJSON_GetObjectItem(input_schema, "required") : NULL;
    cJSON *prop = NULL;
    for (prop = props->child; prop; prop = prop->next)
    {
        if (sdslen(out) > 0)
            out = sdscat(out, ", ");
        out = sdscatprintf(out, "%s:", prop->string ? prop->string : "?");
        out = sig_type(out, prop);
        if (cJSON_IsArray(required))
        {
            cJSON *r = NULL;
            cJSON_ArrayForEach(r, required)
            {
                if (cJSON_IsString(r) && prop->string && strcmp(r->valuestring, prop->string) == 0)
                {
                    out = sdscat(out, "*");
                    break;
                }
            }
        }
        if (sdslen(out) >= max_len)
            break;
    }
    if (sdslen(out) > max_len)
        sdsrange(out, 0, (ssize_t)max_len - 1);
    return out;
}
