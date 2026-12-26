#include "edc_lua_plugin.h"
#include "edc_lua_task_api.h"
#include "edc_compat.h"
#include "edc_error.h"
#include "edc_list.h"
#include "edc_tool_params_json.h"
#include "edc_toolbox.h"
#include "edc_tools.h"
#include "log.h"
#include "utlist.h"
#include <cJSON.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EDC_LUA_GETTER_NAME "get_tool_name"
#define EDC_LUA_GETTER_DESC "get_tool_desc"
#define EDC_LUA_GETTER_PARAMS "get_tool_params"
#define EDC_LUA_EXEC_FN "tool_exec_fn"
#define EDC_LUA_MAX_SCHEMA_LEN (256u * 1024u)
#define EDC_LUA_MAX_JSON_DEPTH 16

static int edc_lua_openlibs(lua_State *L)
{
    luaL_openlibs(L);
    return 0;
}

static const char *edc_lua_plugin_err(lua_State *L)
{
    const char *msg = luaL_tolstring(L, -1, NULL);
    return msg ? msg : "(unknown Lua error)";
}

/* 调用无参契约函数，把返回值留在栈顶；失败时弹掉错误对象并返回 false。 */
static bool edc_lua_plugin_call_getter(lua_State *L, const char *name, const char *path)
{
    lua_getglobal(L, name);
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 1);
        log_warn("lua plugin %s: missing global function '%s'", path, name);
        return false;
    }
    if (lua_pcall(L, 0, 1, 0) != LUA_OK)
    {
        log_warn("lua plugin %s: %s() failed: %s", path, name, edc_lua_plugin_err(L));
        lua_pop(L, 2);
        return false;
    }
    return true;
}

/* 栈顶必须是非空字符串；拷贝成 sds 并弹掉，长度由 Lua 字符串本身决定。 */
static bool edc_lua_plugin_get_sds(lua_State *L, const char *name, const char *path, sds *out)
{
    *out = NULL;
    if (!lua_isstring(L, -1))
    {
        log_warn("lua plugin %s: %s() must return a string", path, name);
        lua_pop(L, 1);
        return false;
    }
    size_t len = 0;
    const char *s = lua_tolstring(L, -1, &len);
    if (!s || len == 0)
    {
        log_warn("lua plugin %s: %s() returned an empty string", path, name);
        lua_pop(L, 1);
        return false;
    }
    *out = sdsnewlen(s, len);
    lua_pop(L, 1);
    return *out != NULL;
}

static bool edc_lua_plugin_get_schema_str(lua_State *L, const char *path, sds *out)
{
    *out = NULL;
    if (!lua_isstring(L, -1))
    {
        log_warn("lua plugin %s: %s() must return a JSON Schema string", path, EDC_LUA_GETTER_PARAMS);
        lua_pop(L, 1);
        return false;
    }
    size_t len = 0;
    const char *s = lua_tolstring(L, -1, &len);
    if (!s || len == 0 || len > EDC_LUA_MAX_SCHEMA_LEN)
    {
        log_warn("lua plugin %s: %s() returned an empty or too-long schema", path, EDC_LUA_GETTER_PARAMS);
        lua_pop(L, 1);
        return false;
    }
    *out = sdsnewlen(s, len);
    lua_pop(L, 1);
    return *out != NULL;
}

static int edc_lua_plugin_ref_exec(lua_State *L, const char *path)
{
    lua_getglobal(L, EDC_LUA_EXEC_FN);
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 1);
        log_warn("lua plugin %s: missing global function '%s'", path, EDC_LUA_EXEC_FN);
        return LUA_NOREF;
    }
    return luaL_ref(L, LUA_REGISTRYINDEX);
}

/* ── JSON ↔ Lua 转换 ──────────────────────────────────────────────────────── */

static void lua_json_to_lua(lua_State *L, cJSON *node, int depth)
{
    if (depth > EDC_LUA_MAX_JSON_DEPTH || !node || cJSON_IsNull(node))
    {
        lua_pushnil(L);
        return;
    }
    if (cJSON_IsBool(node))
    {
        lua_pushboolean(L, cJSON_IsTrue(node));
        return;
    }
    if (cJSON_IsNumber(node))
    {
        lua_pushnumber(L, (lua_Number)node->valuedouble);
        return;
    }
    if (cJSON_IsString(node))
    {
        lua_pushstring(L, node->valuestring ? node->valuestring : "");
        return;
    }
    if (cJSON_IsArray(node))
    {
        lua_newtable(L);
        int index = 1;
        cJSON *item = NULL;
        cJSON_ArrayForEach(item, node)
        {
            lua_json_to_lua(L, item, depth + 1);
            lua_rawseti(L, -2, index++);
        }
        return;
    }
    if (cJSON_IsObject(node))
    {
        lua_newtable(L);
        cJSON *item = NULL;
        cJSON_ArrayForEach(item, node)
        {
            if (!item->string)
                continue;
            lua_json_to_lua(L, item, depth + 1);
            lua_setfield(L, -2, item->string);
        }
        return;
    }
    lua_pushnil(L);
}

static sds lua_value_to_sds(lua_State *L, int idx, int depth)
{
    if (depth > EDC_LUA_MAX_JSON_DEPTH)
        return sdsnew("(lua value too deep)");
    switch (lua_type(L, idx))
    {
    case LUA_TNIL:
        return sdsnew("");
    case LUA_TBOOLEAN:
        return sdsnew(lua_toboolean(L, idx) ? "true" : "false");
    case LUA_TNUMBER:
    case LUA_TSTRING: {
        size_t len = 0;
        const char *s = lua_tolstring(L, idx, &len);
        return s ? sdsnewlen(s, len) : sdsnew("");
    }
    case LUA_TTABLE: {
        cJSON *root = cJSON_CreateObject();
        lua_pushnil(L);
        while (lua_next(L, idx))
        {
            const char *key = lua_tostring(L, -2);
            sds value = lua_value_to_sds(L, -1, depth + 1);
            cJSON *parsed = cJSON_Parse(value ? value : "");
            if (!parsed)
                parsed = cJSON_CreateString(value ? value : "");
            cJSON_AddItemToObject(root, key ? key : "", parsed);
            sdsfree(value);
            lua_pop(L, 1);
        }
        char *printed = cJSON_PrintUnformatted(root);
        sds out = printed ? sdsnew(printed) : sdsnew("{}");
        cJSON_free(printed);
        cJSON_Delete(root);
        return out;
    }
    default:
        return sdscatprintf(sdsempty(), "(lua %s)", lua_typename(L, lua_type(L, idx)));
    }
}

/* ── 同步执行：lua_tool_exec 直接运行在 actor runner 线程 ─────────────────── */

static void lua_tool_exec(struct edc_toolbox_call_ctx *ctx, struct edc_tool *tool, cJSON *args,
                          void (*callback)(struct edc_toolbox_call_ctx *, sds, EdcError *))
{
    struct edc_lua_plugin *plugin = (tool && tool->priv) ? (struct edc_lua_plugin *)tool->priv : NULL;
    if (!plugin || !plugin->L || plugin->tool.exec_ref == LUA_NOREF)
    {
        EdcError *err = edc_error_new(EDC_ERR_FAILED, "lua tool: invalid plugin state");
        callback(ctx, NULL, err);
        return;
    }
    lua_State *L = plugin->L;
    int top = lua_gettop(L);
    struct edc_task *current_task = ctx ? ctx->task : NULL;

    edc_lua_task_api_set_current(L, current_task);
    lua_json_to_lua(L, args, 0);
    lua_rawgeti(L, LUA_REGISTRYINDEX, plugin->tool.exec_ref);
    lua_insert(L, -2);
    if (lua_pcall(L, 1, 1, 0) != LUA_OK)
    {
        const char *msg = luaL_tolstring(L, -1, NULL);
        EdcError *err = edc_error_new(EDC_ERR_FAILED, "lua tool failed: %s", msg ? msg : "unknown error");
        lua_pop(L, 2);
        lua_settop(L, top);
        edc_lua_task_api_set_current(L, NULL);
        callback(ctx, NULL, err);
        return;
    }
    sds result = lua_value_to_sds(L, -1, 0);
    lua_settop(L, top);
    edc_lua_task_api_set_current(L, NULL);
    callback(ctx, result, NULL);
}

static void lua_tool_priv_free(void *priv)
{
    (void)priv;
    /* tool->priv 指向 plugin，由 edc_lua_plugin_free 释放；这里不释放。 */
}

void edc_lua_plugin_free(struct edc_lua_plugin *plugin)
{
    if (!plugin)
        return;
    if (plugin->type == EDC_LUA_PLUGIN_TOOL)
    {
        if (plugin->tool.tool)
        {
            plugin->tool.tool->priv = NULL;
            plugin->tool.tool->priv_free_fn = NULL;
            edc_tool_free(plugin->tool.tool);
        }
        if (plugin->tool.name)
            sdsfree(plugin->tool.name);
        if (plugin->tool.desc)
            sdsfree(plugin->tool.desc);
    }
    if (plugin->L)
        lua_close(plugin->L);
    free(plugin);
}

struct edc_lua_plugin *edc_lua_load_tool_plugin(const char *path, struct edc_scheduler *sched)
{
    struct edc_lua_plugin *plugin = NULL;
    struct edc_tool_param *params = NULL;
    struct edc_tool *tool = NULL;
    sds name = NULL;
    sds desc = NULL;
    sds schema_str = NULL;
    cJSON *schema = NULL;

    if (!path || !*path)
    {
        log_warn("lua plugin: empty plugin path");
        return NULL;
    }

    lua_State *L = luaL_newstate();
    if (!L)
    {
        log_error("luaL_newstate failed: out of memory");
        return NULL;
    }
    lua_pushcfunction(L, edc_lua_openlibs);
    if (lua_pcall(L, 0, 0, 0) != LUA_OK)
    {
        log_error("lua plugin %s: luaL_openlibs failed: %s", path, edc_lua_plugin_err(L));
        goto error_exit;
    }
    edc_lua_task_api_register(L, sched);
    if (luaL_loadfilex(L, path, NULL) != LUA_OK)
    {
        log_warn("lua plugin %s: load failed: %s", path, edc_lua_plugin_err(L));
        goto error_exit;
    }
    if (lua_pcall(L, 0, 0, 0) != LUA_OK)
    {
        log_warn("lua plugin %s: exec failed: %s", path, edc_lua_plugin_err(L));
        goto error_exit;
    }
    lua_settop(L, 0);

    if (!edc_lua_plugin_call_getter(L, EDC_LUA_GETTER_NAME, path) ||
        !edc_lua_plugin_get_sds(L, EDC_LUA_GETTER_NAME, path, &name))
        goto error_exit;
    if (!edc_lua_plugin_call_getter(L, EDC_LUA_GETTER_DESC, path) ||
        !edc_lua_plugin_get_sds(L, EDC_LUA_GETTER_DESC, path, &desc))
        goto error_exit;
    if (!edc_lua_plugin_call_getter(L, EDC_LUA_GETTER_PARAMS, path) ||
        !edc_lua_plugin_get_schema_str(L, path, &schema_str))
        goto error_exit;

    schema = cJSON_Parse(schema_str);
    if (!schema)
    {
        log_warn("lua plugin %s: %s() returned invalid JSON", path, EDC_LUA_GETTER_PARAMS);
        goto error_exit;
    }
    {
        char *canonical = cJSON_PrintUnformatted(schema);
        params = edc_tool_params_from_json(canonical ? canonical : schema_str, path);
        cJSON_free(canonical);
    }
    if (!params)
        goto error_exit;

    int exec_ref = edc_lua_plugin_ref_exec(L, path);
    if (exec_ref == LUA_NOREF)
        goto error_exit;

    plugin = calloc(1, sizeof(*plugin));
    if (!plugin)
    {
        log_error("lua plugin %s: out of memory", path);
        luaL_unref(L, LUA_REGISTRYINDEX, exec_ref);
        goto error_exit;
    }
    plugin->type = EDC_LUA_PLUGIN_TOOL;
    plugin->L = L;
    plugin->tool.name = name;
    plugin->tool.desc = desc;
    plugin->tool.exec_ref = exec_ref;
    plugin->tool.params = params;
    plugin->tool.tb = NULL;

    tool = edc_tool_new(name, desc, params, lua_tool_exec);
    if (!tool)
    {
        log_error("lua plugin %s: edc_tool_new failed", path);
        goto error_exit;
    }
    tool->priv = plugin;
    tool->priv_free_fn = lua_tool_priv_free;
    plugin->tool.tool = tool;
    name = NULL;
    desc = NULL;
    params = NULL;
    cJSON_Delete(schema);
    schema = NULL;
    sdsfree(schema_str);
    schema_str = NULL;
    return plugin;

error_exit:
    if (tool)
    {
        tool->priv = NULL;
        tool->priv_free_fn = NULL;
        edc_tool_free(tool);
    }
    if (params)
    {
        struct edc_tool_param *p, *tmp;
        LL_FOREACH_SAFE(params, p, tmp)
        {
            LL_DELETE(params, p);
            edc_tool_param_free(p);
        }
    }
    if (plugin)
    {
        if (plugin->tool.name)
            sdsfree(plugin->tool.name);
        if (plugin->tool.desc)
            sdsfree(plugin->tool.desc);
        free(plugin);
    }
    lua_close(L);
    L = NULL;
    if (name)
        sdsfree(name);
    if (desc)
        sdsfree(desc);
    if (schema)
        cJSON_Delete(schema);
    if (schema_str)
        sdsfree(schema_str);
    return NULL;
}
