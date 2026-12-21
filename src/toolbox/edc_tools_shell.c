#include "edc_compat.h"
#include "edc_platform.h"
#include "edc_error.h"
#include "edc_output_buf.h"
#include "edc_sandbox.h"
#include "edc_sandbox_helper.h"
#include "edc_scheduler.h"
#include "edc_shell_env.h"
#include "edc_toolbox.h"
#include "edc_tools.h"
#include "log.h"
#include "sds.h"
#include <edc_param_types.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
#include "edc_list.h"

#define BC_MASTER_KEY_ENV "EDGECLAW_MASTER_KEY"
#define CMD_TIMEOUT_SEC 30

#define EDC_OUTPUT_CAPTURE_MAX ((size_t)1 << 20) /* 1 MiB */
#define EDC_OUTPUT_HARD_MAX ((size_t)256 << 20)  /* 256 MiB */

struct edc_tool_shell_ctx
{
    struct edc_tool *tool;
    sds command;
    struct edc_output_buf out;
    struct edc_output_buf err; /* stderr: same */
    bool over_limit;
    bool timed_out;
    bool stderr_complete;
    bool stdout_complete;
    bool child_exited;
    bool completed;
    int exit_status;
    uv_process_t process;
    uv_pipe_t stdout_pipe;
    uv_pipe_t stderr_pipe;
    uv_timer_t timeout_timer;
    int pending_handles;
    struct edc_toolbox_call_ctx *tb_ctx;
    void (*callback)(struct edc_toolbox_call_ctx *, sds result, EdcError *error);
    struct edc_tool_shell_ctx *next;
};

static struct edc_tool_shell_ctx *active_contexts = NULL;
static uv_mutex_t active_mutex;
static uv_once_t active_mutex_once = UV_ONCE_INIT;

static void active_mutex_init(void)
{
    uv_mutex_init(&active_mutex);
}

static void shell_ctx_try_complete(struct edc_tool_shell_ctx *ctx);

static void alloc_buffer(uv_handle_t *handle, size_t suggested_size, uv_buf_t *buf)
{
    (void)handle;
    buf->base = malloc(suggested_size);
    buf->len = suggested_size;
}

static void shell_ctx_destroy(struct edc_tool_shell_ctx *ctx)
{
    edc_output_buf_free(&ctx->out);
    edc_output_buf_free(&ctx->err);
    if (ctx->command)
        sdsfree(ctx->command);
    free(ctx);
}

static void shell_ctx_kill_group(struct edc_tool_shell_ctx *ctx)
{
    if (!ctx || ctx->child_exited)
        return;
    edc_platform_kill_process_group(ctx->process.pid);
    uv_process_kill(&ctx->process, SIGKILL);
}

static void shell_ctx_close_handles(struct edc_tool_shell_ctx *ctx)
{
    if (--ctx->pending_handles == 0)
        shell_ctx_destroy(ctx);
}

static void on_stdout_close(uv_handle_t *handle)
{
    struct edc_tool_shell_ctx *ctx = handle->data;
    shell_ctx_close_handles(ctx);
}

static void on_stderr_close(uv_handle_t *handle)
{
    struct edc_tool_shell_ctx *ctx = handle->data;
    shell_ctx_close_handles(ctx);
}

static void on_timer_close(uv_handle_t *handle)
{
    struct edc_tool_shell_ctx *ctx = handle->data;
    shell_ctx_close_handles(ctx);
}

static void on_process_close(uv_handle_t *handle)
{
    struct edc_tool_shell_ctx *ctx = handle->data;
    shell_ctx_close_handles(ctx);
}

static size_t edc_shell_capture_max(const struct edc_config *conf)
{
    return (conf && conf->shell_capture_max > 0) ? (size_t)conf->shell_capture_max : EDC_OUTPUT_CAPTURE_MAX;
}

static size_t edc_shell_hard_max(const struct edc_config *conf)
{
    return (conf && conf->shell_output_kill_max > 0) ? (size_t)conf->shell_output_kill_max : EDC_OUTPUT_HARD_MAX;
}

static void shell_ctx_check_runaway(struct edc_tool_shell_ctx *ctx)
{
    if (!ctx || ctx->over_limit || ctx->child_exited)
        return;

    size_t hard = edc_shell_hard_max(ctx->tb_ctx ? ctx->tb_ctx->tb->conf : NULL);
    if (!edc_output_buf_over(&ctx->out, hard) && !edc_output_buf_over(&ctx->err, hard))
        return;

    ctx->over_limit = true;
    shell_ctx_kill_group(ctx);
}

static void on_stdout_read(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf)
{
    struct edc_tool_shell_ctx *ctx = stream->data;
    if (nread > 0)
        edc_output_buf_append(&ctx->out, buf->base, (size_t)nread);
    if (nread != UV_EOF && nread < 0)
        log_error("edc_tools_shell: stdout read error: %s", uv_strerror((int)nread));
    free(buf->base);
    if (nread > 0)
        shell_ctx_check_runaway(ctx);
    if (nread == UV_EOF || nread < 0)
    {
        ctx->stdout_complete = true;
        uv_read_stop(stream);
        shell_ctx_try_complete(ctx);
    }
}

static void on_stderr_read(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf)
{
    struct edc_tool_shell_ctx *ctx = stream->data;
    if (nread > 0)
        edc_output_buf_append(&ctx->err, buf->base, (size_t)nread);
    if (nread != UV_EOF && nread < 0)
        log_error("edc_tools_shell: stderr read error: %s", uv_strerror((int)nread));
    free(buf->base);
    if (nread > 0)
        shell_ctx_check_runaway(ctx);
    if (nread == UV_EOF || nread < 0)
    {
        ctx->stderr_complete = true;
        uv_read_stop(stream);
        shell_ctx_try_complete(ctx);
    }
}

static void on_shell_exit(uv_process_t *process, int64_t exit_status, int term_signal)
{
    struct edc_tool_shell_ctx *ctx = process->data;
    ctx->child_exited = true;
    ctx->exit_status = term_signal ? -term_signal : (int)exit_status;
    shell_ctx_try_complete(ctx);
}

static void shell_ctx_normalize_stream(struct edc_output_buf *b, size_t *converted)
{
    *converted = 0;
    if (!b->data || sdslen(b->data) == 0)
        return;

    if (b->truncated && b->data[sdslen(b->data) - 1] != '\n')
    {
        char *last_nl = strrchr(b->data, '\n');
        if (last_nl)
            sdsrange(b->data, 0, (ssize_t)(last_nl - b->data));
        else
            sdsclear(b->data);
    }

    size_t len = 0;
    char *utf8 = edc_platform_output_to_utf8(b->data, sdslen(b->data), &len, converted);
    if (!utf8)
        return;
    sdsfree(b->data);
    b->data = sdsnewlen(utf8, len);
    free(utf8);
}

static void shell_ctx_complete(struct edc_tool_shell_ctx *ctx)
{
    if (ctx->completed)
        return;
    ctx->completed = true;

    uv_timer_stop(&ctx->timeout_timer);

    size_t converted_out = 0;
    size_t converted_err = 0;
    shell_ctx_normalize_stream(&ctx->out, &converted_out);
    shell_ctx_normalize_stream(&ctx->err, &converted_err);

    sds out = ctx->out.data;
    sds err = ctx->err.data;
    if (out)
        sdstrim(out, " \t\r\n");
    if (err)
        sdstrim(err, " \t\r\n");

    sds result = sdsempty();
    char note[160];
    if (ctx->out.truncated)
    {
        edc_output_buf_truncation_note(&ctx->out, note, sizeof(note));
        result = sdscatprintf(result, "%s\n", note);
    }
    if (ctx->err.truncated)
    {
        edc_output_buf_truncation_note(&ctx->err, note, sizeof(note));
        result = sdscatprintf(result, "%s (stderr)\n", note);
    }
    if (ctx->over_limit)
    {
        char limit[32];
        edc_output_buf_size_str(edc_shell_hard_max(ctx->tb_ctx ? ctx->tb_ctx->tb->conf : NULL), limit, sizeof(limit));
        result = sdscatprintf(result, "[output exceeded %s — command killed]\n", limit);
    }
    if (ctx->timed_out)
        result = sdscat(result, "[command timed out]\n");
    else if (ctx->exit_status < 0)
        result = sdscatprintf(result, "[signal %d]\n", -ctx->exit_status);
    else if (ctx->exit_status > 0)
        result = sdscatprintf(result, "[exit %d]\n", ctx->exit_status);
    if (converted_out + converted_err > 0)
        result = sdscatprintf(result, "[encoding: %zu line(s) converted from cp%u to utf-8]\n",
                              converted_out + converted_err, edc_platform_ansi_codepage());

    if (out && sdslen(out) > 0)
        result = sdscatprintf(result, "%s\n", out);
    if (err && sdslen(err) > 0)
        result = sdscatprintf(result, "%s\n", err);

    edc_toolbox_emit_tool_message_plain(ctx->tb_ctx, ctx->command, result);

    ctx->callback(ctx->tb_ctx, result, NULL);

    uv_once(&active_mutex_once, active_mutex_init);
    uv_mutex_lock(&active_mutex);
    LL_DELETE(active_contexts, ctx);
    uv_mutex_unlock(&active_mutex);

    ctx->pending_handles = 4;
    uv_close((uv_handle_t *)&ctx->stdout_pipe, on_stdout_close);
    uv_close((uv_handle_t *)&ctx->stderr_pipe, on_stderr_close);
    uv_close((uv_handle_t *)&ctx->timeout_timer, on_timer_close);
    uv_close((uv_handle_t *)&ctx->process, on_process_close);
}

static void shell_ctx_try_complete(struct edc_tool_shell_ctx *ctx)
{
    if (!ctx->stderr_complete || !ctx->stdout_complete || !ctx->child_exited)
        return;
    shell_ctx_complete(ctx);
}

static void on_timeout(uv_timer_t *timer)
{
    struct edc_tool_shell_ctx *ctx = timer->data;
    if (!ctx->child_exited)
    {
        shell_ctx_kill_group(ctx);
        ctx->child_exited = true;
        ctx->exit_status = -1;
        ctx->timed_out = true;
    }
    ctx->stdout_complete = true;
    ctx->stderr_complete = true;
    shell_ctx_try_complete(ctx);
}

static void edc_shell_spawn(struct edc_toolbox_call_ctx *tb_ctx, struct edc_tool *tool, const char *cmd_s,
                            const char *cwd, unsigned int timeout_sec,
                            void (*callback)(struct edc_toolbox_call_ctx *, sds, EdcError *))
{
    uv_loop_t *loop = tb_ctx->tb->scheduler->loop;

    struct edc_tool_shell_ctx *ctx = calloc(1, sizeof(*ctx));
    ctx->tb_ctx = tb_ctx;
    {
        size_t cap = edc_shell_capture_max(tb_ctx->tb->conf);
        edc_output_buf_init(&ctx->out, cap);
        edc_output_buf_init(&ctx->err, cap);
    }
    ctx->command = sdsnew(cmd_s);
    ctx->callback = callback;
    ctx->tool = tool;

    uv_pipe_init(loop, &ctx->stdout_pipe, 0);
    uv_pipe_init(loop, &ctx->stderr_pipe, 0);
    uv_timer_init(loop, &ctx->timeout_timer);
    ctx->timeout_timer.data = ctx;

    uv_stdio_container_t stdio[3];
    stdio[0].flags = UV_IGNORE;
    stdio[1].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
    stdio[1].data.stream = (uv_stream_t *)&ctx->stdout_pipe;
    stdio[2].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
    stdio[2].data.stream = (uv_stream_t *)&ctx->stderr_pipe;

    uv_process_options_t options = {0};
    options.exit_cb = on_shell_exit;
    const struct edc_platform_caps *caps = edc_platform_caps();
    options.flags |= (caps->spawn_mode == EDC_SPAWN_HIDE) ? UV_PROCESS_WINDOWS_HIDE : UV_PROCESS_DETACHED;

    const char *spawn_file = NULL;
    char **spawn_args = NULL;
    char *plain_args[EDC_SHELL_ARGV_HEAD_MAX + 2] = {0};
    sds sandbox_helper_file = NULL;
    char **sandbox_helper_args = NULL;
    char **spawn_env = NULL;
    sds full_cmd = NULL;
    const char *cmd_line = cmd_s;
    if (caps->shell_prologue)
        cmd_line = full_cmd = sdscat(sdsnew(caps->shell_prologue), cmd_s);

    int argv_n = 0;
    for (const char *const *a = caps->shell_argv_head;
         a && *a && argv_n < (int)G_N_ELEMENTS(plain_args) - 2; a++)
        plain_args[argv_n++] = (char *)*a;
    plain_args[argv_n++] = (char *)cmd_line;
    plain_args[argv_n] = NULL;
    spawn_file = caps->shell_file;
    spawn_args = plain_args;

    if (caps->kernel_sandbox && tb_ctx->tb->conf && tb_ctx->tb->conf->enable_sandbox &&
        edc_sandbox_helper_prepare(tb_ctx->tb->conf, cmd_s, &sandbox_helper_file, &sandbox_helper_args))
    {
        spawn_file = sandbox_helper_file;
        spawn_args = sandbox_helper_args;
    }
    options.file = spawn_file;
    options.args = spawn_args;
    spawn_env = edc_shell_env_build();
    options.env = spawn_env;
    options.cwd = cwd;
    options.stdio = stdio;
    options.stdio_count = 3;

    ctx->process.data = ctx;
    int r = uv_spawn(loop, &ctx->process, &options);

    if (sandbox_helper_file)
        sdsfree(sandbox_helper_file);
    free(sandbox_helper_args);
    edc_shell_env_free(spawn_env);
    sdsfree(full_cmd);

    if (r != 0)
    {
        EdcError *error = edc_error_new(EDC_ERR_EXEC, "uv_spawn failed: %s", uv_strerror(r));

        ctx->stdout_pipe.data = ctx;
        ctx->stderr_pipe.data = ctx;
        ctx->pending_handles = 3;
        uv_close((uv_handle_t *)&ctx->stdout_pipe, on_stdout_close);
        uv_close((uv_handle_t *)&ctx->stderr_pipe, on_stderr_close);
        uv_close((uv_handle_t *)&ctx->timeout_timer, on_timer_close);
        if (ctx->process.loop != NULL)
        {
            ctx->pending_handles++;
            uv_close((uv_handle_t *)&ctx->process, on_process_close);
        }
        callback(tb_ctx, NULL, error);
        return;
    }

    ctx->stdout_pipe.data = ctx;
    ctx->stderr_pipe.data = ctx;
    uv_read_start((uv_stream_t *)&ctx->stdout_pipe, alloc_buffer, on_stdout_read);
    uv_read_start((uv_stream_t *)&ctx->stderr_pipe, alloc_buffer, on_stderr_read);

    if (timeout_sec > 0)
        uv_timer_start(&ctx->timeout_timer, on_timeout, (uint64_t)timeout_sec * 1000, 0);

    uv_once(&active_mutex_once, active_mutex_init);
    uv_mutex_lock(&active_mutex);
    LL_PREPEND(active_contexts, ctx);
    uv_mutex_unlock(&active_mutex);
}

static void edc_tool_exec_shell_async(struct edc_toolbox_call_ctx *tb_ctx, struct edc_tool *tool, cJSON *args,
                                      void (*callback)(struct edc_toolbox_call_ctx *, sds, EdcError *))
{
    EdcError *error = NULL;
    cJSON *cmd = cJSON_GetObjectItemCaseSensitive(args, "command");
    if (!cmd || !cJSON_IsString(cmd))
    {
        char *msg = cJSON_PrintUnformatted(args);
        error = edc_error_new(EDC_ERR_INVAL, "ERROR: edc_tools_shell exec command failed: %s", msg);
        cJSON_free(msg);
        callback(tb_ctx, NULL, error);
        return;
    }

    const char *cmd_s = cJSON_GetStringValue(cmd);
    unsigned int timeout_sec = CMD_TIMEOUT_SEC;
    cJSON *timeout_json = cJSON_GetObjectItemCaseSensitive(args, "timeout");
    if (timeout_json && cJSON_IsNumber(timeout_json) && timeout_json->valueint > 0)
        timeout_sec = (unsigned int)timeout_json->valueint;

    const bool user_command = tb_ctx->task && tb_ctx->task->tool_only;

    const char *working_dir = NULL;
    cJSON *wd = cJSON_GetObjectItemCaseSensitive(args, "working_dir");
    if (wd && cJSON_IsString(wd))
        working_dir = cJSON_GetStringValue(wd);

    struct edc_config *conf = tb_ctx->tb->conf;
    sds allocated_cwd = NULL;
    const char *cwd = edc_scheduler_task_workdir(tb_ctx->task);
    if (!cwd)
        cwd = edc_sandbox_get_root(conf);
    if (working_dir)
    {
        allocated_cwd = edc_sandbox_verify_path_at(conf, cwd, working_dir, false, &error);
        if (!allocated_cwd)
        {
            callback(tb_ctx, NULL, error);
            return;
        }
        cwd = allocated_cwd;
    }

    edc_shell_spawn(tb_ctx, tool, cmd_s, cwd, user_command ? 0 : timeout_sec, callback);
    sdsfree(allocated_cwd);
}

static void edc_tool_shell_abort(struct edc_toolbox_call_ctx *call)
{
    if (!call)
        return;

    uv_once(&active_mutex_once, active_mutex_init);
    uv_mutex_lock(&active_mutex);
    struct edc_tool_shell_ctx *ctx;
    LL_FOREACH(active_contexts, ctx)
    {
        if (ctx->tb_ctx != call)
            continue;
        shell_ctx_kill_group(ctx);
    }
    uv_mutex_unlock(&active_mutex);
}

void edc_tool_shell_abort_all(void)
{
    uv_once(&active_mutex_once, active_mutex_init);
    uv_mutex_lock(&active_mutex);
    struct edc_tool_shell_ctx *ctx, *tmp;
    LL_FOREACH_SAFE(active_contexts, ctx, tmp)
    {
        LL_DELETE(active_contexts, ctx);
        if (!ctx->child_exited)
        {
            uv_process_kill(&ctx->process, SIGKILL);
        }
        uv_timer_stop(&ctx->timeout_timer);

        int to_close = 0;
        if (!uv_is_closing((uv_handle_t *)&ctx->stdout_pipe))
        {
            uv_close((uv_handle_t *)&ctx->stdout_pipe, on_stdout_close);
            to_close++;
        }
        if (!uv_is_closing((uv_handle_t *)&ctx->stderr_pipe))
        {
            uv_close((uv_handle_t *)&ctx->stderr_pipe, on_stderr_close);
            to_close++;
        }
        if (!uv_is_closing((uv_handle_t *)&ctx->timeout_timer))
        {
            uv_close((uv_handle_t *)&ctx->timeout_timer, on_timer_close);
            to_close++;
        }
        if (!uv_is_closing((uv_handle_t *)&ctx->process))
        {
            uv_close((uv_handle_t *)&ctx->process, on_process_close);
            to_close++;
        }

        if (to_close == 0)
        {
            shell_ctx_destroy(ctx);
        }
        else
        {
            ctx->pending_handles = to_close;
        }
    }
    uv_mutex_unlock(&active_mutex);
}

struct edc_tool *edc_tool_create_exec_shell(struct edc_toolbox *tb)
{
    const char *name = "exec_shell";
    const char *desc = "Execute shell commands and return output. Use the read_file, write_file, edit_file, "
                       "grep and find tools to read, write and search files; the shell is for commands that must "
                       "actually run (builds, tests, git, package managers).";
    struct edc_tool_param *params = NULL;
    EDC_LL_APPEND(struct edc_tool_param, params, edc_tool_param_new("command", edc_param_str_type("The shell command to execute", NULL), true));
    EDC_LL_APPEND(struct edc_tool_param, params, edc_tool_param_new("timeout", edc_param_int_type("Timeout in seconds (default 30)", 1, 3600), false));
    EDC_LL_APPEND(struct edc_tool_param, params, edc_tool_param_new("working_dir",
                                 edc_param_str_type("Working directory (relative to sandbox root)", NULL), false));
    struct edc_tool *tool = edc_tool_new(name, desc, params, edc_tool_exec_shell_async);
    edc_tool_set_abort(tool, edc_tool_shell_abort);
    edc_tool_set_snippet(tool, "Run a shell command locally");
    edc_tool_set_guidelines(tool, "Output is capped; the child sees a minimal environment. "
                                  "A non-zero exit is reported at the top of the result as "
                                  "[exit N] (or [signal N]) -- check it before concluding the "
                                  "command succeeded.");
    edc_toolbox_register(tb, tool);
    return tool;
}

void edc_tools_shell_register(struct edc_toolbox *tb)
{
    edc_tool_create_exec_shell(tb);
}
