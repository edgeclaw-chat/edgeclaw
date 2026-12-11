#include "edc_mcp_transport_internal.h"
#include "edc_mcp_jsonrpc.h"
#include "edc_compat.h"
#include "edc_config.h"
#include "edc_platform.h"
#include "edc_sandbox_helper.h"
#include "edc_shell_env.h"
#include "log.h"
#include "sds.h"
#include "uv.h"
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <signal.h>
#include <unistd.h>
#endif

/* stdio transport: spawn the MCP server as a child, exchange newline-delimited JSON-RPC over
 * its stdin/stdout. Runs on the runner loop (uv_spawn + pipes use that loop); replies still go
 * through the shared bridge so the upper layer sees one uniform callback contract. The child is
 * spawned detached (own process group) and killed as a group on close, so an npx wrapper cannot
 * leave an orphaned grandchild. Its environment is the shell whitelist plus configured env only. */

/* One queued stdin write. Each frame owns its uv_write_t and buffer so several tools/call can
 * be in flight without one write overwriting the next. */
struct write_node
{
    uv_write_t req;                 /* req.data points back to the owning write_node */
    struct stdio_impl *owner;
    sds buf;                        /* frame + trailing newline */
    struct write_node *next;
};

/* An in-flight request id, with its own deadline timer. A server may have several concurrent
 * tools/call; each gets a timer so one slow call cannot mask another's timeout. */
struct inflight
{
    int64_t id;
    uv_timer_t timer;              /* timer.data points back to the owning inflight */
    struct stdio_impl *owner;      /* needed by the timer callback */
    struct inflight *next;
};

struct stdio_impl
{
    uv_process_t proc;
    uv_pipe_t stdin_pipe;
    uv_pipe_t stdout_pipe;
    uv_pipe_t stderr_pipe;
    sds out_buf;                 /* partial stdout line */
    struct write_node *write_q;  /* FIFO of frames to write to stdin */
    int writes_in_flight;        /* number of uv_write calls currently outstanding */
    uv_loop_t *transport_loop;   /* runner loop, for inflight timers */
    struct inflight *inflight;   /* ids we are waiting on, each with a timer */
    bool exited;
    bool closing;
    int pending_closes;          /* base handles owing a close callback before im can be freed */
    struct edc_mcp_transport *transport;
    int timeout_ms;
};

/* Deferred cleanup: libuv's uv__finish_close writes to the handle AFTER calling its close_cb,
 * so a structure embedding the last handle must not be freed inside the callback. Hop through a
 * heap timer: the close_cb starts it with 0ms, and its callback (a later loop iteration) frees
 * the impl. The timer itself is freed in its own close callback. */
struct stdio_cleanup
{
    uv_timer_t timer;
    struct stdio_impl *im;
};

static void cleanup_timer_closed(uv_handle_t *handle)
{
    struct stdio_cleanup *cl = (struct stdio_cleanup *)handle->data;
    free(cl);
}

static void cleanup_timer_cb(uv_timer_t *timer)
{
    struct stdio_cleanup *cl = (struct stdio_cleanup *)timer->data;
    struct stdio_impl *im = cl->im;
    if (im->out_buf) sdsfree(im->out_buf);
    while (im->write_q)
    {
        struct write_node *n = im->write_q;
        im->write_q = n->next;
        sdsfree(n->buf);
        free(n);
    }
    while (im->inflight)
    {
        struct inflight *n = im->inflight;
        im->inflight = n->next;
        free(n);
    }
    free(im);
    cl->im = NULL;
    uv_close((uv_handle_t *)timer, cleanup_timer_closed);
}

/* Close-callback ledger: the last handle callback arms the deferred free. */
static void stdio_handle_closed(uv_handle_t *handle)
{
    struct stdio_impl *im = (struct stdio_impl *)handle->data;
    if (--im->pending_closes == 0)
    {
        struct stdio_cleanup *cl = calloc(1, sizeof(*cl));
        if (!cl)
        {
            /* Allocation failure at teardown: leak im rather than use freed memory. */
            return;
        }
        cl->im = im;
        cl->timer.data = cl;
        uv_timer_init(im->transport_loop, &cl->timer);
        uv_timer_start(&cl->timer, cleanup_timer_cb, 0, 0);
    }
}

static void close_handle(uv_handle_t *h)
{
    if (h && !uv_is_closing(h))
        uv_close(h, stdio_handle_closed);
}

static void kill_process_group(struct stdio_impl *im)
{
    if (im->exited)
        return;
#ifdef _WIN32
    uv_process_kill(&im->proc, 9);
#else
    if (im->proc.pid > 0)
        kill((pid_t)-im->proc.pid, SIGKILL); /* detached => pid is the group id */
#endif
}

/* Remove and free one inflight node (its timer must be stopped by the caller if still live). */
static void inflight_remove(struct stdio_impl *im, struct inflight *node)
{
    struct inflight **pp = &im->inflight;
    while (*pp && *pp != node)
        pp = &(*pp)->next;
    if (*pp == node)
        *pp = node->next;
    free(node);
}

static struct inflight *inflight_find(struct stdio_impl *im, int64_t id)
{
    for (struct inflight *p = im->inflight; p; p = p->next)
        if (p->id == id)
            return p;
    return NULL;
}

/* Timer close callback: free the node once libuv is done with its embedded timer. */
static void inflight_timer_closed(uv_handle_t *handle)
{
    struct inflight *node = (struct inflight *)handle->data;
    /* The node was already unlinked by inflight_finish; free it here. */
    free(node);
}

/* Finish an inflight with a reply: stop its timer, unlink it, and defer the free to the timer's
 * close callback. */
static void inflight_finish(struct stdio_impl *im, struct inflight *node)
{
    if (!node)
        return;
    struct inflight **pp = &im->inflight;
    while (*pp && *pp != node)
        pp = &(*pp)->next;
    if (*pp == node)
        *pp = node->next;
    if (!uv_is_closing((uv_handle_t *)&node->timer))
    {
        /* Stop first: uv_close() itself calls uv_timer_stop(), and a timer that has already
         * fired can have heap_node == NULL while UV_HANDLE_ACTIVE is still set -- letting
         * uv_close do the stop then walks a NULL heap node (UBSan on x86_64). */
        uv_timer_stop(&node->timer);
        uv_close((uv_handle_t *)&node->timer, inflight_timer_closed);
    }
    else
        free(node);
}

static void on_inflight_timeout(uv_timer_t *timer)
{
    struct inflight *node = (struct inflight *)timer->data;
    struct stdio_impl *im = node ? node->owner : NULL;
    if (!im || im->closing)
        return;
    struct edc_mcp_reply *reply = calloc(1, sizeof(*reply));
    if (reply)
    {
        reply->id = node->id;
        reply->error = sdsnew("MCP stdio: request timed out");
        if (!edc_mcp_transport_enqueue_reply(im->transport, reply))
            edc_mcp_reply_free(reply);
    }
    inflight_finish(im, node); /* stops timer, unlinks, defers free to close cb */
}

/* Parse one stdout line as a JSON-RPC frame and route it. */
static void handle_line(struct stdio_impl *im, sds line)
{
    line = sdstrim(line, " \t\r");
    if (sdslen(line) == 0)
        return;
    cJSON *root = edc_mcp_jsonrpc_parse(line, sdslen(line));
    if (!root)
    {
        log_warn("mcp stdio: malformed JSON-RPC line (%zu bytes)", sdslen(line));
        return;
    }
    if (edc_mcp_jsonrpc_is_response(root))
    {
        int64_t id = 0;
        edc_mcp_jsonrpc_response_id(root, &id);
        struct edc_mcp_reply *reply = calloc(1, sizeof(*reply));
        if (reply)
        {
            reply->id = id;
            cJSON *err = edc_mcp_jsonrpc_error(root);
            if (err)
            {
                int code = 0;
                const char *msg = edc_mcp_jsonrpc_error_message(err, &code);
                reply->error = sdscatprintf(sdsempty(), "MCP error %d: %s", code, msg ? msg : "unknown");
                reply->is_protocol_error = true;
            }
            else
            {
                cJSON *result = edc_mcp_jsonrpc_result(root);
                reply->result = result ? cJSON_Duplicate(result, 1) : NULL;
            }
            inflight_finish(im, inflight_find(im, id));
            if (!edc_mcp_transport_enqueue_reply(im->transport, reply))
                edc_mcp_reply_free(reply);
        }
    }
    else if (edc_mcp_jsonrpc_is_notification(root))
    {
        cJSON *method = cJSON_GetObjectItem(root, "method");
        cJSON *params = cJSON_GetObjectItem(root, "params");
        edc_mcp_transport_enqueue_notify(im->transport,
                                         cJSON_IsString(method) ? method->valuestring : "",
                                         cJSON_IsObject(params) ? params : NULL);
    }
    cJSON_Delete(root);
}

static void on_stdout(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf)
{
    struct stdio_impl *im = (struct stdio_impl *)stream->data;
    if (nread < 0)
    {
        if (buf && buf->base) free(buf->base);
        /* EOF / error: fail every request still in flight. */
        while (im->inflight && !im->closing)
        {
            struct inflight *node = im->inflight;
            struct edc_mcp_reply *reply = calloc(1, sizeof(*reply));
            if (reply)
            {
                reply->id = node->id;
                reply->error = sdsnew("MCP stdio: server exited");
                if (!edc_mcp_transport_enqueue_reply(im->transport, reply))
                    edc_mcp_reply_free(reply);
            }
            inflight_finish(im, node);
        }
        if (!im->closing)
            edc_mcp_transport_enqueue_disconnect(im->transport, "stdio server exited");
        return;
    }
    if (buf && buf->base)
    {
        im->out_buf = sdscatlen(im->out_buf ? im->out_buf : sdsempty(), buf->base, (size_t)nread);
        free(buf->base);
        /* Split on newlines; keep the trailing partial line. */
        sds rest = im->out_buf;
        char *nl;
        while ((nl = strchr(rest, '\n')) != NULL)
        {
            sds line = sdsnewlen(rest, (size_t)(nl - rest));
            handle_line(im, line);
            sdsfree(line);
            size_t consumed = (size_t)(nl - rest) + 1;
            sdsrange(rest, (ssize_t)consumed, -1); /* in-place: drops the consumed prefix */
        }
        im->out_buf = rest;
    }
}

static void on_stderr(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf)
{
    (void)stream;
    if (nread > 0 && buf && buf->base)
    {
        /* Server stderr is diagnostics, not protocol. Log a bounded slice. */
        size_t n = (size_t)nread > 512 ? 512 : (size_t)nread;
        log_warn("mcp stdio stderr: %.*s", (int)n, buf->base);
    }
    if (buf && buf->base)
        free(buf->base);
}

static void alloc_buf(uv_handle_t *handle, size_t suggested, uv_buf_t *buf)
{
    (void)handle;
    buf->base = malloc(suggested);
    buf->len = suggested;
}

static void on_write(uv_write_t *req, int status);

/* Write the head of the queue if no write is in flight. */
static void flush_write_q(struct stdio_impl *im)
{
    if (im->closing || im->exited || !im->write_q)
        return;
    /* libuv tracks in-flight writes via the uv_write_t itself, so "no write in flight" is
     * represented by an empty marker: we keep at most one uv_write pending by checking whether
     * the head node's req has been issued. A node issued flag is not needed -- uv_write's
     * completion always calls on_write, which frees the head and flushes the next. We gate with
     * a simple counter on the impl. */
    if (im->writes_in_flight > 0)
        return;
    struct write_node *node = im->write_q;
    uv_buf_t wb = uv_buf_init(node->buf, (unsigned int)sdslen(node->buf));
    node->req.data = node; /* on_write needs the node to reach im via owner */
    im->writes_in_flight++;
    uv_write(&node->req, (uv_stream_t *)&im->stdin_pipe, &wb, 1, on_write);
}

static void on_write(uv_write_t *req, int status)
{
    struct write_node *node = (struct write_node *)req->data;
    struct stdio_impl *im = node ? node->owner : NULL;
    if (status < 0 && im)
        log_warn("mcp stdio: write failed: %s", uv_strerror(status));
    if (im)
    {
        if (im->writes_in_flight > 0) im->writes_in_flight--;
        /* Pop and free the completed node. */
        if (im->write_q == node)
        {
            im->write_q = node->next;
            sdsfree(node->buf);
            free(node);
        }
        flush_write_q(im);
    }
}

static void stdio_send(struct edc_mcp_transport *t, const char *frame)
{
    struct stdio_impl *im = (struct stdio_impl *)edc_mcp_transport_impl(t);
    if (!im || im->exited || im->closing)
        return;
    /* One inflight tracker (with its own timeout) per request id. */
    cJSON *root = cJSON_Parse(frame);
    cJSON *idnode = root ? cJSON_GetObjectItem(root, "id") : NULL;
    if (cJSON_IsNumber(idnode))
    {
        int64_t id = (int64_t)idnode->valuedouble;
        if (!inflight_find(im, id))
        {
            struct inflight *n = calloc(1, sizeof(*n));
            n->id = id;
            n->owner = im;
            n->timer.data = n;
            n->next = im->inflight;
            im->inflight = n;
            uv_timer_init(im->transport_loop, &n->timer);
            uv_timer_start(&n->timer, on_inflight_timeout, (uint64_t)im->timeout_ms, 0);
        }
    }
    if (root) cJSON_Delete(root);

    /* Queue the frame (newline-delimited). */
    struct write_node *node = calloc(1, sizeof(*node));
    node->owner = im;
    node->buf = sdscatprintf(sdsnew(frame), "\n");
    struct write_node **pp = &im->write_q;
    while (*pp) pp = &(*pp)->next;
    *pp = node;
    flush_write_q(im);
}

static void stdio_cancel(struct edc_mcp_transport *t, int64_t id)
{
    struct stdio_impl *im = (struct stdio_impl *)edc_mcp_transport_impl(t);
    if (!im)
        return;
    inflight_finish(im, inflight_find(im, id));
    /* A running stdio call cannot be preempted mid-step; for simplicity cancel kills the whole
     * server, which is then respawned by the client state machine. */
    kill_process_group(im);
}

static void stdio_close(struct edc_mcp_transport *t)
{
    struct stdio_impl *im = (struct stdio_impl *)edc_mcp_transport_impl(t);
    if (!im)
        return;
    im->closing = true;
    /* Fail/close all inflight timers. Their timers close via inflight_finish's close callback,
     * which frees the node; they do NOT count toward the base-handle ledger below. */
    while (im->inflight)
        inflight_finish(im, im->inflight);
    /* Do NOT drain write_q here. stdio_close() runs on the caller's thread (edc_app_shutdown
     * calls the registry free from the main thread), while libuv still owns the embedded
     * uv_write_t of the head node in stdin_pipe's write queue. Freeing it here made
     * uv__write_callbacks()/uv__stream_destroy() write into freed memory on the loop thread
     * (ASan heap-use-after-free). on_write() frees the in-flight node on the loop thread when
     * libuv completes/UV_ECANCELS it, and cleanup_timer_cb() drains whatever is left (queued
     * frames that were never issued) on the loop thread after all base handles closed. */
    kill_process_group(im);
    im->pending_closes = 4; /* proc + stdin + stdout + stderr */
    close_handle((uv_handle_t *)&im->proc);
    close_handle((uv_handle_t *)&im->stdin_pipe);
    close_handle((uv_handle_t *)&im->stdout_pipe);
    close_handle((uv_handle_t *)&im->stderr_pipe);
}

static void on_proc_exit(uv_process_t *proc, int64_t exit_status, int term_signal)
{
    (void)exit_status; (void)term_signal;
    struct stdio_impl *im = (struct stdio_impl *)proc->data;
    if (im)
        im->exited = true;
}

struct edc_mcp_transport *edc_mcp_transport_stdio_new(struct uv_loop_s *loop, const char *command,
                                                      cJSON *args, cJSON *env, const char *cwd,
                                                      int timeout_ms, void *conf_ptr,
                                                      edc_mcp_reply_fn reply_fn, edc_mcp_notify_fn notify_fn,
                                                      void *ctx)
{
    struct edc_mcp_transport *t = edc_mcp_transport_base_new(loop, reply_fn, notify_fn, ctx);
    if (!t)
        return NULL;
    struct stdio_impl *im = calloc(1, sizeof(*im));
    if (!im)
    {
        edc_mcp_transport_base_free(t);
        return NULL;
    }
    im->transport = t;
    im->transport_loop = (uv_loop_t *)loop;
    im->timeout_ms = timeout_ms > 0 ? timeout_ms : 15000;
    im->stdin_pipe.data = im;
    im->stdout_pipe.data = im;
    im->stderr_pipe.data = im;
    im->proc.data = im;
    uv_pipe_init((uv_loop_t *)loop, &im->stdin_pipe, 0);
    uv_pipe_init((uv_loop_t *)loop, &im->stdout_pipe, 0);
    uv_pipe_init((uv_loop_t *)loop, &im->stderr_pipe, 0);

    /* argv: command followed by args. */
    char *argv[256];
    int argc = 0;
    argv[argc++] = (char *)command;
    if (args)
    {
        cJSON *a = NULL;
        cJSON_ArrayForEach(a, args)
        {
            if (cJSON_IsString(a) && argc < 255)
                argv[argc++] = a->valuestring;
        }
    }
    argv[argc] = NULL;

    /* stdin: parent writes (UV_READABLE_PIPE in this libuv's inverted semantics);
     * stdout/stderr: parent reads (UV_WRITABLE_PIPE). */
    uv_stdio_container_t stdio[3];
    stdio[0].flags = UV_CREATE_PIPE | UV_READABLE_PIPE;
    stdio[0].data.stream = (uv_stream_t *)&im->stdin_pipe;
    stdio[1].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
    stdio[1].data.stream = (uv_stream_t *)&im->stdout_pipe;
    stdio[2].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
    stdio[2].data.stream = (uv_stream_t *)&im->stderr_pipe;

    uv_process_options_t opts = {0};
    opts.exit_cb = on_proc_exit;
    opts.file = command;
    opts.args = argv;
    opts.cwd = cwd;
    opts.stdio = stdio;
    opts.stdio_count = 3;
    const struct edc_platform_caps *caps = edc_platform_caps();
    opts.flags |= (caps->spawn_mode == EDC_SPAWN_HIDE) ? UV_PROCESS_WINDOWS_HIDE : UV_PROCESS_DETACHED;

    /* Environment: shell whitelist + configured env (no full inheritance). Track which entries
     * are ours to free: whitelist strings are owned by edc_shell_env_free; configured entries we
     * build here and free after uv_spawn (which copies envp). */
    char **envp = edc_shell_env_build();
    int base = 0;
    while (envp && envp[base]) base++;
    int extra = (env && cJSON_IsObject(env)) ? cJSON_GetArraySize(env) : 0;
    char **merged = calloc((size_t)(base + extra + 1), sizeof(char *));
    for (int i = 0; i < base; i++) merged[i] = envp[i]; /* transfer ownership */
    int m = base;
    if (env && cJSON_IsObject(env))
    {
        cJSON *e = NULL;
        cJSON_ArrayForEach(e, env)
        {
            if (cJSON_IsString(e) && e->string && m < base + extra)
                merged[m++] = sdscatprintf(sdsempty(), "%s=%s", e->string, e->valuestring);
        }
    }
    merged[m] = NULL;
    free(envp); /* pointer array only; string ownership moved to merged */
    opts.env = merged;

    /* Sandbox: follow enable_sandbox like exec_shell, via the embedded helper. The helper execs
     * the real command, keeping the pid, so process-group kill still works. */
    sds helper_file = NULL;
    char **helper_args = NULL;
    sds helper_cmdline = NULL; /* kept alive until after uv_spawn copies argv */
    struct edc_config *conf = (struct edc_config *)conf_ptr;
    if (conf && caps->kernel_sandbox && conf->enable_sandbox)
    {
        helper_cmdline = sdsnew(command);
        for (int i = 1; i < argc; i++)
            helper_cmdline = sdscatprintf(helper_cmdline, " %s", argv[i]);
        if (edc_sandbox_helper_prepare(conf, helper_cmdline, &helper_file, &helper_args))
        {
            opts.file = helper_file;
            opts.args = helper_args;
        }
    }

    int rc = uv_spawn((uv_loop_t *)loop, &im->proc, &opts);
    /* uv_spawn copied argv/env; release our temporaries. Every merged env string is ours. */
    if (helper_file) { sdsfree(helper_file); free(helper_args); }
    if (helper_cmdline) sdsfree(helper_cmdline);
    for (int i = 0; merged[i]; i++) free(merged[i]);
    free(merged);
    if (rc != 0)
    {
        log_error("mcp stdio: uv_spawn failed: %s", uv_strerror(rc));
        /* Same lifecycle rule as the normal path: the three pipes are libuv handles embedded
         * in im, so im may only be freed from the last close callback. */
        im->pending_closes = 4; /* uv_spawn initialised proc even on failure */
        close_handle((uv_handle_t *)&im->proc);
        close_handle((uv_handle_t *)&im->stdin_pipe);
        close_handle((uv_handle_t *)&im->stdout_pipe);
        close_handle((uv_handle_t *)&im->stderr_pipe);
        edc_mcp_transport_base_free(t);
        return NULL;
    }
    uv_read_start((uv_stream_t *)&im->stdout_pipe, alloc_buf, on_stdout);
    uv_read_start((uv_stream_t *)&im->stderr_pipe, alloc_buf, on_stderr);
    edc_mcp_transport_set_impl(t, im, stdio_send, stdio_cancel, stdio_close);
    return t;
}
