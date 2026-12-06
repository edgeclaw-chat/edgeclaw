#include "edc_https_sse_client.h"
#include "edc_compat.h"
#include "log.h"
#include "sds.h"
#include "uv.h"

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#ifndef _WIN32
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#else
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#ifdef _WIN32
#define SSE_CLOSE_FD(fd) closesocket((SOCKET)(fd))
#else
#define SSE_CLOSE_FD(fd) close((fd))
#endif

/* A dedicated HTTPS GET that consumes a long-lived text/event-stream. Runs entirely on its own
 * thread with BLOCKING sockets: a single connection, nothing to multiplex, so the synchronous
 * shape is far simpler than edc_https_client's async state machine. SSE events are parsed here
 * and delivered through fn() on this thread; the caller bridges to its own loop (the MCP
 * transport's uv_async bridge). On disconnect it reconnects with 1s..60s backoff until freed. */

struct edc_https_sse_client
{
    char *url;
    char *host;
    char *path;
    int port;
    bool plaintext;              /* http:// scheme (loopback test / local server) */
    char *cacert;                /* owned copy, may be NULL */
    cJSON *headers;              /* borrowed from caller, kept alive by them */
    edc_sse_event_fn fn;
    void *ctx;

    uv_thread_t thread;
    uv_mutex_t lock;
    volatile int stopping;
    volatile int current_fd;     /* socket fd of the live connection, -1 when none; guarded by lock */
    volatile int reconnect_now;  /* set when the session id changes: skip the reconnect backoff */
    char *session_id;            /* guarded by lock; sent as Mcp-Session-Id on connect */
    int fails;                   /* consecutive failed stream attempts; SSE thread only */
};

/* ---- blocking mbedtls BIO over a socket fd ---- */
typedef struct
{
    int fd;
} sse_bio;

/* A peer that closes early must not kill the whole process with SIGPIPE. POSIX send() has
 * MSG_NOSIGNAL; Winsock never raises SIGPIPE. macOS has SO_NOSIGPIPE (set on the socket). */
#ifdef _WIN32
#define SSE_SEND_FLAGS 0
#elif defined(MSG_NOSIGNAL)
#define SSE_SEND_FLAGS MSG_NOSIGNAL
#else
#define SSE_SEND_FLAGS 0
#endif

static int sse_bio_send(void *ctx, const unsigned char *buf, size_t len)
{
    sse_bio *b = (sse_bio *)ctx;
    size_t sent = 0;
    while (sent < len)
    {
#ifdef _WIN32
        int n = send(b->fd, (const char *)buf + sent, (int)(len - sent), SSE_SEND_FLAGS);
#else
        ssize_t n = send(b->fd, buf + sent, len - sent, SSE_SEND_FLAGS);
#endif
        if (n <= 0)
            return MBEDTLS_ERR_SSL_WANT_WRITE;
        sent += (size_t)n;
    }
    return (int)len;
}

static int sse_bio_recv(void *ctx, unsigned char *buf, size_t len)
{
    sse_bio *b = (sse_bio *)ctx;
#ifdef _WIN32
    int n = recv(b->fd, (char *)buf, (int)len, 0);
#else
    ssize_t n = recv(b->fd, buf, len, 0);
#endif
    if (n > 0)
        return (int)n;
    if (n == 0)
        return MBEDTLS_ERR_SSL_CONN_EOF;
    return MBEDTLS_ERR_SSL_WANT_READ;
}

/* Case-insensitive substring search (strcasestr is GNU-only). */
static bool str_contains_nocase(const char *haystack, const char *needle)
{
    if (!haystack || !needle)
        return false;
    size_t nl = strlen(needle);
    for (const char *p = haystack; *p; p++)
    {
        size_t i = 0;
        while (i < nl && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == nl)
            return true;
    }
    return false;
}

/* Parse url into host/port/path. Copies into the client (owned). Returns false on bad URL. */
static bool parse_url(struct edc_https_sse_client *c, const char *url)
{
    const char *scheme = NULL;
    if (strncmp(url, "https://", 8) == 0) { scheme = url + 8; c->plaintext = false; }
    else if (strncmp(url, "http://", 7) == 0) { scheme = url + 7; c->plaintext = true; }
    if (!scheme || !*scheme)
        return false;
    const char *slash = strchr(scheme, '/');
    const char *colon = strchr(scheme, ':');
    if (colon && (!slash || colon < slash))
    {
        c->port = atoi(colon + 1);
        c->host = strndup(scheme, (size_t)(colon - scheme));
    }
    else
    {
        c->port = (url[4] == 's') ? 443 : 80; /* https:// vs http:// */
        c->host = strndup(scheme, slash ? (size_t)(slash - scheme) : strlen(scheme));
    }
    c->path = strdup(slash ? slash : "/");
    if (c->plaintext && c->host)
    {
        const bool loopback = strcasecmp(c->host, "localhost") == 0 || strcmp(c->host, "::1") == 0 ||
                              strncmp(c->host, "127.", 4) == 0;
        if (!loopback)
            /* Same reason as edc_https_client's warning: an explicit http:// URL is the user
             * asking for plaintext (an internal server without a certificate), but headers --
             * possibly credentials -- then cross the network unencrypted, so never silently. */
            log_warn("edc_https_sse_client: plaintext http:// to non-loopback host '%s' -- request headers, "
                     "including any credentials, are sent unencrypted",
                     c->host);
    }
    return c->host && c->path && c->port > 0;
}

/* One line per outage, not one per retry -- and nothing at all for the retries.
 *
 * The reconnect loop below runs for the life of the process (1s…60s backoff). A server that
 * answers the GET with 405 -- the ordinary case, since server-initiated push is optional in
 * MCP and most servers do not implement the standalone stream -- made every one of those
 * attempts a warning: a steady line per minute, tens of thousands over a working week, all
 * saying the same thing. The first failure is the news; recovery gets its own line with the
 * attempt count. In between there is silence: a debug build keeps DEBUG lines in the same
 * file, so "log the repeats at debug" buys nothing but a different label. */
static void sse_note_failure(struct edc_https_sse_client *c, const char *reason)
{
    if (c->fails++ == 0)
        log_warn("sse: %s -- retrying with backoff (silent from here until it recovers)", reason);
}

static void sse_note_success(struct edc_https_sse_client *c)
{
    if (c->fails > 0)
        log_info("sse: stream restored after %d failed attempt(s)", c->fails);
    c->fails = 0;
}

/* One connect + stream session. Returns when the connection ends (or on fatal setup error). */
static void stream_once(struct edc_https_sse_client *c)
{
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    char portbuf[16];
    snprintf(portbuf, sizeof(portbuf), "%d", c->port);
    int fd = -1;
    if (getaddrinfo(c->host, portbuf, &hints, &res) != 0 || !res)
        return;

    for (struct addrinfo *ai = res; ai; ai = ai->ai_next)
    {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
#if defined(__APPLE__) && defined(SO_NOSIGPIPE)
        {
            int set = 1;
            setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &set, sizeof(set));
        }
#endif
        /* Blocking connect with a 5s deadline via SO_SNDTIMEO is not portable; use a simple
         * non-blocking connect + select. */
        connect(fd, ai->ai_addr, (int)ai->ai_addrlen);
        /* Check connectivity by getting the socket error via a zero-timeout select. */
        fd_set wset;
        FD_ZERO(&wset); FD_SET(fd, &wset);
        struct timeval tv = {5, 0};
        int sel = select(fd + 1, NULL, &wset, NULL, &tv);
        if (sel <= 0)
        {
            SSE_CLOSE_FD(fd); fd = -1; continue;
        }
        int soerr = 0;
        socklen_t elen = sizeof(soerr);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, (char *)&soerr, &elen);
        if (soerr != 0) { SSE_CLOSE_FD(fd); fd = -1; continue; }
        break;
    }
    freeaddrinfo(res);
    if (fd < 0)
        return;
    uv_mutex_lock(&c->lock);
    c->current_fd = fd;
    uv_mutex_unlock(&c->lock);

    /* TLS (or plaintext for loopback http://). */
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_x509_crt cacert;
    bool use_tls = !c->plaintext;
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&drbg);
    mbedtls_ssl_init(&ssl);
    mbedtls_ssl_config_init(&conf);
    mbedtls_x509_crt_init(&cacert);
    if (mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy, NULL, 0) != 0)
        goto cleanup;
    if (mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) != 0)
        goto cleanup;
    mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &drbg);
    if (use_tls)
    {
        if (c->cacert && mbedtls_x509_crt_parse_file(&cacert, c->cacert) == 0)
        {
            mbedtls_ssl_conf_ca_chain(&conf, &cacert, NULL);
            mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_REQUIRED);
        }
        else
            mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_NONE);
    }
    sse_bio bio = {fd};
    if (use_tls)
    {
        if (mbedtls_ssl_setup(&ssl, &conf) != 0)
            goto cleanup;
        mbedtls_ssl_set_hostname(&ssl, c->host);
        mbedtls_ssl_set_bio(&ssl, &bio, sse_bio_send, sse_bio_recv, NULL);
        while (mbedtls_ssl_handshake(&ssl) == MBEDTLS_ERR_SSL_WANT_READ ||
               mbedtls_ssl_handshake(&ssl) == MBEDTLS_ERR_SSL_WANT_WRITE) {}
        if (ssl.private_state != MBEDTLS_SSL_HANDSHAKE_OVER)
            goto cleanup;
    }

    /* Send GET with SSE accept + session id + configured headers. */
    sds req = sdscatprintf(sdsempty(), "GET %s HTTP/1.1\r\nHost: %s\r\nAccept: text/event-stream\r\n"
                                       "Connection: keep-alive\r\n", c->path, c->host);
    uv_mutex_lock(&c->lock);
    if (c->session_id && *c->session_id)
        req = sdscatprintf(req, "Mcp-Session-Id: %s\r\n", c->session_id);
    uv_mutex_unlock(&c->lock);
    if (c->headers)
    {
        cJSON *h = NULL;
        cJSON_ArrayForEach(h, c->headers)
            if (cJSON_IsString(h) && h->string)
                req = sdscatprintf(req, "%s: %s\r\n", h->string, h->valuestring);
    }
    req = sdscat(req, "\r\n");
    int wr = use_tls ? mbedtls_ssl_write(&ssl, (const unsigned char *)req, sdslen(req))
                     : sse_bio_send(&bio, (const unsigned char *)req, sdslen(req));
    sdsfree(req);
    if (wr < 0)
        goto cleanup;

    /* Read status line + headers (until blank line). Require 2xx + text/event-stream. */
    sds head = sdsempty();
    char byte;
    int last3 = 0;
    while (!c->stopping)
    {
        int n = use_tls ? mbedtls_ssl_read(&ssl, (unsigned char *)&byte, 1) : sse_bio_recv(&bio, (unsigned char *)&byte, 1);
        if (n <= 0) goto cleanup;
        head = sdscatlen(head, &byte, 1);
        if (sdslen(head) >= 4 && strcmp(head + sdslen(head) - 4, "\r\n\r\n") == 0) break;
    }
    if (strncmp(head, "HTTP/1.1 2", 10) != 0 && strncmp(head, "HTTP/1.0 2", 10) != 0)
    {
        /* Status line only: the old message pasted 60 bytes of the head, headers and their
         * CRLFs included, so one failure wrote several log lines. */
        size_t eol = 0;
        while (eol < sdslen(head) && head[eol] != '\r' && head[eol] != '\n') eol++;
        sds reason = sdscatprintf(sdsempty(), "non-2xx response: %.*s", (int)eol, head);
        sse_note_failure(c, reason);
        sdsfree(reason);
        sdsfree(head);
        goto cleanup;
    }
    bool is_sse = str_contains_nocase(head, "text/event-stream");
    sdsfree(head);
    if (!is_sse)
    {
        sse_note_failure(c, "response is not text/event-stream");
        goto cleanup;
    }
    sse_note_success(c);
    c->fn(c->ctx, EDC_SSE_EVENT_CONNECTED, NULL);

    /* Stream body: accumulate lines, dispatch on blank line. Each event's data: lines are
     * joined with '\n' (SSE spec) and delivered as one payload. */
    sds buf = sdsempty();
    while (!c->stopping)
    {
        int n = use_tls ? mbedtls_ssl_read(&ssl, (unsigned char *)&byte, 1) : sse_bio_recv(&bio, (unsigned char *)&byte, 1);
        if (n <= 0) break;
        buf = sdscatlen(buf, &byte, 1);
        if (sdslen(buf) >= 2 && strcmp(buf + sdslen(buf) - 2, "\n\n") == 0)
        {
            /* One event. Collect data: lines. */
            int nlines = 0;
            char **lines = sdssplitlen(buf, (ssize_t)sdslen(buf), "\n", 1, &nlines);
            sds joined = NULL;
            for (int i = 0; i < nlines; i++)
            {
                sds line = sdstrim(sdsnew(lines[i]), " \t\r");
                if (strncmp(line, "data:", 5) == 0)
                {
                    sds payload = sdstrim(sdscat(sdsempty(), line + 5), " ");
                    if (joined) { joined = sdscat(joined, "\n"); joined = sdscatsds(joined, payload); }
                    else joined = payload;
                }
                sdsfree(line);
            }
            if (lines) sdsfreesplitres(lines, nlines);
            if (joined)
            {
                c->fn(c->ctx, EDC_SSE_EVENT_EVENT, joined);
                sdsfree(joined);
            }
            sdsclear(buf);
        }
        /* Guard against unbounded growth if a server never sends a blank line. */
        if (sdslen(buf) > 1024 * 1024)
            sdsclear(buf);
    }
    sdsfree(buf);

cleanup:
    uv_mutex_lock(&c->lock);
    if (c->current_fd == fd) c->current_fd = -1;
    uv_mutex_unlock(&c->lock);
    if (use_tls && ssl.private_state == MBEDTLS_SSL_HANDSHAKE_OVER)
        mbedtls_ssl_close_notify(&ssl);
    mbedtls_x509_crt_free(&cacert);
    mbedtls_ssl_config_free(&conf);
    mbedtls_ssl_free(&ssl);
    mbedtls_ctr_drbg_free(&drbg);
    mbedtls_entropy_free(&entropy);
    SSE_CLOSE_FD(fd);
}

static void sse_thread(void *arg)
{
    struct edc_https_sse_client *c = (struct edc_https_sse_client *)arg;
    int delay_ms = 1000;
    while (!c->stopping)
    {
        stream_once(c);
        if (c->stopping) break;
        /* A session-id change interrupts stream_once on purpose: reconnect at once with the new
         * id, without reporting a spurious "connection lost" or waiting out the backoff. */
        if (c->reconnect_now)
        {
            c->reconnect_now = 0;
            delay_ms = 1000;
            continue;
        }
        if (!c->stopping)
            c->fn(c->ctx, EDC_SSE_EVENT_DISCONNECTED, sdsnew("connection lost"));
        /* Interruptible backoff sleep. A session change during the sleep shortens it so the
         * caller learns the new id promptly instead of waiting up to 60s. */
        for (int waited = 0; waited < delay_ms && !c->stopping; waited += 50)
        {
            if (c->reconnect_now)
            {
                c->reconnect_now = 0;
                delay_ms = 1000;
                break;
            }
            uv_sleep(50);
        }
        if (delay_ms < 60000) delay_ms *= 2;
    }
}

struct edc_https_sse_client *edc_https_sse_client_new(const char *url, const char *cacert,
                                                       cJSON *headers, edc_sse_event_fn fn, void *ctx)
{
    if (!url || !fn)
        return NULL;
    struct edc_https_sse_client *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    if (!parse_url(c, url))
    {
        free(c->host); free(c->path); free(c);
        return NULL;
    }
    c->url = strdup(url);
    c->cacert = cacert ? strdup(cacert) : NULL;
    c->headers = headers;
    c->fn = fn;
    c->ctx = ctx;
    c->current_fd = -1;
    uv_mutex_init(&c->lock);
    if (uv_thread_create(&c->thread, sse_thread, c) != 0)
    {
        uv_mutex_destroy(&c->lock);
        free(c->url); free(c->cacert); free(c->host); free(c->path); free(c);
        return NULL;
    }
    return c;
}

void edc_https_sse_client_set_session_id(struct edc_https_sse_client *c, const char *session_id)
{
    if (!c)
        return;
    uv_mutex_lock(&c->lock);
    bool changed = (session_id ? (c->session_id == NULL || strcmp(c->session_id, session_id) != 0)
                               : c->session_id != NULL);
    free(c->session_id);
    c->session_id = session_id ? strdup(session_id) : NULL;
    int fd = changed ? c->current_fd : -1;
    if (changed)
        c->reconnect_now = 1;
    uv_mutex_unlock(&c->lock);
    /* The GET is opened when this client is constructed -- before the POST handshake learns the
     * session id -- so that first stream carries no Mcp-Session-Id. When the id arrives (or
     * changes after a 404), interrupt the live stream so the reconnect immediately re-GETs with
     * the new id instead of waiting out the 1s..60s backoff. shutdown() wakes a thread blocked
     * in recv()/ssl_read(); stream_once's cleanup clears current_fd and the loop reconnects. */
    if (fd >= 0)
    {
#ifdef _WIN32
        shutdown((SOCKET)fd, SD_BOTH);
#else
        shutdown(fd, SHUT_RDWR);
#endif
    }
}

void edc_https_sse_client_free(struct edc_https_sse_client *c)
{
    if (!c)
        return;
    c->stopping = 1;
    /* Wake a thread blocked in recv()/ssl_read() so it can observe stopping. */
    uv_mutex_lock(&c->lock);
    if (c->current_fd >= 0)
    {
#ifdef _WIN32
        shutdown((SOCKET)c->current_fd, SD_BOTH);
#else
        shutdown(c->current_fd, SHUT_RDWR);
#endif
    }
    uv_mutex_unlock(&c->lock);
    uv_thread_join(&c->thread);
    uv_mutex_destroy(&c->lock);
    free(c->session_id);
    free(c->url);
    free(c->cacert);
    free(c->host);
    free(c->path);
    free(c);
}
