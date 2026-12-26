/* 验证 edc.task API：snapshot/current/group_tasks/group_memory 在 NULL sched 下安全返回。 */
#include "edc_app.h"
#include "edc_error.h"
#include "edc_file_utils.h"
#include "edc_lua_runtime.h"
#include "edc_toolbox.h"
#include "edc_tools.h"
#include <cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(cond, msg)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(cond))                                                                                                   \
        {                                                                                                              \
            fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__);                                            \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

static const char *const k_plugin =
    "function get_tool_name() return \"lua_task_api_test\" end\n"
    "function get_tool_desc() return \"Test edc.task API\" end\n"
    "function get_tool_params() return [[\n"
    "{\"type\":\"object\",\"properties\":{\"scope\":{\"type\":\"string\"}},\"required\":[]}]] end\n"
    "function tool_exec_fn(args)\n"
    "  local snap = edc.task.snapshot()\n"
    "  local cur = edc.task.current()\n"
    "  local gt = edc.task.group_tasks(123)\n"
    "  local gm = edc.task.group_memory(123)\n"
    "  local n_sessions = snap.sessions and #snap.sessions or 0\n"
    "  local n_groups = 0\n"
    "  local n_tasks = 0\n"
    "  for _, s in ipairs(snap.sessions or {}) do\n"
    "    n_groups = n_groups + #(s.groups or {})\n"
    "    for _, g in ipairs(s.groups or {}) do n_tasks = n_tasks + #(g.tasks or {}) end\n"
    "  end\n"
    "  return string.format(\"sessions=%d groups=%d tasks=%d current=%s gt=%d gm_found=%s\",\n"
    "    n_sessions, n_groups, n_tasks, cur.task and cur.task.task_id or \"none\",\n"
    "    #gt, tostring(gm.found or false))\n"
    "end\n";

static char g_result[512];
static int g_called;

static void on_done(struct edc_toolbox_call_ctx *ctx, sds out, EdcError *err)
{
    (void)ctx;
    g_called++;
    if (err)
    {
        snprintf(g_result, sizeof(g_result), "ERROR: %s", err->message ? err->message : "(null)");
        edc_error_free(err);
    }
    else
    {
        snprintf(g_result, sizeof(g_result), "%s", out ? out : "(null)");
    }
    if (out)
        sdsfree(out);
}

int main(void)
{
    char home[] = "/tmp/edc_lua_task_api_XXXXXX";
    CHECK(mkdtemp(home) != NULL, "mkdtemp home");
    char plugins[1024], plugin_path[1024], app_home[1024];
    snprintf(plugins, sizeof(plugins), "%s/plugins", home);
    snprintf(plugin_path, sizeof(plugin_path), "%s/01_task.lua", plugins);
    snprintf(app_home, sizeof(app_home), "%s/app_home", home);
    CHECK(mkdir(plugins, 0755) == 0, "mkdir plugins");
    CHECK(mkdir(app_home, 0755) == 0, "mkdir app_home");
    FILE *f = fopen(plugin_path, "wb");
    CHECK(f != NULL, "fopen plugin");
    fwrite(k_plugin, 1, strlen(k_plugin), f);
    fclose(f);

    setenv("EDGECLAW_HOME", app_home, 1);
    setenv("HOME", home, 1);
    setenv("USERPROFILE", home, 1);
    setenv("EDGECLAW_MASTER_KEY", "lua-task-api-master-key", 1);
    setenv("EDGECLAW_MODELS_CATALOG", "/dev/null", 1);

    struct edc_app *app = edc_app_new(false, -1, -1, -1);
    CHECK(app != NULL, "edc_app_new");

    struct edc_toolbox tb;
    memset(&tb, 0, sizeof(tb));
    CHECK(edc_lua_plugins_load(&tb, NULL, plugins) == 1, "edc_lua_plugins_load == 1");

    struct edc_toolbox_call_ctx *call_ctx = edc_toolbox_call_ctx_new(&tb, edc_channel_adapter, NULL, NULL, NULL);
    CHECK(call_ctx != NULL, "call_ctx_new");
    cJSON *args = cJSON_Parse("{}");
    edc_toolbox_exec(call_ctx, "lua_task_api_test", args, on_done);
    cJSON_Delete(args);
    CHECK(g_called == 1, "callback delivered synchronously");
    printf("RESULT: %s\n", g_result);
    CHECK(strstr(g_result, "sessions=0 groups=0 tasks=0 current=none gt=0 gm_found=false") != NULL, "all APIs safe");

    edc_toolbox_call_ctx_free(call_ctx);
    edc_lua_plugins_free();
    edc_app_free(app);
    printf("TASK API OK: %s\n", g_result);
    return 0;
}
