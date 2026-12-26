#ifndef __EDC_LUA_TASK_API_H__
#define __EDC_LUA_TASK_API_H__

#include "lua.h"

struct edc_scheduler;
struct edc_task;

/* 向 lua_State 注册全局只读 edc.task 表（运行在 actor runner 线程）：
 *   edc.task.snapshot()           -> 所有 session/group/task 的只读快照
 *   edc.task.current()            -> 当前调用所在 task/group/session 的只读快照
 *   edc.task.group_tasks(gid)     -> 指定 group 的所有 task 快照
 *   edc.task.group_memory(gid)    -> 指定 group 的 group memory（body + 时间戳）
 * 同时保留 edc_task 别名，方便独立调用。 */
void edc_lua_task_api_register(lua_State *L, struct edc_scheduler *sched);

/* 在调用 tool_exec_fn 前设置当前 task（runner 线程）；传 NULL 清除。 */
void edc_lua_task_api_set_current(lua_State *L, struct edc_task *task);

#endif
