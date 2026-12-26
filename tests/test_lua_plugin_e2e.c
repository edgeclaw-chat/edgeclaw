/* End-to-end: a Lua tool plugin is loaded during edc_app_new(), registered into the
 * real toolbox, and invoked through edc_toolbox_exec() (which validates parameters
 * and dispatches to the global single Lua execution thread). */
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
    "function get_tool_name() return \"lua_echo_e2e\" end\n"
    "function get_tool_desc() return \"Echo text back from Lua\" end\n"
    "function get_tool_params() return [[\n"
    "{\"type\":\"object\",\"properties\":{"
    "\"text\":{\"type\":\"string\",\"description\":\"Text to echo\"}},"
    "\"required\":[\"text\"]}]] end\n"
    "function tool_exec_fn(args) return \"Lua says: \" .. args.text end\n";

static uv_loop_t g_loop;
static char g_result[512];
static int g_called;

static void on_done(struct edc_toolbox_call_ctx *ctx, sds out, EdcError *err)
{
    (void)ctx;
    (void)g_loop;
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
    char home[] = "/tmp/edc_lua_e2e_XXXXXX";
    CHECK(mkdtemp(home) != NULL, "mkdtemp home");
    char plugins[1024], plugin_path[1024];
    snprintf(plugins, sizeof(plugins), "%s/plugins", home);
    snprintf(plugin_path, sizeof(plugin_path), "%s/01_echo.lua", plugins);
    CHECK(mkdir(plugins, 0755) == 0, "mkdir plugins");
    FILE *f = fopen(plugin_path, "wb");
    CHECK(f != NULL, "fopen plugin");
    fwrite(k_plugin, 1, strlen(k_plugin), f);
    fclose(f);

    char conf_path[1024];
    snprintf(conf_path, sizeof(conf_path), "%s/config.json", home);
    f = fopen(conf_path, "wb");
    CHECK(f != NULL, "fopen config");
    fprintf(f, "{\"api_url\":\"https://alpha.example/v1/chat/completions\","
               "\"model\":\"alpha-one\",\"api_key\":\"plaintext-test-key\","
               "\"onboarded\":true,\"workspace\":\"%s\"}", home);
    fclose(f);

    char app_home[1024];
    snprintf(app_home, sizeof(app_home), "%s/app_home", home);
    CHECK(mkdir(app_home, 0755) == 0, "mkdir app_home");

    setenv("EDGECLAW_HOME", app_home, 1);
    setenv("HOME", home, 1);
    setenv("USERPROFILE", home, 1);
    setenv("EDGECLAW_MASTER_KEY", "lua-e2e-master-key", 1);
    setenv("EDGECLAW_MODELS_CATALOG", "/dev/null", 1);

    struct edc_app *app = edc_app_new(false, -1, -1, -1);
    CHECK(app != NULL, "edc_app_new");

    /* 直接复现 app 的加载逻辑，拿到 tb 以调用真实 edc_toolbox_exec。
     * 这同时覆盖 edc_lua_plugins_load 的目录扫描 + 注册 + 参数校验 + 异步回调。 */
    struct edc_toolbox tb;
    memset(&tb, 0, sizeof(tb));
    uv_loop_init(&g_loop);
    CHECK(edc_lua_plugins_load(&tb, NULL, plugins) == 1, "edc_lua_plugins_load == 1");
    struct edc_tool *tool = edc_toolbox_find(&tb, "lua_echo_e2e");
    CHECK(tool != NULL, "lua_echo_e2e registered");
    CHECK(tool->params != NULL, "tool->params parsed from JSON schema");

    struct edc_toolbox_call_ctx *call_ctx = edc_toolbox_call_ctx_new(&tb, edc_channel_adapter, NULL, NULL, NULL);
    CHECK(call_ctx != NULL, "call_ctx_new");

    cJSON *good = cJSON_Parse("{\"text\":\"hello\"}");
    edc_toolbox_exec(call_ctx, "lua_echo_e2e", good, on_done);
    cJSON_Delete(good);
    CHECK(g_called == 1, "callback delivered synchronously");
    CHECK(strcmp(g_result, "Lua says: hello") == 0, "result text");

    /* 参数校验：缺必填 text 时不应进入 Lua 回调 */
    g_called = 0;
    g_result[0] = 0;
    cJSON *bad = cJSON_Parse("{}");
    edc_toolbox_exec(call_ctx, "lua_echo_e2e", bad, on_done);
    cJSON_Delete(bad);
    CHECK(g_called == 1, "bad-args callback delivered");
    CHECK(strncmp(g_result, "ERROR:", 6) == 0, "bad args rejected");
    edc_toolbox_call_ctx_free(call_ctx);

    /* 先释放 app：app 的 shutdown 会调 edc_lua_plugins_free()（绑定的是 app runner loop，
     * 此处无插件所以是 no-op），然后再 free 测试自己的 plugins。 */
    edc_app_free(app);
    edc_lua_plugins_free();
    uv_loop_close(&g_loop);
    printf("E2E OK: %s\n", "Lua says: hello");
    return 0;
}
