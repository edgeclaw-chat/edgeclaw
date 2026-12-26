#include "edc_tool_params_json.h"
#include "edc_compat.h"
#include "edc_list.h"
#include "edc_param_types.h"
#include "log.h"
#include "utlist.h"
#include <cJSON.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EDC_PARAM_JSON_MAX_DEPTH 16

static const char *edc_lua_json_str(cJSON *obj, const char *key)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    return (item && cJSON_IsString(item)) ? item->valuestring : NULL;
}

static bool edc_lua_json_int(cJSON *obj, const char *key, int64_t *out, int64_t dflt)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    *out = dflt;
    if (!item || cJSON_IsNull(item))
        return true;
    if (!cJSON_IsNumber(item) || item->valuedouble != (double)(int64_t)item->valuedouble)
        return false;
    *out = (int64_t)item->valuedouble;
    return true;
}

static struct edc_param_type *edc_lua_parse_type(cJSON *obj, const char *path, int depth)
{
    if (depth > EDC_PARAM_JSON_MAX_DEPTH || !obj || !cJSON_IsObject(obj))
    {
        log_warn("tool params %s: invalid or too-deep parameter schema", path);
        return NULL;
    }
    const char *type = edc_lua_json_str(obj, "type");
    const char *desc = edc_lua_json_str(obj, "description");
    char *desc_copy = desc ? strdup(desc) : strdup("");
    if (!desc_copy)
        return NULL;

    struct edc_param_type *pt = NULL;

    if (type && strcmp(type, "integer") == 0)
    {
        int64_t min, max;
        if (edc_lua_json_int(obj, "minimum", &min, INT64_MIN) &&
            edc_lua_json_int(obj, "maximum", &max, INT64_MAX) && min <= max)
            pt = edc_param_int_type(desc_copy, min, max);
        else
            log_warn("tool params %s: invalid integer minimum/maximum", path);
        free(desc_copy);
        return pt;
    }

    if (type && strcmp(type, "boolean") == 0)
    {
        pt = edc_param_bool_type(desc_copy);
        free(desc_copy);
        return pt;
    }

    if (type && strcmp(type, "string") == 0)
    {
        pt = edc_param_str_type(desc_copy, NULL);
        cJSON *enums = cJSON_GetObjectItemCaseSensitive(obj, "enum");
        if (enums && !cJSON_IsArray(enums))
            goto fail;
        if (enums && cJSON_GetArraySize(enums) > 0)
        {
            int n = cJSON_GetArraySize(enums);
            pt->str.enums = EDC_NEW(sds, n);
            if (!pt->str.enums)
                goto fail;
            for (int i = 0; i < n; i++)
            {
                cJSON *e = cJSON_GetArrayItem(enums, i);
                if (!e || !cJSON_IsString(e))
                {
                    pt->str.n = i;
                    goto fail;
                }
                pt->str.enums[i] = sdsnew(e->valuestring);
            }
            pt->str.n = n;
        }
        free(desc_copy);
        return pt;
    }

    if (type && strcmp(type, "array") == 0)
    {
        cJSON *items = cJSON_GetObjectItemCaseSensitive(obj, "items");
        struct edc_param_type *item = edc_lua_parse_type(items, path, depth + 1);
        if (!item)
            goto fail;
        pt = edc_param_array_type(desc_copy, item);
        if (!pt)
            edc_param_type_free(item);
        free(desc_copy);
        return pt;
    }

    if (type && strcmp(type, "object") == 0)
    {
        cJSON *properties = cJSON_GetObjectItemCaseSensitive(obj, "properties");
        cJSON *required = cJSON_GetObjectItemCaseSensitive(obj, "required");
        struct edc_param_object_property *props = NULL;
        int n = 0;

        if (required && !cJSON_IsArray(required))
            goto fail;
        if (properties && !cJSON_IsObject(properties))
            goto fail;

        if (properties && properties->child)
        {
            cJSON *prop = properties->child;
            while (prop)
            {
                if (!prop->string)
                    goto obj_fail;
                struct edc_param_object_property *grown =
                    realloc(props, (size_t)(n + 1) * sizeof(*props));
                if (!grown)
                    goto obj_fail;
                props = grown;
                memset(&props[n], 0, sizeof(props[n]));
                props[n].name = sdsnew(prop->string);
                props[n].type = edc_lua_parse_type(prop, path, depth + 1);
                if (!props[n].type)
                {
                    n++;
                    goto obj_fail;
                }
                n++;
                prop = prop->next;
            }
        }
        if (required)
        {
            cJSON *req = NULL;
            cJSON_ArrayForEach(req, required)
            {
                if (!req || !cJSON_IsString(req))
                    goto obj_fail;
                for (int i = 0; i < n; i++)
                    if (strcmp(props[i].name, req->valuestring) == 0)
                        props[i].required = true;
            }
        }
        pt = edc_param_object_type(desc_copy, props, n);
        if (!pt)
            goto obj_fail;
        /* edc_param_object_type 复制 name 但接管 type 指针所有权，这里只释放临时 name 与数组。 */
        for (int i = 0; i < n; i++)
            sdsfree(props[i].name);
        free(props);
        free(desc_copy);
        return pt;

    obj_fail:
        for (int i = 0; i < n; i++)
        {
            if (props[i].name)
                sdsfree(props[i].name);
            if (props[i].type)
                edc_param_type_free(props[i].type);
        }
        free(props);
        goto fail;
    }

    log_warn("tool params %s: unknown parameter type '%s'", path, type ? type : "(nil)");
    free(desc_copy);
    return NULL;

fail:
    if (pt)
        edc_param_type_free(pt);
    free(desc_copy);
    return NULL;
}

struct edc_tool_param *edc_tool_params_from_json(const char *json_schema, const char *context)
{
    const char *path = context && *context ? context : "(tool)";
    if (!json_schema || !*json_schema)
    {
        log_warn("tool params %s: empty JSON schema", path);
        return NULL;
    }
    cJSON *schema = cJSON_Parse(json_schema);
    if (!schema)
    {
        log_warn("tool params %s: invalid JSON schema", path);
        return NULL;
    }

    struct edc_tool_param *head = NULL;
    const char *type = edc_lua_json_str(schema, "type");
    cJSON *properties = cJSON_GetObjectItemCaseSensitive(schema, "properties");
    cJSON *required = cJSON_GetObjectItemCaseSensitive(schema, "required");
    if (!type || strcmp(type, "object") != 0 || !properties || !cJSON_IsObject(properties) ||
        (required && !cJSON_IsArray(required)))
    {
        log_warn("tool params %s: schema root must be object with properties", path);
        goto fail;
    }

    cJSON *prop = NULL;
    cJSON_ArrayForEach(prop, properties)
    {
        if (!prop->string)
            goto fail;
        struct edc_param_type *pt = edc_lua_parse_type(prop, path, 0);
        if (!pt)
            goto fail;
        struct edc_tool_param *param = edc_tool_param_new(prop->string, pt, false);
        if (required)
        {
            cJSON *req = NULL;
            cJSON_ArrayForEach(req, required)
            {
                if (req && cJSON_IsString(req) && strcmp(prop->string, req->valuestring) == 0)
                    param->required = true;
            }
        }
        EDC_LL_APPEND(struct edc_tool_param, head, param);
    }
    if (!head)
    {
        log_warn("tool params %s: schema declared no parameters", path);
        goto fail;
    }
    cJSON_Delete(schema);
    return head;

fail:
    {
        struct edc_tool_param *p, *tmp;
        LL_FOREACH_SAFE(head, p, tmp)
        {
            LL_DELETE(head, p);
            edc_tool_param_free(p);
        }
    }
    cJSON_Delete(schema);
    return NULL;
}

struct edc_tool *edc_tool_new_json(const char *name, const char *desc, const char *json_schema,
                                   edc_tool_exec_async_fn exec)
{
    struct edc_tool_param *params = edc_tool_params_from_json(json_schema, name);
    if (!params)
        return NULL;
    return edc_tool_new(name, desc, params, exec);
}
