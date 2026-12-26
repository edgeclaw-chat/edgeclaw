#ifndef __EDC_LUA_RUNTIME_H__
#define __EDC_LUA_RUNTIME_H__

struct edc_toolbox;
struct edc_scheduler;

/* v1.0 入口：扫描 plugins_dir 下 *.lua 并按契约加载注册到 tb。
 * 在 actor runner 启动前（edc_app_new 中）调用；单个插件失败只 log_warn 跳过。
 * Lua tool 直接运行在 actor runner 线程，须保持短小、不阻塞。 */
int edc_lua_plugins_load(struct edc_toolbox *tb, struct edc_scheduler *sched, const char *plugins_dir);

/* v1.0 收尾：释放所有插件；在 runner join 之后调用。 */
void edc_lua_plugins_free(void);

#endif
