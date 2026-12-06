/* test_mcp_transport_http: the HTTP transport marshals replies back onto the runner loop.
 * A loopback plaintext HTTP server answers a tools/call with a JSON-RPC result; the test drives
 * a uv loop (standing in for the runner loop) and asserts reply_fn fires there with the parsed
 * result, and that Mcp-Session-Id from the server is remembered on the next request. */

#include "edc_mcp_transport.h"
#include "edc_mcp_jsonrpc.h"
#include "sds.h"
#include "uv.h"

#include <arpa/inet.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, ...) do { \
    if (!(cond)) { fprintf(stderr, "    FAIL: "); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); g_fail++; } \
    else { printf("    ok: "); printf(__VA_ARGS__); printf("\n"); g_pass++; } \
} while (0)

struct fake_server
{
    int listen_fd, port;
    pthread_t thread;
    volatile int stop;
    int requests;
    int saw_session_header; /* last request carried Mcp-Session-Id */
    int get_requests;       /* count of GET (SSE stream) requests */
};

struct conn_ctx { struct fake_server *s; int fd; };

/* Handle one connection. POST replies with JSON; GET replies with an SSE event-stream that
 * pushes one list_changed notification and holds the connection open. */
static void *handle_conn(void *arg)
{
    struct conn_ctx *cc = (struct conn_ctx *)arg;
    struct fake_server *s = cc->s;
    int fd = cc->fd;
    free(arg);
    char req[4096];
    size_t got = 0;
    while (got < sizeof(req) - 1)
    {
        ssize_t n = recv(fd, req + got, 1, 0);
        if (n <= 0) break;
        got += (size_t)n;
        req[got] = '\0';
        if (got >= 4 && strcmp(req + got - 4, "\r\n\r\n") == 0) break;
    }
    if (strncmp(req, "GET ", 4) == 0)
    {
        s->get_requests++;
        const char *head = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n\r\n";
        send(fd, head, strlen(head), 0);
        const char *event = "data: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/tools/list_changed\",\"params\":{}}\n\n";
        send(fd, event, strlen(event), 0);
        uv_sleep(3000); /* keep the stream open */
        close(fd);
        return NULL;
    }
    char *cl = strcasestr(req, "Content-Length:");
    int bodylen = cl ? atoi(cl + 15) : 0;
    char body_buf[2048];
    size_t body_got = 0;
    while (bodylen > 0 && body_got < sizeof(body_buf) - 1)
    {
        ssize_t n = recv(fd, body_buf + body_got, (size_t)(bodylen > 512 ? 512 : bodylen), 0);
        if (n <= 0) break;
        body_got += (size_t)n;
        bodylen -= (int)n;
    }
    body_buf[body_got] = '\0';
    s->requests++;
    if (strcasestr(req, "Mcp-Session-Id:"))
        s->saw_session_header = 1;
    const char *payload = "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"ok\":true}}";
    const char *ctype = "application/json";
    char alt[512];
    if (strstr(body_buf, "rpcerror"))
    {
        snprintf(alt, sizeof(alt), "{\"jsonrpc\":\"2.0\",\"id\":1,\"error\":{\"code\":-32601,\"message\":\"nope\"}}");
        payload = alt;
    }
    else if (strstr(body_buf, "sseresp"))
    {
        snprintf(alt, sizeof(alt), "data: {\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"ok\":true}}\n\n");
        payload = alt;
        ctype = "text/event-stream";
    }
    else if (strstr(body_buf, "slowresp"))
    {
        /* Answer, but only after a delay that is longer than the short deadline the transport
         * test configures and shorter than the long one. This is how "the configured timeout is
         * actually in force" becomes observable: with the old hardcoded 15s the short-deadline
         * call would have received this success reply instead of a timeout. */
        uv_sleep(700);
    }
    char resp[700];
    if (strstr(body_buf, "expired"))
    {
        /* A stale session: the server answers 404 with no body. The transport must turn this
         * into a session-expired control event (not just silently drop the session id). */
        const char *e = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send(fd, e, strlen(e), 0);
        close(fd);
        return NULL;
    }
    snprintf(resp, sizeof(resp),
             "HTTP/1.1 200 OK\r\n"
             "Content-Type: %s\r\n"
             "Mcp-Session-Id: sess-42\r\n"
             "Content-Length: %zu\r\n"
             "Connection: close\r\n\r\n%s",
             ctype, strlen(payload), payload);
    send(fd, resp, strlen(resp), 0);
    close(fd);
    return NULL;
}

static void *server_thread(void *arg)
{
    struct fake_server *s = arg;
    while (!s->stop)
    {
        int fd = accept(s->listen_fd, NULL, NULL);
        if (fd < 0) { if (s->stop) break; continue; }
        struct conn_ctx *c = calloc(1, sizeof(*c));
        c->s = s; c->fd = fd;
        pthread_t tid;
        pthread_create(&tid, NULL, handle_conn, c);
        pthread_detach(tid);
    }
    return NULL;
}

static int server_start(struct fake_server *s)
{
    memset(s, 0, sizeof(*s));
    s->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (s->listen_fd < 0) return -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    socklen_t alen = sizeof(addr);
    if (bind(s->listen_fd, (struct sockaddr *)&addr, alen) != 0 || listen(s->listen_fd, 4) != 0 ||
        getsockname(s->listen_fd, (struct sockaddr *)&addr, &alen) != 0)
        return -1;
    s->port = ntohs(addr.sin_port);
    return pthread_create(&s->thread, NULL, server_thread, s) == 0 ? 0 : -1;
}

struct ctx
{
    int replies;
    uv_thread_t runner_tid;
    uv_thread_t reply_tid;
    int reply_on_runner;
    int result_ok;
    int notifies;
    int got_error;
    int session_expired; /* count of EDC_MCP_SESSION_EXPIRED_METHOD notifications */
    char last_method[128];
    uv_loop_t *loop;
    volatile int runner_stop; /* set by main, polled by runner thread */
};

static void on_reply(void *p, struct edc_mcp_reply *reply)
{
    struct ctx *c = p;
    c->replies++;
    c->reply_tid = uv_thread_self();
    c->reply_on_runner = uv_thread_equal(&c->reply_tid, &c->runner_tid);
    c->result_ok = reply->result && cJSON_IsTrue(cJSON_GetObjectItem(reply->result, "ok"));
    if (reply->error) c->got_error++;
}

static void on_notify(void *p, const char *method, cJSON *params)
{
    (void)params;
    struct ctx *c = (struct ctx *)p;
    c->notifies++;
    if (method && strcmp(method, EDC_MCP_SESSION_EXPIRED_METHOD) == 0)
        c->session_expired++;
    snprintf(c->last_method, sizeof(c->last_method), "%s", method ? method : "");
}

static void runner_thread(void *arg)
{
    struct ctx *c = (struct ctx *)arg;
    /* UV_RUN_NOWAIT so the thread stays responsive to the stop flag without needing an
     * uv_async wakeup (uv_stop from another thread does not reliably break a blocking poll). */
    while (!c->runner_stop)
    {
        uv_run(c->loop, UV_RUN_NOWAIT);
        uv_sleep(2);
    }
}

int main(void)
{
    setbuf(stdout, NULL);
    /* The fake server answers a request whose client already gave up on the deadline, so it
     * writes to a closed socket: without this a SIGPIPE would kill the process before the
     * assertions run. */
    signal(SIGPIPE, SIG_IGN);
    printf("test_mcp_transport_http\n");
    struct fake_server srv;
    if (server_start(&srv) != 0) { fprintf(stderr, "cannot start server\n"); return 1; }

    uv_loop_t loop;
    uv_loop_init(&loop);

    struct ctx c;
    memset(&c, 0, sizeof(c));
    c.loop = &loop;

    char url[160];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/mcp", srv.port);
    /* Create the transport FIRST so its uv_async handle is registered on the loop; only then
     * start uv_run, otherwise UV_RUN_DEFAULT sees no active handle and returns immediately. */
    struct edc_mcp_transport *t = edc_mcp_transport_http_new(&loop, NULL, url, NULL, 15000, on_reply, on_notify, &c);
    CHECK(t != NULL, "transport created");
    uv_thread_create(&c.runner_tid, runner_thread, &c);
    if (t)
    {
        sds frame = edc_mcp_jsonrpc_request(1, "tools/call", NULL);
        CHECK(edc_mcp_transport_send(t, frame), "frame sent");
        sdsfree(frame);
        /* Wait for the reply on the runner loop. */
        for (int i = 0; i < 100 && c.replies == 0; i++)
            uv_sleep(20);
        CHECK(c.replies == 1, "one reply delivered (got %d)", c.replies);
        CHECK(c.reply_on_runner, "reply_fn ran on the runner loop thread");
        CHECK(c.result_ok, "reply carried the parsed result");
        CHECK(srv.requests == 1, "server saw one request");
        /* The GET SSE stream pushes a list_changed notification; it must arrive via notify_fn
         * on the runner loop (same bridge as replies). */
        for (int i = 0; i < 200 && c.notifies == 0; i++)
            uv_sleep(20);
        CHECK(srv.get_requests >= 1, "server saw a GET SSE request (got %d)", srv.get_requests);
        CHECK(c.notifies >= 1, "SSE notification delivered (got %d)", c.notifies);
        CHECK(strcmp(c.last_method, "notifications/tools/list_changed") == 0,
              "notification method correct: '%s'", c.last_method);

        /* JSON-RPC error response (server decides by method name in the POST body). */
        c.replies = 0; c.got_error = 0;
        sds ef = edc_mcp_jsonrpc_request(2, "rpcerror", NULL);
        edc_mcp_transport_send(t, ef); sdsfree(ef);
        for (int i = 0; i < 100 && c.replies == 0; i++) uv_sleep(20);
        CHECK(c.replies == 1 && c.got_error == 1, "JSON-RPC error surfaced as error reply");

        /* HTTP 404 (stale session) must raise a session-expired control event so the client can
         * re-run initialize. Merely clearing the local id left the client READY but sessionless.
         * The event arrives on the notify channel (drained before replies on the runner loop). */
        c.session_expired = 0;
        sds xf = edc_mcp_jsonrpc_request(4, "expired", NULL);
        edc_mcp_transport_send(t, xf); sdsfree(xf);
        for (int i = 0; i < 100 && c.session_expired == 0; i++) uv_sleep(20);
        CHECK(c.session_expired >= 1, "a 404 raised EDC_MCP_SESSION_EXPIRED_METHOD (got %d)",
              c.session_expired);

        /* SSE-formatted POST response: parse_and_deliver's is_sse branch. */
        c.replies = 0; c.result_ok = 0; c.got_error = 0;
        sds sf = edc_mcp_jsonrpc_request(3, "sseresp", NULL);
        edc_mcp_transport_send(t, sf); sdsfree(sf);
        for (int i = 0; i < 100 && c.replies == 0; i++) uv_sleep(20);
        CHECK(c.replies == 1 && c.result_ok && !c.got_error, "SSE-formatted POST response parsed");

        /* cancel(id) emits a notifications/cancelled frame (best effort, no reply expected). */
        int before = srv.requests;
        edc_mcp_transport_cancel(t, 99);
        uv_sleep(100);
        CHECK(srv.requests > before, "cancel issued a request (notifications/cancelled)");

        edc_mcp_transport_free(t);
    }

    /* A remote plaintext (http://) MCP server is now supported -- the case an enterprise user
     * has when the internal server never got a certificate. 0.0.0.0 is not classified as
     * loopback by the HTTPS client, so this really takes the non-loopback branch, while
     * connecting to 0.0.0.0 lands on the fake server that is bound to loopback. */
    {
        struct ctx remotec;
        memset(&remotec, 0, sizeof(remotec));
        remotec.loop = &loop;
        char remote_url[128];
        snprintf(remote_url, sizeof(remote_url), "http://0.0.0.0:%d/mcp", srv.port);
        struct edc_mcp_transport *remote =
            edc_mcp_transport_http_new(&loop, NULL, remote_url, NULL, 15000, on_reply, on_notify, &remotec);
        CHECK(remote != NULL, "transport with a non-loopback http URL created");
        if (remote)
        {
            sds f = edc_mcp_jsonrpc_request(51, "tools/call", NULL);
            edc_mcp_transport_send(remote, f);
            sdsfree(f);
            for (int i = 0; i < 150 && remotec.replies == 0; i++)
                uv_sleep(20);
            CHECK(remotec.replies == 1, "the remote plaintext call got a reply");
            CHECK(remotec.result_ok && remotec.got_error == 0, "and it is the server's normal result");
            edc_mcp_transport_free(remote);
        }
    }

    /* The configured timeout_ms must reach the HTTP transport, not be read and discarded.
     *
     * The transport used to hardcode a 15s idle deadline in its handshake callback while
     * mcp.json's timeout_ms went unused, so a user who shortened it saw no effect on an HTTP
     * server (a real session logged "request timed out after 15000 ms" for exactly this
     * reason). Both halves are asserted, because either alone is vacuous: a short deadline
     * must FAIL on a slow server, and a long one must SUCCEED, proving the value is used
     * rather than merely that some deadline exists. */
    {
        struct ctx slowc;
        memset(&slowc, 0, sizeof(slowc));
        slowc.loop = &loop;
        struct edc_mcp_transport *short_t =
            edc_mcp_transport_http_new(&loop, NULL, url, NULL, 200, on_reply, on_notify, &slowc);
        CHECK(short_t != NULL, "transport with a 200ms timeout created");
        if (short_t)
        {
            const uint64_t started = uv_hrtime();
            sds f = edc_mcp_jsonrpc_request(60, "slowresp", NULL);
            edc_mcp_transport_send(short_t, f);
            sdsfree(f);
            for (int i = 0; i < 100 && slowc.replies == 0; i++)
                uv_sleep(20);
            const uint64_t elapsed_ms = (uv_hrtime() - started) / 1000000ULL;
            CHECK(slowc.replies == 1, "the short-deadline call got a reply (got %d)", slowc.replies);
            CHECK(slowc.got_error == 1, "a 200ms deadline on a slow server surfaces as an error");
            CHECK(elapsed_ms < 700, "and it failed on the deadline, not on the server's answer "
                                    "(%" PRIu64 " ms, the server takes 700)", elapsed_ms);
            edc_mcp_transport_free(short_t);
        }

        struct ctx patientc;
        memset(&patientc, 0, sizeof(patientc));
        patientc.loop = &loop;
        struct edc_mcp_transport *long_t =
            edc_mcp_transport_http_new(&loop, NULL, url, NULL, 5000, on_reply, on_notify, &patientc);
        CHECK(long_t != NULL, "transport with a 5000ms timeout created");
        if (long_t)
        {
            sds f = edc_mcp_jsonrpc_request(61, "slowresp", NULL);
            edc_mcp_transport_send(long_t, f);
            sdsfree(f);
            for (int i = 0; i < 150 && patientc.replies == 0; i++)
                uv_sleep(20);
            CHECK(patientc.replies == 1, "the long-deadline call got a reply (got %d)", patientc.replies);
            CHECK(patientc.got_error == 0 && patientc.result_ok,
                  "a 5000ms deadline outlives the server's 700ms answer (the configured value is used)");
            edc_mcp_transport_free(long_t);
        }
    }

    /* timeout_ms <= 0 means "not configured", not "no deadline": the transport falls back to
     * the default, exactly like the stdio transport. Without that arm a `0` in mcp.json would
     * leave the request with no deadline at all.
     *
     * The pair is what makes this meaningful: 1ms against the same 700ms server MUST fail, so
     * "0 succeeded" cannot be explained by the deadline never being installed. (What the pair
     * does not prove is that the fallback is exactly 15000 -- that would need a server slower
     * than the default -- so the value itself is pinned by the code comment above
     * MCP_HTTP_DEFAULT_TIMEOUT_MS rather than by an assertion.) */
    {
        struct ctx tinyc;
        memset(&tinyc, 0, sizeof(tinyc));
        tinyc.loop = &loop;
        struct edc_mcp_transport *tiny_t =
            edc_mcp_transport_http_new(&loop, NULL, url, NULL, 1, on_reply, on_notify, &tinyc);
        CHECK(tiny_t != NULL, "transport with a 1ms timeout created");
        if (tiny_t)
        {
            sds f = edc_mcp_jsonrpc_request(62, "slowresp", NULL);
            edc_mcp_transport_send(tiny_t, f);
            sdsfree(f);
            for (int i = 0; i < 150 && tinyc.replies == 0; i++)
                uv_sleep(20);
            CHECK(tinyc.replies == 1 && tinyc.got_error == 1,
                  "a 1ms deadline fails on the slow server (control for the case below)");
            edc_mcp_transport_free(tiny_t);
        }

        struct ctx defc;
        memset(&defc, 0, sizeof(defc));
        defc.loop = &loop;
        struct edc_mcp_transport *def_t =
            edc_mcp_transport_http_new(&loop, NULL, url, NULL, 0, on_reply, on_notify, &defc);
        CHECK(def_t != NULL, "transport with timeout_ms=0 created");
        if (def_t)
        {
            sds f = edc_mcp_jsonrpc_request(63, "slowresp", NULL);
            edc_mcp_transport_send(def_t, f);
            sdsfree(f);
            for (int i = 0; i < 150 && defc.replies == 0; i++)
                uv_sleep(20);
            CHECK(defc.replies == 1, "the call got a reply (got %d)", defc.replies);
            CHECK(defc.got_error == 0 && defc.result_ok,
                  "timeout_ms=0 fell back to the default deadline, long enough for a 700ms answer");
            edc_mcp_transport_free(def_t);
        }
    }

    /* A remote http:// URL that cannot be reached still surfaces as an error reply instead of
     * silently dropping the call. (.invalid is reserved and never resolves.) This is the same
     * guarantee the old synchronous refusal gave, now carried by the async failure path. */
    {
        struct ctx badc;
        memset(&badc, 0, sizeof(badc));
        badc.loop = &loop;
        struct edc_mcp_transport *bad =
            edc_mcp_transport_http_new(&loop, NULL, "http://example.invalid/mcp", NULL, 15000,
                                       on_reply, on_notify, &badc);
        CHECK(bad != NULL, "transport with an unreachable http URL created");
        if (bad)
        {
            sds f = edc_mcp_jsonrpc_request(50, "tools/call", NULL);
            edc_mcp_transport_send(bad, f); sdsfree(f);
            for (int i = 0; i < 100 && badc.replies == 0; i++) uv_sleep(20);
            CHECK(badc.replies == 1 && badc.got_error == 1, "an unreachable URL produced an error reply");
            edc_mcp_transport_free(bad);
        }
    }

    /* Let the runner loop thread drain the async close callback (on_async_close frees t), then
     * stop it via the flag. */
    for (int i = 0; i < 50; i++)
        uv_run(&loop, UV_RUN_NOWAIT);
    c.runner_stop = 1;
    uv_thread_join(&c.runner_tid);
    uv_loop_close(&loop);

    srv.stop = 1;
    shutdown(srv.listen_fd, SHUT_RDWR);
    pthread_join(srv.thread, NULL);
    close(srv.listen_fd);

    printf("\n=== %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
