/* test_mcp_transport_stdio: spawn a NDJSON MCP server, exchange JSON-RPC over stdin/stdout,
 * and assert replies reach reply_fn on the runner loop thread. The fake server writes its reply
 * in two chunks (no newline until the end), exercising partial-line accumulation. */

#include "edc_mcp_transport.h"
#include "edc_mcp_jsonrpc.h"
#include "sds.h"
#include "uv.h"

#include <stdint.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, ...) do { \
    if (!(cond)) { fprintf(stderr, "    FAIL: "); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); g_fail++; } \
    else { printf("    ok: "); printf(__VA_ARGS__); printf("\n"); g_pass++; } \
} while (0)

static const char *kServerScript =
    "import sys,time,json\n"
    "for line in sys.stdin:\n"
    "    line=line.strip()\n"
    "    if not line: continue\n"
    "    req=json.loads(line)\n"
    "    i=req.get('id',0)\n"
    "    m=req.get('method','')\n"
    "    if m=='malformed':\n"
    "        sys.stdout.write('not json\\n'); sys.stdout.flush(); continue\n"
    "    if m=='hang':\n"
    "        time.sleep(5); continue\n"
    "    if m=='quit':\n"
    "        sys.exit(0)\n"
    "    if m=='rpcmethod':\n"
    "        out=json.dumps({'jsonrpc':'2.0','id':i,'error':{'code':-32601,'message':'nope'}})\n"
    "    elif m=='srvnotify':\n"
    "        out=json.dumps({'jsonrpc':'2.0','method':'notifications/tools/list_changed','params':{}})\n"
    "    else:\n"
    "        out=json.dumps({'jsonrpc':'2.0','id':i,'result':{'ok':True}})\n"
    "    half=len(out)//2\n"
    "    sys.stdout.write(out[:half]); sys.stdout.flush()\n"
    "    time.sleep(0.05)\n"
    "    sys.stdout.write(out[half:]+'\\n'); sys.stdout.flush()\n";

/* One job the main thread hands to the loop thread and then waits for. The
 * transport's API is documented as "called on the runner thread", and its
 * stdio backend updates the inflight list and the write queue without a lock,
 * so every transport call below goes through ctx_on_loop() instead of running
 * on the test's own thread. */
struct ctx_job;

typedef void (*ctx_job_fn)(void *arg);

struct ctx_job
{
    ctx_job_fn fn;
    void *arg;
    int done;
    struct ctx_job *next;
};

/* What the callbacks record for one transport.
 *
 * One of these per test block, never reused. A transport's callbacks are given
 * the record that was current when it was created, so a callback that arrives
 * after its transport was freed writes to a record nobody reads any more
 * instead of into the next block's counters. */
struct gen
{
    uv_thread_t runner_tid;  /* copy, so a record is self-contained */
    int replies;
    int reply_on_runner;
    int result_ok;
    int got_error;
    char last_method[128];
    int notifies;
    int64_t got_ids[8];   /* ids of replies, to verify none were lost */
};

struct ctx
{
    uv_thread_t runner_tid;
    uv_loop_t *loop;
    volatile int runner_stop;

    /* Handoff to the loop thread. */
    uv_mutex_t job_mx;
    uv_cond_t job_cv;
    struct ctx_job *job_head;
    struct ctx_job *job_tail;
};

/* The counters below are written by the loop thread's callbacks and read by the
 * test thread. The count is the "this record is complete" flag: every field of
 * the record is written first, then the count is released, and the reader
 * acquires the count before touching the fields. Without that ordering the
 * reader can see the count and a half-written record -- which is exactly the
 * "server notification delivered: ''" failure this test used to hit. */
static int ctx_replies(struct gen *c)
{
    return __atomic_load_n(&c->replies, __ATOMIC_ACQUIRE);
}

static void ctx_set_replies(struct gen *c, int v)
{
    __atomic_store_n(&c->replies, v, __ATOMIC_RELEASE);
}

static int ctx_notifies(struct gen *c)
{
    return __atomic_load_n(&c->notifies, __ATOMIC_ACQUIRE);
}

static void ctx_set_notifies(struct gen *c, int v)
{
    __atomic_store_n(&c->notifies, v, __ATOMIC_RELEASE);
}

static void ctx_on_loop(struct ctx *c, ctx_job_fn fn, void *arg)
{
    struct ctx_job job;
    job.fn = fn;
    job.arg = arg;
    job.done = 0;
    job.next = NULL;

    uv_mutex_lock(&c->job_mx);
    if (c->job_tail)
        c->job_tail->next = &job;
    else
        c->job_head = &job;
    c->job_tail = &job;
    while (!job.done)
        uv_cond_wait(&c->job_cv, &c->job_mx);
    uv_mutex_unlock(&c->job_mx);
}

static void ctx_drain_jobs(struct ctx *c)
{
    uv_mutex_lock(&c->job_mx);
    struct ctx_job *j = c->job_head;
    c->job_head = NULL;
    c->job_tail = NULL;
    uv_mutex_unlock(&c->job_mx);

    while (j)
    {
        struct ctx_job *next = j->next;
        j->fn(j->arg);
        uv_mutex_lock(&c->job_mx);
        j->done = 1;
        uv_cond_broadcast(&c->job_cv);
        uv_mutex_unlock(&c->job_mx);
        j = next;
    }
}

/* Transport calls, run on the loop thread. */
struct send_arg
{
    struct edc_mcp_transport *t;
    const char *frame;
    int ok;
};

static void job_send(void *p)
{
    struct send_arg *a = p;
    a->ok = edc_mcp_transport_send(a->t, a->frame);
}

struct cancel_arg
{
    struct edc_mcp_transport *t;
    int64_t id;
};

static void job_cancel(void *p)
{
    struct cancel_arg *a = p;
    edc_mcp_transport_cancel(a->t, a->id);
}

static void job_free(void *p)
{
    edc_mcp_transport_free(*(struct edc_mcp_transport **)p);
}

struct new_arg
{
    struct gen *rec;
    uv_thread_t runner_tid;
    uv_loop_t *loop;
    const char *command;
    cJSON *args;
    int timeout_ms;
    edc_mcp_reply_fn reply_fn;
    edc_mcp_notify_fn notify_fn;
    void *ctx;
    struct edc_mcp_transport *out;
};

static void job_new(void *p)
{
    struct new_arg *a = p;
    a->out = edc_mcp_transport_stdio_new(a->loop, a->command, a->args, NULL, NULL,
                                         a->timeout_ms, NULL, a->reply_fn, a->notify_fn,
                                         a->rec);
    /* stdio_new copies what it needs, but the array is owned here and the caller
     * deletes it after the handoff, so deleting it here would double free. */
}

static struct edc_mcp_transport *transport_new_on_loop(struct ctx *c, struct gen *rec,
                                                       uv_loop_t *loop, cJSON *args,
                                                       int timeout_ms, edc_mcp_reply_fn rf,
                                                       edc_mcp_notify_fn nf)
{
    struct new_arg a;
    a.rec = rec;
    a.loop = loop;
    a.command = "python3";
    a.args = args;
    a.timeout_ms = timeout_ms;
    a.reply_fn = rf;
    a.notify_fn = nf;
    a.out = NULL;
    ctx_on_loop(c, job_new, &a);
    return a.out;
}

static int transport_send_on_loop(struct ctx *c, struct edc_mcp_transport *t, const char *frame)
{
    struct send_arg a;
    a.t = t;
    a.frame = frame;
    a.ok = 0;
    ctx_on_loop(c, job_send, &a);
    return a.ok;
}

static void transport_cancel_on_loop(struct ctx *c, struct edc_mcp_transport *t, int64_t id)
{
    struct cancel_arg a;
    a.t = t;
    a.id = id;
    ctx_on_loop(c, job_cancel, &a);
}

static void transport_free_on_loop(struct ctx *c, struct edc_mcp_transport *t)
{
    ctx_on_loop(c, job_free, &t);
}

static void on_reply(void *p, struct edc_mcp_reply *reply)
{
    struct gen *c = p;
    const int n = ctx_replies(c);
    int slot = n < 8 ? n : 7;
    uv_thread_t self = uv_thread_self();

    /* Fill the record first; the count is published last (see ctx_replies). */
    c->got_ids[slot] = reply->id;
    c->reply_on_runner = uv_thread_equal(&self, &c->runner_tid);
    c->result_ok = reply->result && cJSON_IsTrue(cJSON_GetObjectItem(reply->result, "ok"));
    if (reply->error) c->got_error++;
    ctx_set_replies(c, n + 1);
}

static void on_notify(void *p, const char *method, cJSON *params)
{
    struct gen *c = p;
    (void)params;
    const int n = ctx_notifies(c);
    /* Method text first, count last: the count is what the reader waits on. */
    snprintf(c->last_method, sizeof(c->last_method), "%s", method ? method : "");
    ctx_set_notifies(c, n + 1);
}

static void runner_thread(void *arg)
{
    struct ctx *c = (struct ctx *)arg;
    while (!c->runner_stop)
    {
        uv_run(c->loop, UV_RUN_NOWAIT);
        ctx_drain_jobs(c);
        uv_sleep(2);
    }
}

int main(void)
{
    setbuf(stdout, NULL);
    printf("test_mcp_transport_stdio\n");

    /* Write the fake server script to a temp file. */
    const char *tmp = getenv("TEST_TMPDIR");
    if (!tmp || !*tmp) tmp = "/tmp";
    char script[512], cmd[700];
    snprintf(script, sizeof(script), "%s/ec-mcp-stdio-server-XXXXXX.py", tmp);
    FILE *sf = fopen(script, "w");
    if (!sf) { perror("fopen"); return 1; }
    fputs(kServerScript, sf);
    fclose(sf);

    uv_loop_t loop;
    uv_loop_init(&loop);
    struct ctx c;
    memset(&c, 0, sizeof(c));
    c.loop = &loop;
    uv_mutex_init(&c.job_mx);
    uv_cond_init(&c.job_cv);

    uv_thread_create(&c.runner_tid, runner_thread, &c);

    /* One record per block, never reused: see struct gen. */
    static struct gen g[6];
    memset(g, 0, sizeof(g));
    for (int i = 0; i < 6; i++)
        g[i].runner_tid = c.runner_tid;

    cJSON *args = cJSON_CreateArray();
    cJSON_AddItemToArray(args, cJSON_CreateString(script));
    struct edc_mcp_transport *t =
        transport_new_on_loop(&c, &g[0], &loop, args, 5000, on_reply, on_notify);
    cJSON_Delete(args);
    CHECK(t != NULL, "stdio transport created");
    if (t)
    {
        sds frame = edc_mcp_jsonrpc_request(7, "tools/call", NULL);
        CHECK(transport_send_on_loop(&c, t, frame), "frame sent to stdin");
        sdsfree(frame);
        for (int i = 0; i < 200 && ctx_replies(&g[0]) == 0; i++)
            uv_sleep(10);
        CHECK(ctx_replies(&g[0]) == 1, "one reply delivered (got %d)", ctx_replies(&g[0]));
        CHECK(g[0].reply_on_runner, "reply_fn ran on the runner loop thread");
        CHECK(g[0].result_ok, "reply carried the parsed result across the split write");
        transport_free_on_loop(&c, t);
    }

    /* Concurrent writes: queue three requests before any reply arrives. The old single-buffer
     * writer dropped frames here; the FIFO queue must deliver all three with their own ids. */
    printf("\n-- concurrent writes (3 in-flight tools/call)\n");
    {
        g[0].result_ok = 1;
        cJSON *args = cJSON_CreateArray();
        cJSON_AddItemToArray(args, cJSON_CreateString(script));
        struct edc_mcp_transport *t2 =
            transport_new_on_loop(&c, &g[1], &loop, args, 5000, on_reply, on_notify);
        cJSON_Delete(args);
        CHECK(t2 != NULL, "second transport created");
        if (t2)
        {
            for (int64_t id = 11; id <= 13; id++)
            {
                sds frame = edc_mcp_jsonrpc_request(id, "tools/call", NULL);
                transport_send_on_loop(&c, t2, frame);
                sdsfree(frame);
            }
            for (int i = 0; i < 800 && ctx_replies(&g[1]) < 3; i++)
                uv_sleep(10);
            CHECK(ctx_replies(&g[1]) == 3, "all three replies delivered (got %d)", ctx_replies(&g[1]));
            int ids = 0;
            for (int i = 0; i < ctx_replies(&g[1]) && i < 8; i++)
                if (g[1].got_ids[i] >= 11 && g[1].got_ids[i] <= 13) ids++;
            CHECK(ids == 3, "all three ids accounted for (got %d)", ids);
            transport_free_on_loop(&c, t2);
        }
    }

    /* Error reply, server notification, and malformed line: exercise handle_line branches. */
    printf("\n-- error reply / notification / malformed\n");
    {
        cJSON *args = cJSON_CreateArray();
        cJSON_AddItemToArray(args, cJSON_CreateString(script));
        struct edc_mcp_transport *t3 =
            transport_new_on_loop(&c, &g[2], &loop, args, 5000, on_reply, on_notify);
        cJSON_Delete(args);
        CHECK(t3 != NULL, "third transport created");
        if (t3)
        {
            sds f = edc_mcp_jsonrpc_request(21, "rpcmethod", NULL);
            transport_send_on_loop(&c, t3, f); sdsfree(f);
            for (int i = 0; i < 100 && ctx_replies(&g[2]) == 0; i++) uv_sleep(10);
            CHECK(ctx_replies(&g[2]) == 1 && g[2].got_error == 1, "JSON-RPC error surfaced as error reply");

            f = edc_mcp_jsonrpc_request(22, "srvnotify", NULL);
            transport_send_on_loop(&c, t3, f); sdsfree(f);
            for (int i = 0; i < 100 && ctx_notifies(&g[2]) == 0; i++) uv_sleep(10);
            CHECK(ctx_notifies(&g[2]) >= 1 && strcmp(g[2].last_method, "notifications/tools/list_changed") == 0,
                  "server notification delivered: '%s'", g[2].last_method);

            f = edc_mcp_jsonrpc_request(23, "malformed", NULL);
            transport_send_on_loop(&c, t3, f); sdsfree(f);
            uv_sleep(100); /* malformed line is logged, no reply/notify */
            transport_free_on_loop(&c, t3);
        }
    }

    /* Request timeout: a server that never replies produces an error reply from the
     * per-inflight timer, not a hung call. */
    printf("\n-- request timeout\n");
    {
        cJSON *args = cJSON_CreateArray();
        cJSON_AddItemToArray(args, cJSON_CreateString(script));
        struct edc_mcp_transport *t4 = transport_new_on_loop(&c, &g[3], &loop, args, 200, on_reply, on_notify);
        cJSON_Delete(args);
        CHECK(t4 != NULL, "short-timeout transport created");
        if (t4)
        {
            sds f = edc_mcp_jsonrpc_request(31, "hang", NULL);
            transport_send_on_loop(&c, t4, f); sdsfree(f);
            for (int i = 0; i < 150 && ctx_replies(&g[3]) == 0; i++) uv_sleep(10);
            CHECK(ctx_replies(&g[3]) == 1 && g[3].got_error == 1, "timeout produced an error reply");
            transport_free_on_loop(&c, t4);
        }
    }

    /* Server exit while a call is in flight: EOF fails the pending call. */
    printf("\n-- server exit (EOF)\n");
    {
        cJSON *args = cJSON_CreateArray();
        cJSON_AddItemToArray(args, cJSON_CreateString(script));
        struct edc_mcp_transport *t5 = transport_new_on_loop(&c, &g[4], &loop, args, 5000, on_reply, on_notify);
        cJSON_Delete(args);
        CHECK(t5 != NULL, "transport created for EOF test");
        if (t5)
        {
            sds f = edc_mcp_jsonrpc_request(32, "quit", NULL);
            transport_send_on_loop(&c, t5, f); sdsfree(f);
            for (int i = 0; i < 150 && ctx_replies(&g[4]) == 0; i++) uv_sleep(10);
            CHECK(ctx_replies(&g[4]) == 1 && g[4].got_error == 1, "server exit surfaced as error reply");
            transport_free_on_loop(&c, t5);
        }
    }

    /* Cancelling a middle inflight among several: exercises the remove-from-middle branch
     * of inflight_finish and the EOF failure of the remaining calls. */
    printf("\n-- cancel middle inflight\n");
    {
        cJSON *args = cJSON_CreateArray();
        cJSON_AddItemToArray(args, cJSON_CreateString(script));
        struct edc_mcp_transport *t6 = transport_new_on_loop(&c, &g[5], &loop, args, 5000, on_reply, on_notify);
        cJSON_Delete(args);
        CHECK(t6 != NULL, "transport created for middle-cancel test");
        if (t6)
        {
            for (int64_t id = 41; id <= 43; id++)
            {
                sds f = edc_mcp_jsonrpc_request(id, "hang", NULL);
                transport_send_on_loop(&c, t6, f); sdsfree(f);
            }
            uv_sleep(50); /* let the server see all three */
            transport_cancel_on_loop(&c, t6, 42);
            for (int i = 0; i < 200 && ctx_replies(&g[5]) < 3; i++) uv_sleep(10);
            CHECK(ctx_replies(&g[5]) >= 1 && g[5].got_error >= 1, "middle cancel produced error replies");
            transport_free_on_loop(&c, t6);
        }
    }

    /* Let every deferred cleanup timer finish before stopping the loop. */
    for (int i = 0; i < 100; i++) { uv_run(&loop, UV_RUN_NOWAIT); uv_sleep(5); }
    c.runner_stop = 1;
    uv_thread_join(&c.runner_tid);
    uv_mutex_destroy(&c.job_mx);
    uv_cond_destroy(&c.job_cv);
    for (int i = 0; i < 50; i++) uv_run(&loop, UV_RUN_NOWAIT);
    uv_loop_close(&loop);

    snprintf(cmd, sizeof(cmd), "rm -f '%s'", script);
    system(cmd);
    printf("\n=== %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
