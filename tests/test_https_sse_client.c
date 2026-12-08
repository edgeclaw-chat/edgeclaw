/* test_https_sse_client: the dedicated long-lived SSE GET client. A local plaintext HTTP server
 * keeps the connection open and pushes two data: events; the test asserts they are parsed and
 * delivered, and that the session id is sent on the request. */

#include "edc_https_sse_client.h"
#include "log.h"
#include "sds.h"
#include "uv.h"

#include <arpa/inet.h>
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

struct server
{
    int listen_fd, port;
    pthread_t thread;
    pthread_t handlers[16]; /* per-connection threads, joined by server_stop before the stack frame ends */
    int nhandlers;
    volatile int stop;
    volatile int served; /* connections accepted so far */
    volatile int with_session; /* requests that carried Mcp-Session-Id */
    volatile int hold_first; /* when set, keep the first stream open (don't force a reconnect) */
    char last_request[4096];
};

struct conn_ctx { struct server *s; int fd; int connno; };

/* Handle one connection on its own thread. The accept loop must stay free to take a second
 * connection while the first stream is held open -- otherwise a healthy stream that set_session_id
 * interrupts cannot reconnect (its TCP connect sits in the backlog). */
static void *handle_conn(void *arg)
{
    struct conn_ctx *cc = arg;
    struct server *s = cc->s;
    int fd = cc->fd;
    int conns = cc->connno;
    free(cc);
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
    memcpy(s->last_request, req, got + 1);
    if (strstr(req, "Mcp-Session-Id:")) s->with_session++;
    if (strncmp(req, "GET /bad ", 8) == 0)
    {
        const char *h = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 2\r\n\r\n{}";
        send(fd, h, strlen(h), 0); close(fd); return NULL;
    }
    if (strncmp(req, "GET /404 ", 8) == 0)
    {
        const char *h = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n";
        send(fd, h, strlen(h), 0); close(fd); return NULL;
    }
    /* Fail the first attempt, then behave: the outage-then-recovery path. The client's
     * backoff after the first failure is 1s, so the second attempt is the one that streams. */
    if (strncmp(req, "GET /flaky ", 10) == 0 && conns == 1)
    {
        const char *h = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\n\r\n";
        send(fd, h, strlen(h), 0); close(fd); return NULL;
    }
    const char *headers = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n";
    send(fd, headers, strlen(headers), 0);
    /* Two events, then hold the connection open -- except the FIRST one, which is closed
     * so the client reconnects. See the note in main(): the session id is set after new()
     * returns, and the very first GET races with that, so the assertion belongs on the
     * reconnecting request (which is also the documented behaviour). */
    const char *events =
        "data: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/tools/list_changed\"}\n\n"
        "data: hello\n\n";
    send(fd, events, strlen(events), 0);
    if (conns == 1 && !s->hold_first)
    {
        uv_sleep(20);
        close(fd);
        return NULL;
    }
    while (!s->stop) uv_sleep(10);
    close(fd);
    return NULL;
}

static void *server_thread(void *arg)
{
    struct server *s = (struct server *)arg;
    int conns = 0;
    while (!s->stop)
    {
        int fd = accept(s->listen_fd, NULL, NULL);
        if (fd < 0)
        {
            if (s->stop) break;
            continue;
        }
        int connno = ++conns;
        s->served++;
        struct conn_ctx *cc = calloc(1, sizeof(*cc));
        cc->s = s; cc->fd = fd; cc->connno = connno;
        if (s->nhandlers < (int)(sizeof(s->handlers) / sizeof(s->handlers[0])))
        {
            /* Joinable, not detached: server_stop waits for every handler so none outlives the
             * stack-allocated struct server (a held-open stream reads s->stop in its loop). */
            pthread_create(&s->handlers[s->nhandlers++], NULL, handle_conn, cc);
        }
        else
        {
            pthread_t tid;
            pthread_create(&tid, NULL, handle_conn, cc);
            pthread_detach(tid);
        }
    }
    return NULL;
}

/* Stop accepting, let held-open streams observe stop, then join every thread that touches this
 * server before its stack frame goes away. */
static void server_stop(struct server *s)
{
    s->stop = 1;
    shutdown(s->listen_fd, SHUT_RDWR);
    pthread_join(s->thread, NULL); /* accept loop exits after shutdown */
    for (int i = 0; i < s->nhandlers; i++)
        pthread_join(s->handlers[i], NULL);
    close(s->listen_fd);
}

static int server_start(struct server *s)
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

struct seen
{
    int connected;
    int events;
    sds payloads[4];
    int disconnects;
};

static void on_sse(void *ctx, int ev, sds data)
{
    struct seen *s = (struct seen *)ctx;
    if (ev == EDC_SSE_EVENT_CONNECTED) s->connected++;
    else if (ev == EDC_SSE_EVENT_EVENT)
    {
        if (s->events < 4) s->payloads[s->events] = sdsdup(data);
        s->events++;
    }
    else if (ev == EDC_SSE_EVENT_DISCONNECTED) s->disconnects++;
}

/* ── how many stream-failure warnings reached the log ──
 * The reconnect loop never gives up (1s…60s backoff), so a server that answers the GET with a
 * non-2xx -- ordinary, since push is optional in MCP -- must produce ONE warning for the
 * outage, not one per retry. Counted here because "the log stayed readable" is the property
 * being fixed, and only a log assertion can see it. */
static int g_sse_failure_warns = 0;
static int g_sse_not_stream_warns = 0;
static int g_sse_restored = 0;

static void capture_log(log_Event *ev)
{
    char msg[256];
    vsnprintf(msg, sizeof(msg), ev->fmt, ev->ap);
    if (ev->level == LOG_WARN && strstr(msg, "sse: non-2xx response"))
        g_sse_failure_warns++;
    else if (ev->level == LOG_WARN && strstr(msg, "is not text/event-stream"))
        g_sse_not_stream_warns++;
    else if (ev->level == LOG_INFO && strstr(msg, "stream restored"))
        g_sse_restored++;
}

int main(void)
{
    setbuf(stdout, NULL);
    signal(SIGPIPE, SIG_IGN); /* the fake server writes to clients that close early */
    /* Captures the stream-failure warning so "one line per outage" can be asserted. */
    log_add_callback(capture_log, NULL, LOG_INFO);
    printf("test_https_sse_client\n");

    /* URL parsing edge cases: invalid URLs return NULL; https (default port, no path) and
     * IPv6 literals are accepted (the connection will fail, but parse_url runs). */
    struct seen junk;
    memset(&junk, 0, sizeof(junk));
    CHECK(edc_https_sse_client_new(NULL, NULL, NULL, on_sse, &junk) == NULL, "NULL url refused");
    CHECK(edc_https_sse_client_new("not-a-url", NULL, NULL, on_sse, &junk) == NULL, "bad url refused");
    CHECK(edc_https_sse_client_new("http://", NULL, NULL, on_sse, &junk) == NULL, "empty host refused");
    struct server srv;
    if (server_start(&srv) != 0) { fprintf(stderr, "cannot start server\n"); return 1; }

    char url[160];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/mcp", srv.port);
    struct seen s;
    memset(&s, 0, sizeof(s));
    struct edc_https_sse_client *c = edc_https_sse_client_new(url, NULL, NULL, on_sse, &s);
    CHECK(c != NULL, "sse client created");
    if (c)
    {
        /* Establish the FIRST stream fully BEFORE the session id is set. new() starts the SSE
         * thread immediately and the first GET carries no session id (in the real world it is
         * opened before initialize). Waiting for its CONNECTED + two events here removes a
         * setup race: calling set_session_id earlier can shutdown() the socket in the window
         * between "fd registered" and "GET sent" (stream_once does entropy/DRBG setup first),
         * so connection #1 is accepted but never delivers a stream -- leaving only ONE
         * CONNECTED when the reconnect runs. That made `connected >= 2` flake on loaded CI
         * runners while the product behaved correctly. The assertions below still check the
         * real contract: no session on the first GET, session id on a subsequent reconnect. */
        for (int i = 0; i < 800 && (s.connected < 1 || s.events < 2); i++)
            uv_sleep(10);
        CHECK(s.connected >= 1, "the first (no-session) stream connected (got %d)", s.connected);
        CHECK(s.events >= 2, "two data events delivered on the first stream (got %d)", s.events);
        CHECK(srv.with_session == 0, "the first GET carried no session id (it precedes initialize)");

        /* Now the id is learned (as it would be from an initialize POST). The server closes
         * stream #1 after its two events and set_session_id also interrupts a live stream, so
         * the next GET is the reconnect that must carry Mcp-Session-Id. Wait for a request that
         * ACTUALLY has it -- with_session is volatile and counted by the server per request,
         * so this cannot pass on a no-session reconnect that happened before the set. */
        edc_https_sse_client_set_session_id(c, "sess-99");
        for (int i = 0; i < 800 && (s.connected < 2 || srv.with_session < 1); i++)
            uv_sleep(10);
        CHECK(s.connected >= 2, "reconnected after the session id was set (got %d)", s.connected);
        CHECK(srv.with_session >= 1, "the reconnecting GET carried a session id (got %d)", srv.with_session);
        if (s.events >= 2)
        {
            CHECK(strstr(s.payloads[0], "list_changed") != NULL, "first event is list_changed: '%s'", s.payloads[0]);
            CHECK(strcmp(s.payloads[1], "hello") == 0, "second event payload: '%s'", s.payloads[1]);
        }
        CHECK(strstr(srv.last_request, "Mcp-Session-Id: sess-99") != NULL,
              "session id sent on the reconnecting GET");
        CHECK(strstr(srv.last_request, "Accept: text/event-stream") != NULL, "SSE accept header sent");
        edc_https_sse_client_free(c);
    }

    server_stop(&srv);
    for (int i = 0; i < 4; i++) if (s.payloads[i]) sdsfree(s.payloads[i]);

    /* The same plaintext policy as the POST transport: http:// is accepted for a host that is
     * NOT loopback. This is the shape an internal MCP server without a certificate has, and it
     * is worth an end-to-end case rather than only a parse check -- the client must really
     * connect and stream. The host is 0.0.0.0: not classified as loopback by our check, so the
     * "plaintext to a non-loopback host" warning path runs, while connecting to it lands on the
     * local server, so the case needs no second interface and no real network. */
    {
        struct server srv2;
        if (server_start(&srv2) != 0)
        {
            CHECK(false, "could not start the second server");
        }
        else
        {
            char url2[160];
            snprintf(url2, sizeof(url2), "http://0.0.0.0:%d/mcp", srv2.port);
            struct seen s2;
            memset(&s2, 0, sizeof(s2));
            struct edc_https_sse_client *c2 = edc_https_sse_client_new(url2, NULL, NULL, on_sse, &s2);
            CHECK(c2 != NULL, "non-loopback plaintext http URL accepted");
            if (c2)
            {
                for (int i = 0; i < 300 && (s2.connected < 1 || s2.events < 2); i++)
                    uv_sleep(10);
                CHECK(s2.connected >= 1, "connected to a non-loopback plaintext host (got %d)", s2.connected);
                CHECK(s2.events >= 2, "and streamed through it (got %d events)", s2.events);
                CHECK(strstr(srv2.last_request, "GET /mcp ") != NULL, "the request target was sent");
                edc_https_sse_client_free(c2);
            }
            server_stop(&srv2);
            for (int i = 0; i < 4; i++) if (s2.payloads[i]) sdsfree(s2.payloads[i]);
        }
    }

    /* A server with no push channel (404/405 on the GET) is retried forever, at up to one
     * attempt a minute. That outage is ONE warning; the retries are not news -- per-retry
     * warnings are how a long-lived session accumulated tens of thousands of identical lines.
     * The server counts the attempts, so the assertion knows a retry really happened. */
    {
        struct server srv3;
        if (server_start(&srv3) != 0)
        {
            CHECK(false, "could not start the non-2xx server");
        }
        else
        {
            char url3[160];
            snprintf(url3, sizeof(url3), "http://127.0.0.1:%d/404", srv3.port);
            struct seen s3;
            memset(&s3, 0, sizeof(s3));
            const int before = g_sse_failure_warns;
            struct edc_https_sse_client *c3 = edc_https_sse_client_new(url3, NULL, NULL, on_sse, &s3);
            CHECK(c3 != NULL, "sse client created against a non-2xx stream");
            if (c3)
            {
                /* Backoff after the first failure is 1s, so a second attempt lands within ~1s;
                 * 5s is headroom, and the loop exits as soon as the retry is seen. */
                for (int i = 0; i < 500 && srv3.served < 2; i++)
                    uv_sleep(10);
                CHECK(srv3.served >= 2, "the client retried the stream (server saw %d attempt(s))",
                      srv3.served);
                CHECK(g_sse_failure_warns - before == 1,
                      "one warning for the outage, not one per retry (got %d)",
                      g_sse_failure_warns - before);
                edc_https_sse_client_free(c3);
            }
            server_stop(&srv3);
        }
    }
    /* A 200 response that is NOT an event stream is a different failure from a non-2xx: the
     * server answered but never opened a stream. It must be reported the same way -- once,
     * with the reason -- and the client must not treat it as connected. */
    {
        struct server srv4;
        if (server_start(&srv4) != 0)
        {
            CHECK(false, "could not start the non-SSE server");
        }
        else
        {
            char url4[160];
            snprintf(url4, sizeof(url4), "http://127.0.0.1:%d/bad", srv4.port);
            struct seen s4;
            memset(&s4, 0, sizeof(s4));
            const int before4 = g_sse_not_stream_warns;
            struct edc_https_sse_client *c4 = edc_https_sse_client_new(url4, NULL, NULL, on_sse, &s4);
            CHECK(c4 != NULL, "sse client created against a non-SSE response");
            if (c4)
            {
                for (int i = 0; i < 500 && srv4.served < 2; i++)
                    uv_sleep(10);
                CHECK(srv4.served >= 2, "the client retried the non-SSE response (got %d)", srv4.served);
                CHECK(s4.connected == 0, "a non-SSE response is never reported as connected (got %d)",
                      s4.connected);
                CHECK(g_sse_not_stream_warns - before4 == 1,
                      "and it is one warning, not one per retry (got %d)", g_sse_not_stream_warns - before4);
                edc_https_sse_client_free(c4);
            }
            server_stop(&srv4);
        }
    }

    /* Outage then recovery: the first attempt fails, the reconnect succeeds. The failure is
     * the warning; the recovery is its own single line carrying the attempt count, so a
     * reader can tell a flapping stream from one that never came back. */
    {
        struct server srv5;
        if (server_start(&srv5) != 0)
        {
            CHECK(false, "could not start the recovery server");
        }
        else
        {
            char url5[160];
            snprintf(url5, sizeof(url5), "http://127.0.0.1:%d/flaky", srv5.port);
            struct seen s5;
            memset(&s5, 0, sizeof(s5));
            const int before5 = g_sse_failure_warns;
            const int before5r = g_sse_restored;
            struct edc_https_sse_client *c5 = edc_https_sse_client_new(url5, NULL, NULL, on_sse, &s5);
            CHECK(c5 != NULL, "sse client created against a flaky stream");
            if (c5)
            {
                /* The first attempt is refused (503); the backoff is 1s, so wait for the
                 * second attempt to connect, then for the recovery line. */
                for (int i = 0; i < 600 && s5.connected < 1; i++)
                    uv_sleep(10);
                CHECK(s5.connected >= 1, "the reconnect succeeded after the outage (got %d)", s5.connected);
                CHECK(g_sse_failure_warns - before5 == 1,
                      "the outage was one warning (got %d)", g_sse_failure_warns - before5);
                CHECK(g_sse_restored - before5r == 1,
                      "recovery was reported once (got %d)", g_sse_restored - before5r);
                edc_https_sse_client_free(c5);
            }
            server_stop(&srv5);
            for (int i = 0; i < 4; i++) if (s5.payloads[i]) sdsfree(s5.payloads[i]);
        }
    }
    /* Setting the session id must promptly re-GET with it, even while the current stream is
     * healthy and open. The first GET races with construction and carries no session; without an
     * explicit interrupt the client would keep that stream until it dropped on its own (or a
     * server reconnect), leaving notifications unauthenticated for far too long. Here the server
     * holds the first stream open, so the only thing that can produce a second, id-bearing GET is
     * set_session_id interrupting the live stream. */
    {
        struct server srv6;
        if (server_start(&srv6) != 0)
        {
            CHECK(false, "could not start the session-refresh server");
        }
        else
        {
            srv6.hold_first = 1; /* first stream stays open: only set_session_id can reopen it */
            char url6[160];
            snprintf(url6, sizeof(url6), "http://127.0.0.1:%d/mcp", srv6.port);
            struct seen s6;
            memset(&s6, 0, sizeof(s6));
            struct edc_https_sse_client *c6 = edc_https_sse_client_new(url6, NULL, NULL, on_sse, &s6);
            CHECK(c6 != NULL, "sse client created for session-refresh case");
            if (c6)
            {
                for (int i = 0; i < 300 && s6.connected < 1; i++) uv_sleep(10);
                CHECK(s6.connected >= 1, "first stream established (got %d)", s6.connected);
                const int served_before = srv6.served;
                const int with_before = srv6.with_session;
                edc_https_sse_client_set_session_id(c6, "sess-live");
                /* The server holds streams open, so a second GET within 2s can only come from
                 * the explicit interrupt -- it is not a natural reconnect. */
                for (int i = 0; i < 200 && srv6.served < served_before + 1; i++) uv_sleep(10);
                CHECK(srv6.served >= served_before + 1,
                      "set_session_id promptly reopened the stream (served %d->%d)",
                      served_before, srv6.served);
                CHECK(srv6.with_session > with_before,
                      "the reopened GET carried the new session id (with_session %d->%d)",
                      with_before, srv6.with_session);
                edc_https_sse_client_free(c6);
            }
            server_stop(&srv6);
        }
    }

    printf("\n=== %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
