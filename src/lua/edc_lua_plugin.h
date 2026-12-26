#ifndef __EDC_LUA_PLUGIN_H__
#define __EDC_LUA_PLUGIN_H__

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"
#include "sds.h"

typedef enum
{
    EDC_LUA_PLUGIN_TOOL = 0,
    EDC_LUA_PLUGIN_END
} edc_lua_plugin_type;

struct edc_tool;
struct edc_toolbox;
struct edc_tool_param;
struct edc_scheduler;

struct edc_lua_plugin
{
    edc_lua_plugin_type type;
    lua_State *L;                       /* 仅由 actor runner 线程访问 */
    union
    {
        struct
        {
            sds name;                       /* get_tool_name() */
            sds desc;                       /* get_tool_desc() */
            int exec_ref;                   /* tool_exec_fn 在 LUA_REGISTRYINDEX 的引用 */
            struct edc_tool_param *params;  /* get_tool_params() 翻译出的参数声明链表 */
            struct edc_toolbox *tb;
            struct edc_tool *tool;          /* 已构造完成，可直接 edc_toolbox_register() */
        } tool;
    };
};

/* 加载单个 tool 插件脚本，构造 struct edc_tool 并设置 plugin->tool.tool。
 * 插件的 lua_State 由 actor runner 线程独占；tool_exec_fn 同步执行，插件应保持短小。
 * 失败返回 NULL；成功返回 plugin（tool.tb 待注册时填充）。 */
struct edc_lua_plugin *edc_lua_load_tool_plugin(const char *path, struct edc_scheduler *sched);

/* 释放 plugin 及持有的 lua_State。若 tool 已注册进 toolbox，请先 edc_toolbox_unregister()。 */
void edc_lua_plugin_free(struct edc_lua_plugin *plugin);

#endif
