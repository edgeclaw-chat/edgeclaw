#include "edc_lua_task_api.h"
#include "lauxlib.h"
#include "uthash.h"
#include "utlist.h"
#include "edc_scheduler.h"
#include "edc_state_store.h"
#include "edc_session.h"
#include "edc_session_manager.h"
#include "edc_task.h"
#include "edc_task_group.h"
#include "edc_task_types.h"
#include <stdio.h>
#include <string.h>

/* ── 只读快照：cJSON 构建 ─────────────────────────────────────────────────── */

static void json_add_int_str(cJSON *obj, const char *key, int64_t v)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%" PRId64, v);
    cJSON_AddStringToObject(obj, key, buf);
}

static cJSON *task_to_json(const struct edc_task *t)
{
    if (!t)
        return cJSON_CreateNull();
    cJSON *o = cJSON_CreateObject();
    json_add_int_str(o, "task_id", t->task_id);
    json_add_int_str(o, "group_id", t->group_id);
    json_add_int_str(o, "session_id", t->session_id);
    cJSON_AddStringToObject(o, "description", t->description ? t->description : "");
    cJSON_AddStringToObject(o, "raw_input", t->raw_input ? t->raw_input : "");
    cJSON_AddStringToObject(o, "step", edc_task_step_name(t->step));
    cJSON_AddStringToObject(o, "life", edc_task_life_name(t->life));
    cJSON_AddStringToObject(o, "sink", edc_task_sink_name(t->sink));
    cJSON_AddStringToObject(o, "state", edc_task_state_str(t));
    cJSON_AddBoolToObject(o, "is_group_leader", t->is_group_leader != 0);
    cJSON_AddBoolToObject(o, "is_background", t->is_background);
    cJSON_AddBoolToObject(o, "tool_only", t->tool_only);
    cJSON_AddNumberToObject(o, "llm_rounds", (double)t->llm_rounds);
    cJSON_AddNumberToObject(o, "tokens_prompt", (double)t->tokens_prompt);
    cJSON_AddNumberToObject(o, "tokens_completion", (double)t->tokens_completion);
    cJSON_AddNumberToObject(o, "tokens_total", (double)t->tokens_total);
    cJSON_AddNumberToObject(o, "tokens_cached", (double)t->tokens_cached);
    cJSON_AddNumberToObject(o, "deps_total", (double)t->deps_total);
    cJSON_AddNumberToObject(o, "deps_completed", (double)t->deps_completed);
    cJSON_AddStringToObject(o, "blocked_by", t->blocked_by ? t->blocked_by : "");
    cJSON_AddStringToObject(o, "end", edc_task_end_name(t->end));
    cJSON_AddStringToObject(o, "fail", edc_task_fail_name(t->fail));
    if (t->todos)
        cJSON_AddItemToObject(o, "todos", cJSON_Duplicate(t->todos, 1));
    return o;
}

static cJSON *group_to_json(const struct edc_task_group *g)
{
    if (!g)
        return cJSON_CreateNull();
    cJSON *o = cJSON_CreateObject();
    json_add_int_str(o, "group_id", g->group_id);
    cJSON_AddStringToObject(o, "title", g->title ? g->title : "");
    cJSON_AddStringToObject(o, "kind", edc_task_group_kind_name(g->kind));
    cJSON_AddStringToObject(o, "status", edc_task_group_status_label((struct edc_task_group *)g));
    cJSON_AddBoolToObject(o, "is_orphaned", g->is_orphaned);
    cJSON_AddBoolToObject(o, "is_archived", g->is_archived);
    cJSON_AddNumberToObject(o, "member_count", (double)g->member_count);
    cJSON_AddNumberToObject(o, "history_count", (double)g->history_count);
    cJSON_AddNumberToObject(o, "toolset_epoch", (double)g->toolset_epoch);
    cJSON_AddNumberToObject(o, "memory_tokens", (double)g->memory_tokens);
    cJSON_AddNumberToObject(o, "fold_epoch", (double)g->fold_epoch);
    cJSON_AddNumberToObject(o, "title_updated_at", (double)g->title_updated_at);

    cJSON *tasks = cJSON_CreateArray();
    struct edc_task *t = NULL;
    LL_FOREACH2(g->members, t, group_next)
        cJSON_AddItemToArray(tasks, task_to_json(t));
    cJSON_AddItemToObject(o, "tasks", tasks);
    return o;
}

static cJSON *session_to_json(const struct edc_session *s)
{
    if (!s)
        return cJSON_CreateNull();
    cJSON *o = cJSON_CreateObject();
    json_add_int_str(o, "session_id", s->session_id);
    cJSON_AddStringToObject(o, "name", s->name ? s->name : "");
    cJSON_AddStringToObject(o, "workdir", s->workdir ? s->workdir : "");
    cJSON_AddNumberToObject(o, "created_at", (double)s->created_at);
    cJSON_AddNumberToObject(o, "last_active", (double)s->last_active);
    cJSON_AddStringToObject(o, "active_task", s->active_task ? edc_id_str(s->active_task->task_id) : "");
    cJSON_AddStringToObject(o, "foreground_group",
                            s->foreground_group ? edc_id_str(s->foreground_group->group_id) : "");

    cJSON *groups = cJSON_CreateArray();
    struct edc_task_group *g = NULL;
    LL_FOREACH(s->groups, g)
        cJSON_AddItemToArray(groups, group_to_json(g));
    cJSON_AddItemToObject(o, "groups", groups);
    return o;
}

static cJSON *snapshot_all(struct edc_scheduler *sched)
{
    cJSON *root = cJSON_CreateObject();
    struct edc_session_manager *sm = sched && sched->sessions ? sched->sessions : NULL;
    cJSON *sessions = cJSON_CreateArray();
    if (sm)
    {
        for (int i = 0; i < sm->session_count; i++)
        {
            if (sm->sessions && sm->sessions[i])
                cJSON_AddItemToArray(sessions, session_to_json(sm->sessions[i]));
        }
    }
    cJSON_AddItemToObject(root, "sessions", sessions);
    return root;
}

/* ── Lua C 函数 ───────────────────────────────────────────────────────────── */

static void lua_push_cjson(lua_State *L, cJSON *node, int depth);

static void lua_push_cjson(lua_State *L, cJSON *node, int depth)
{
    if (depth > 16 || !node || cJSON_IsNull(node))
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
        int idx = 1;
        cJSON *item = NULL;
        cJSON_ArrayForEach(item, node)
        {
            lua_push_cjson(L, item, depth + 1);
            lua_rawseti(L, -2, idx++);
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
            lua_push_cjson(L, item, depth + 1);
            lua_setfield(L, -2, item->string);
        }
        return;
    }
    lua_pushnil(L);
}

static struct edc_scheduler *lua_get_sched(lua_State *L)
{
    lua_getfield(L, LUA_REGISTRYINDEX, "edc_lua_scheduler");
    struct edc_scheduler *sched = lua_touserdata(L, -1);
    lua_pop(L, 1);
    return sched;
}

/* edc.task.snapshot() -> table：所有 session / group / task 的只读快照 */
static int l_task_snapshot(lua_State *L)
{
    cJSON *snap = snapshot_all(lua_get_sched(L));
    char *printed = cJSON_PrintUnformatted(snap);
    cJSON_Delete(snap);
    if (!printed)
    {
        lua_pushnil(L);
        return 1;
    }
    cJSON *parsed = cJSON_Parse(printed);
    cJSON_free(printed);
    lua_push_cjson(L, parsed, 0);
    cJSON_Delete(parsed);
    return 1;
}

/* edc.task.current() -> table：当前调用所在 task 与 group 的只读快照 */
static int l_task_current(lua_State *L)
{
    lua_getfield(L, LUA_REGISTRYINDEX, "edc_lua_current_task");
    struct edc_task *task = lua_touserdata(L, -1);
    lua_pop(L, 1);
    cJSON *o = cJSON_CreateObject();
    if (task)
    {
        cJSON_AddItemToObject(o, "task", task_to_json(task));
        cJSON_AddItemToObject(o, "group", group_to_json(task->group));
        if (task->group && task->group->session)
            cJSON_AddItemToObject(o, "session", session_to_json(task->group->session));
    }
    char *printed = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!printed)
    {
        lua_pushnil(L);
        return 1;
    }
    cJSON *parsed = cJSON_Parse(printed);
    cJSON_free(printed);
    lua_push_cjson(L, parsed, 0);
    cJSON_Delete(parsed);
    return 1;
}

static struct edc_task_group *find_group(struct edc_scheduler *sched, int64_t gid)
{
    if (!sched || !sched->sessions || gid <= 0)
        return NULL;
    struct edc_session_manager *sm = sched->sessions;
    for (int i = 0; i < sm->session_count; i++)
    {
        struct edc_session *s = sm->sessions ? sm->sessions[i] : NULL;
        if (!s)
            continue;
        struct edc_task_group *g = edc_session_find_group(s, gid);
        if (g)
            return g;
    }
    return NULL;
}

/* edc.task.group_tasks(group_id) -> table：指定 group 的全部 task */
static int l_task_group_tasks(lua_State *L)
{
    int64_t gid = luaL_checkinteger(L, 1);
    struct edc_task_group *g = find_group(lua_get_sched(L), gid);
    cJSON *arr = cJSON_CreateArray();
    if (g)
    {
        struct edc_task *t = NULL;
        LL_FOREACH2(g->members, t, group_next)
            cJSON_AddItemToArray(arr, task_to_json(t));
    }
    char *printed = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    if (!printed)
    {
        lua_pushnil(L);
        return 1;
    }
    cJSON *parsed = cJSON_Parse(printed);
    cJSON_free(printed);
    lua_push_cjson(L, parsed, 0);
    cJSON_Delete(parsed);
    return 1;
}

/* edc.task.group_memory(group_id) -> table：指定 group 的 group memory 文本与时间戳 */
static int l_task_group_memory(lua_State *L)
{
    int64_t gid = luaL_checkinteger(L, 1);
    struct edc_task_group *g = find_group(lua_get_sched(L), gid);
    cJSON *o = cJSON_CreateObject();
    json_add_int_str(o, "group_id", gid);
    if (g && g->session)
    {
        uint64_t created = 0, updated = 0, covers = 0;
        sds body = edc_state_store_group_memory_load(g->session->session_id, gid,
                                                     &created, &updated, &covers);
        cJSON_AddStringToObject(o, "body", body ? body : "");
        cJSON_AddNumberToObject(o, "created_at", (double)created);
        cJSON_AddNumberToObject(o, "updated_at", (double)updated);
        cJSON_AddNumberToObject(o, "covers_to", (double)covers);
        cJSON_AddNumberToObject(o, "memory_tokens", (double)g->memory_tokens);
        cJSON_AddStringToObject(o, "title", g->title ? g->title : "");
        cJSON_AddStringToObject(o, "status", edc_task_group_status_label(g));
        cJSON_AddBoolToObject(o, "is_archived", g->is_archived);
        sdsfree(body);
    }
    else
    {
        cJSON_AddStringToObject(o, "body", "");
        cJSON_AddBoolToObject(o, "found", false);
    }
    char *printed = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!printed)
    {
        lua_pushnil(L);
        return 1;
    }
    cJSON *parsed = cJSON_Parse(printed);
    cJSON_free(printed);
    lua_push_cjson(L, parsed, 0);
    cJSON_Delete(parsed);
    return 1;
}

static const struct luaL_Reg k_task_api[] = {
    {"snapshot",     l_task_snapshot},
    {"current",      l_task_current},
    {"group_tasks",  l_task_group_tasks},
    {"group_memory", l_task_group_memory},
    {NULL,           NULL},
};

void edc_lua_task_api_register(lua_State *L, struct edc_scheduler *sched)
{
    lua_pushlightuserdata(L, sched);
    lua_setfield(L, LUA_REGISTRYINDEX, "edc_lua_scheduler");
    lua_pushlightuserdata(L, NULL);
    lua_setfield(L, LUA_REGISTRYINDEX, "edc_lua_current_task");
    lua_newtable(L);
    luaL_setfuncs(L, k_task_api, 0);
    lua_pushvalue(L, -1);
    lua_setglobal(L, "edc_task");
    lua_newtable(L);                 /* 全局 edc 表（v1.0 目前只挂 task） */
    lua_pushvalue(L, -2);
    lua_setfield(L, -2, "task");     /* edc.task = <task_api> */
    lua_setglobal(L, "edc");
    lua_pop(L, 1);                   /* 原 task_api 副本 */
}

void edc_lua_task_api_set_current(lua_State *L, struct edc_task *task)
{
    lua_pushlightuserdata(L, task);
    lua_setfield(L, LUA_REGISTRYINDEX, "edc_lua_current_task");
}
