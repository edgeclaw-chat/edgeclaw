#include "edc_https_client.h"
#include "edc_https_client_internal.h"
#include "edc_proxy.h"

/* strcasecmp/strncasecmp are POSIX; MSVC has only _stricmp/_strnicmp. edc_compat.h is where
 * this repository maps them, and it is what every other file using them includes -- omitting
 * it built fine on Linux and failed to LINK on Windows with "unresolved external symbol
 * strcasecmp", which is a CI-only failure by construction. tools/check_portability.py exists
 * so the next file that forgets is caught before the push. */
#include "edc_compat.h"

#include "llhttp.h"

/* How many 3xx hops a single logical request may follow. GitHub's release download is one
 * hop (github.com -> objects.githubusercontent.com); five leaves room for a CDN re-shuffle
 * while still making a redirect loop terminate. */
#define EDC_HTTPS_MAX_REDIRECTS 5
#include "log.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/ssl.h"
#include "sds.h"
#include "utlist.h"
#include "uv.h"
#include "yuarel.h"
#include <stdlib.h>
#include <string.h>
#include "edc_list.h"

#define EDC_CONTAINER_OF(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))

struct edc_https_client
{
    uv_loop_t loop;
    uv_thread_t thread;
    uv_async_t work_async;
    uv_async_t stop_async;

    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context ctr_drbg;
    mbedtls_ssl_config ssl_conf;
    mbedtls_x509_crt cacert;

    struct edc_work *work_queue;
    uv_mutex_t work_mutex;
};

struct edc_work
{
    char *url;
    edc_https_event_fn fn;
    void *priv;
    int redirects_left; /* how many more 3xx hops this request may follow */
    struct edc_work *next;
};

struct edc_https_buf_list
{
    uv_buf_t buf;
    size_t offset;
    struct edc_https_buf_list *next;
};

struct edc_https_buf_list *edc_https_buf_list_node(const uv_buf_t *buf, size_t offset)
{
    struct edc_https_buf_list *node = malloc(sizeof(struct edc_https_buf_list));
    node->buf = *buf;
    node->offset = offset;
    node->next = NULL;
    return node;
}

struct edc_https_request
{
    uv_tcp_t socket;
    uv_connect_t conn;
    uv_timer_t timer; /* in-flight fallback deadline: the exit when the peer connects but never replies */
    mbedtls_ssl_context ssl;
    struct edc_https_buf_list *mbedtls_recv_bufs;
    struct edc_https_buf_list *mbedtls_send_bufs;
    bool writing;

    /* The first bytes the peer sent before the handshake completed, kept so a failure can say
     * WHAT it got instead of naming mbedtls. A gateway or captive portal that answers plaintext
     * HTTP on a TLS port is a common failure, and "handshake error" sends the reader looking for
     * the wrong thing (a CA problem) -- see edc_https_client_drive_mbedtls_hs. */
    char handshake_peek[64];
    size_t handshake_peek_len;
    bool handshake_done;

    llhttp_t parser;
    llhttp_settings_t parser_settings;

    struct yuarel url_parser;
    sds url;

    /* The request target, leading slash included. Computed once at creation because
     * yuarel_parse() stores the path WITHOUT one -- see edc_https_request_get_path(). */
    sds request_target;

    struct edc_https_client *client;
    edc_https_event_fn fn;

    struct edc_https_header header;

    /* HTTP status of the response (0 until the status line is parsed, and 0 on a
     * transport failure — no response at all). llhttp gives it in
     * on_headers_complete; without this the status was simply dropped, so a 400
     * (bad request / context overflow) and a 429 (rate limit) looked identical. */
    int status_code;

    /* Optional per-request deadline override, installed by edc_https_request_set_timeout()
     * from the HS callback. 0 = use the global edc_https_timeout_ms(); a negative value means
     * "client timer disabled" (the caller measures its own deadline). |idle_deadline| makes the
     * timer an INACTIVITY deadline: every body chunk restarts it, so a long-lived SSE stream
     * stays alive as long as bytes keep arriving. Without it the timer stays a total deadline.
     * Both are zero-initialized by calloc in edc_https_request_new(). */
    int request_timeout_ms;
    bool idle_deadline;

    /* Plaintext HTTP (http:// scheme on loopback only). Set in edc_https_request_new().
     * Skips the TLS handshake entirely: bytes go to/from llhttp directly. Remote http://
     * targets are refused synchronously in connect() -- plaintext only makes sense for a
     * local MCP server, never for credentials over a network. */
    bool plaintext;

    sds current_header_field;
    sds current_header_value;
    bool header_in_field;

    void *priv;

    /* This request still owes libuv some close callbacks (one for socket + one for timer,
     * set to 2 at creation). Both handles are embedded in this struct, and libuv keeps
     * reading/writing this memory until the close callbacks have run (uv__finish_close's
     * final uv__queue_remove(&handle->handle_queue)) -- so free() must wait for both, see
     * edc_https_request_release. */
    int pending_closes;

    /* A name lookup in flight, or NULL. Counted in |pending_closes| like the two handles:
     * getaddrinfo is a uv_req, so uv_walk() cannot see it and the close callbacks know
     * nothing about it. Without this reference, teardown's two close callbacks reach zero and
     * free the request while the resolver still holds a pointer to it -- and the completion
     * then writes into freed memory. ASan found exactly that (edc_https_on_resolved ->
     * uv_is_closing on a freed request) once the drain loop started letting the lookup finish
     * during teardown. Kept here as well as counted so teardown can cancel it. */
    uv_getaddrinfo_t *resolver;

    /* The whole address list from the lookup, and where the connect attempt has got to.
     *
     * Both families are asked for and every address is tried in turn, because one of them can
     * be unusable while the other is fine -- IPv4 is blocked on some networks (a reset during
     * the handshake) while IPv6 works, and the reverse happens where IPv6 is configured but
     * not routed. The lookup usually returns IPv4 first, so "take the first result" was a
     * silent dependency on IPv4 being reachable; on a network where it is not, every https
     * request to such a host failed with "connection reset by peer" while curl (which does try
     * the next address) worked. |addrs| is owned here and freed when the request is. */
    struct addrinfo *addrs;
    struct addrinfo *try_addr;
    /* Which family the current pass is offering: 0 = IPv6 only, 1 = IPv4 only.
     *
     * Two passes rather than one list in lookup order. The lookup usually answers IPv4 first,
     * and on some networks an IPv4 connection to a host is accepted and then RESET during the
     * TLS handshake -- so the failure does not even come back from connect(), where picking the
     * next address would be enough. Offering IPv6 first avoids that path entirely; the IPv4
     * pass still runs when there is no IPv6 address, or when IPv6 turns out to be unusable. */
    int addr_phase;
    /* Set while a failed connect is handing over to the next address: the socket's close
     * callback must re-arm rather than release the request. */
    bool retry_pending;

    /* Proxy CONNECT tunnel, decided once per request (see edc_proxy.h).
     *
     * |proxy_host| is where the TCP connection actually goes; the TLS handshake and the
     * request still name the target host, which is the point of CONNECT. proxy_state:
     *   0 = not tunnelled yet (send CONNECT once TCP is up)
     *   1 = CONNECT sent, reading the proxy's reply
     *   2 = tunnel established, TLS owns the socket from here
     * |proxy_reply| accumulates the reply while state is 1. */
    sds proxy_host;
    int proxy_port;
    sds proxy_auth;
    int proxy_state;
    sds proxy_reply;

    /* Redirect following (301/302/303/307/308). |location| is the raw Location header of a
     * 3xx response; |redirecting| means this response is being discarded in favour of a new
     * request, so no body or CLOSE is delivered to the caller. |redirects_left| is the budget
     * left, counted down hop by hop -- a redirect loop must end in an error, not spin. */
    sds location;
    int redirects_left;
    bool redirecting;
    bool redirect_failed; /* the chain was abandoned (loop/limit/plaintext); ERROR was emitted */

    /* The port to connect to: the one the URL names, or the scheme's default (80 for plaintext
     * http, 443 for https). Decided once in edc_https_request_new so that the address lookup,
     * the forced-IPv6 test hook and the proxy CONNECT all agree -- they used to each carry
     * their own ": 443" default, which silently sent a plaintext http://host/path to 443. */
    int port;

    /* Whether mbedtls_ssl_setup has already run on |ssl|. The context is set up per CONNECTION,
     * not per request, because a handshake failure hands over to the next address -- and
     * mbedtls_ssl_setup on an already-configured context leaks what it allocated. */
    bool tls_started;

    /* The numeric address the current attempt is connected to, for error messages. A name with
     * several addresses can have one that is broken, and "which one" is the first thing anyone
     * needs to know -- measured on a host whose DNS rotated between a working gateway and one
     * answering plaintext HTTP on 443. */
    char peer_addr[64];
    int peer_port;
};

static int edc_https_on_header_field(llhttp_t *http, const char *at, size_t len)
{
    struct edc_https_request *req = EDC_CONTAINER_OF(http, struct edc_https_request, parser);

    if (!req->header_in_field && req->current_header_value)
    {
        req->header.field = req->current_header_field;
        req->header.value = req->current_header_value;

        /* Keep the Location of a 3xx before the event is emitted: the redirect decision is
         * taken in on_headers_complete, by which time these buffers are already gone. */
        if (req->current_header_field && strcasecmp(req->current_header_field, "location") == 0)
        {
            sdsfree(req->location);
            req->location = sdsdup(req->current_header_value);
        }

        req->fn(req, EDC_HTTPS_EVENT_HEADER, &req->header);
        sdsfree(req->current_header_field);
        sdsfree(req->current_header_value);
        req->current_header_field = NULL;
        req->current_header_value = NULL;
    }

    req->header_in_field = true;
    req->current_header_field = sdscatlen(req->current_header_field ? req->current_header_field : sdsempty(), at, len);
    return 0;
}

static int edc_https_on_header_value(llhttp_t *http, const char *at, size_t len)
{
    struct edc_https_request *req = EDC_CONTAINER_OF(http, struct edc_https_request, parser);

    req->header_in_field = false;
    req->current_header_value = sdscatlen(req->current_header_value ? req->current_header_value : sdsempty(), at, len);
    return 0;
}

/* The statuses that mean "ask somewhere else". 304 is deliberately NOT here: it is a cache
 * validator for the request we already made, not a new location. */
bool edc_https_status_is_redirect(int status)
{
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

/* Resolve |location| against the URL that produced it.
 *
 * Covers the three forms a release redirect actually uses: an absolute URL, a
 * protocol-relative one ("//host/path"), and an absolute path ("/path"). A relative path is
 * also handled, against the base path's directory, though GitHub does not emit one.
 *
 * Returns NULL when the target is not https. A redirect that downgrades to plaintext is
 * refused outright: the signature check would still catch a tampered archive, but the
 * request pattern -- and, for other callers of this client, possibly more -- would be on the
 * wire in the clear for no reason.
 */
sds edc_https_resolve_redirect(const char *base_url, const char *location)
{
    if (!location || !location[0])
        return NULL;

    if (strncasecmp(location, "https://", 8) == 0)
        return sdsnew(location);
    if (strncasecmp(location, "http://", 7) == 0)
    {
        log_error("edc_https_client: refusing a redirect to plaintext http: %s", location);
        return NULL;
    }

    /* Everything below needs the base's scheme and authority. */
    sds base = sdsnew(base_url);
    struct yuarel parsed;
    if (yuarel_parse(&parsed, base) < 0)
    {
        sdsfree(base);
        return NULL;
    }
    const int port = parsed.port;

    sds out;
    if (location[0] == '/' && location[1] == '/')
    {
        out = sdscatprintf(sdsempty(), "https:%s", location);
    }
    else
    {
        sds origin = port > 0 && port != 443 ? sdscatprintf(sdsempty(), "https://%s:%d", parsed.host, port)
                                             : sdscatprintf(sdsempty(), "https://%s", parsed.host);
        if (location[0] == '/')
        {
            out = sdscatprintf(origin, "%s", location);
        }
        else
        {
            /* Relative to the base path's directory. yuarel_parse leaves `path` WITHOUT a
             * leading '/' (its callers prepend one when building the request line), so the
             * slash is added here -- omitting it produced "https://hostdir/file". */
            const char *path = parsed.path ? parsed.path : "";
            const char *slash = strrchr(path, '/');
            const size_t dir_len = slash ? (size_t)(slash - path) + 1 : 0;
            out = sdscatprintf(origin, "/%.*s%s", (int)dir_len, path, location);
        }
    }

    sdsfree(base);
    return out;
}

/* Hand a follow-up request to the client's work queue. Mirrors
 * edc_https_client_connect()'s enqueue, minus the URL validation it already did once. */
static void edc_https_enqueue_work(struct edc_https_client *client, const char *url, edc_https_event_fn fn,
                                   void *priv, int redirects_left)
{
    struct edc_work *work = malloc(sizeof(struct edc_work));
    if (!work)
        return;
    work->url = strdup(url);
    if (!work->url)
    {
        free(work);
        return;
    }
    work->fn = fn;
    work->priv = priv;
    work->redirects_left = redirects_left;
    work->next = NULL;

    uv_mutex_lock(&client->work_mutex);
    EDC_LL_APPEND(struct edc_work, client->work_queue, work);
    uv_mutex_unlock(&client->work_mutex);

    uv_async_send(&client->work_async);
}

/* What to do with a response, decided from (status, has Location, budget left).
 *
 * Pulled out of on_headers_complete so every combination is testable without a socket: the
 * three inputs are all the decision needs, and the callback that uses it is then a thin
 * assignment plus the deferred close.
 */
edc_https_redirect_action edc_https_redirect_decide(int status, bool has_location, int redirects_left)
{
    /* A 3xx with no Location cannot be followed and cannot be interpreted as the resource
     * either -- but it is also not a redirect loop. It is delivered as a normal response, so
     * the caller sees the status and can decide (the update path treats any non-2xx as "no
     * update available"). Failing it here would turn a server quirk into a visible error. */
    if (!edc_https_status_is_redirect(status))
        return EDC_HTTPS_REDIRECT_NONE;
    if (!has_location)
        return EDC_HTTPS_REDIRECT_NONE;
    if (redirects_left > 0)
        return EDC_HTTPS_REDIRECT_FOLLOW;
    return EDC_HTTPS_REDIRECT_FAIL;
}

static int edc_https_on_headers_complete(llhttp_t *http)
{
    struct edc_https_request *req = EDC_CONTAINER_OF(http, struct edc_https_request, parser);

    req->status_code = http->status_code;

    if (req->current_header_value)
    {
        req->header.field = req->current_header_field;
        req->header.value = req->current_header_value;
        if (req->current_header_field && strcasecmp(req->current_header_field, "location") == 0)
        {
            sdsfree(req->location);
            req->location = sdsdup(req->current_header_value);
        }
        req->fn(req, EDC_HTTPS_EVENT_HEADER, &req->header);
        sdsfree(req->current_header_field);
        req->current_header_field = NULL;
        sdsfree(req->current_header_value);
        req->current_header_value = NULL;
    }
    else if (req->current_header_field)
    {
        sdsfree(req->current_header_field);
        req->current_header_field = NULL;
    }

    /* Decide about a 3xx here, where the status and Location are both known. The close is
     * deferred to on_message_complete: closing the socket from inside the parser callback
     * pulls the buffer out from under llhttp_execute. */
    switch (edc_https_redirect_decide(req->status_code, req->location != NULL, req->redirects_left))
    {
    case EDC_HTTPS_REDIRECT_FOLLOW:
        req->redirecting = true;
        break;
    case EDC_HTTPS_REDIRECT_FAIL:
        log_error("edc_https_client: too many redirects, last was %d to %s", req->status_code,
                  req->location);
        {
            sds message = sdscatprintf(sdsempty(), "too many redirects (last %d to %s)", req->status_code,
                                       req->location);
            req->fn(req, EDC_HTTPS_EVENT_ERROR, message);
            sdsfree(message);
        }
        req->redirecting = true; /* discard the body, but report the failure */
        req->redirect_failed = true;
        break;
    case EDC_HTTPS_REDIRECT_NONE:
    default:
        break;
    }

    return 0;
}

static void edc_https_on_timeout(uv_timer_t *timer);

static int edc_https_on_body(llhttp_t *http, const char *at, size_t length)
{
    struct edc_https_request *req = EDC_CONTAINER_OF(http, struct edc_https_request, parser);

    /* The body of a response we are about to discard. Handing it to the caller would make it
     * parse a redirect page as if it were the resource it asked for. */
    if (req->redirecting)
        return 0;

    /* Idle deadline: a body chunk is activity, so restart the timer from now. uv_timer_again()
     * only re-arms timers started with a non-zero repeat, so re-arm explicitly with the same
     * callback and a zero repeat. Only when the caller opted into idle semantics (via
     * edc_https_request_set_timeout); the default total deadline is never extended. */
    if (req->idle_deadline && req->request_timeout_ms > 0)
        uv_timer_start(&req->timer, edc_https_on_timeout, (uint64_t)req->request_timeout_ms, 0);

    char *data = malloc(length);
    memcpy(data, at, length);
    uv_buf_t buf = uv_buf_init(data, (unsigned int)length);
    req->fn(req, EDC_HTTPS_EVENT_MSG, &buf);
    /* caller owns buf.base, must free it */
    return 0;
}

static void edc_https_on_tcp_close(uv_handle_t *handle);

static int edc_https_on_message_complete(llhttp_t *http)
{
    struct edc_https_request *req = EDC_CONTAINER_OF(http, struct edc_https_request, parser);

    /* A redirect is fully read: stop listening. The close path below is where the follow-up
     * request is queued (or, when the chain failed, where the caller is told it is over). */
    if (req->redirecting && !uv_is_closing((uv_handle_t *)req))
        uv_close((uv_handle_t *)req, edc_https_on_tcp_close);

    return 0;
}

/* The in-flight request's fallback deadline. Every step
 * of a task must have a kernel-guaranteed exit -- when the peer connects but never
 * replies, today it would wait FOREVER (the HTTPS side had no timer at all, the only
 * in-flight operation in the repo with no exit).
 *
 * This is a TOTAL deadline, not an idle one: the response is non-streaming
 * (edc_llm_actor.c only finishes on the complete JSON), so no data flows during
 * generation to keep it alive. The default is therefore very loose -- better not to
 * kill a live call; use EDGECLAW_HTTPS_TIMEOUT_MS to tighten it (also test-friendly: a
 * fixture can hit the deadline in seconds without waiting). Raised 120s -> 300s: a
 * fold/curation input can be a few hundred KB, and a 1M-window model may need more than
 * two minutes to finish a long summary on a non-streaming call. */
#define EDC_HTTPS_DEFAULT_TIMEOUT_MS 300000

static int edc_https_timeout_ms(void)
{
    const char *env = getenv("EDGECLAW_HTTPS_TIMEOUT_MS");
    if (env && *env)
    {
        long v = strtol(env, NULL, 10);
        if (v > 0)
            return (int)v;
    }
    return EDC_HTTPS_DEFAULT_TIMEOUT_MS;
}

static void edc_https_on_timeout(uv_timer_t *timer);

/* Plaintext http:// is accepted for ANY host, loopback or not.
 *
 * It used to be loopback-only. That refused the one case enterprise users actually have: an
 * MCP server on the internal network speaking http because it never got a certificate. Writing
 * an explicit http:// URL is the request for plaintext -- there is nothing else it can mean --
 * so honouring it is the caller's decision, not ours to second-guess. What we must not do is
 * let plaintext happen by ACCIDENT (a redirect downgrading https to http), which is still
 * refused; and a remote plaintext target is loud in the log, because headers such as
 * Authorization cross the network in the clear.
 *
 * Accept the conventional loopback spellings; an IPv6 literal arrives without brackets from
 * yuarel. */
static bool edc_https_is_loopback_host(const char *host)
{
    if (!host || !*host)
        return false;
    if (strcasecmp(host, "localhost") == 0 || strcmp(host, "::1") == 0)
        return true;
    return strncmp(host, "127.", 4) == 0; /* 127.0.0.1, 127.0.0.2, ... */
}

/* True when the URL names plaintext http:// -- loopback or not. Used both at connect() time
 * and in request_new to pick the transport (raw bytes to llhttp instead of TLS). */
static bool edc_https_url_is_plaintext(const char *url)
{
    return url && strncasecmp(url, "http://", 7) == 0;
}

/* ── Warn at most once per (kind, host) ──
 * These warnings describe a property of the SERVER, not of the request. An MCP server reached
 * over http:// is one POST per tool call, and the proxy decision is the same for every request
 * to a host -- so logging per request turned one setting into tens of thousands of identical
 * lines, buried the line that mattered and made the log unreadable. The first line says
 * everything the thousandth would; repeats drop to log_debug, which a release build filters out
 * and a debug build keeps as a trail.
 *
 * A small fixed table, not a hash: past EDC_HTTPS_WARNED_MAX distinct (kind, host) pairs we
 * stop remembering rather than grow without bound. Eight plaintext or proxy-broken hosts in one
 * process is not a deployment that exists. */
#define EDC_HTTPS_WARNED_MAX 8
static uv_once_t warned_once = UV_ONCE_INIT;
static uv_mutex_t warned_lock;
static char *warned_keys[EDC_HTTPS_WARNED_MAX];
static int warned_count;

static void edc_https_warned_init(void)
{
    uv_mutex_init(&warned_lock);
}

/* warned_keys[] holds one sds per distinct (kind, host) pair for the life of the process.
 * Nothing in a request's ordinary teardown frees it, so any entry still present at exit is
 * reported by valgrind as possibly lost (record 17). Free the whole table, reset the count,
 * and leave the entries NULL so a second call (atexit after an explicit free) is harmless.
 * The mutex stays valid for the process lifetime -- once the count is zero, no further
 * lookup touches these slots, and a later warn would simply re-add an entry. */
void edc_https_client_global_cleanup(void)
{
    uv_once(&warned_once, edc_https_warned_init);
    uv_mutex_lock(&warned_lock);
    for (int i = 0; i < warned_count; i++)
    {
        sdsfree(warned_keys[i]);
        warned_keys[i] = NULL;
    }
    warned_count = 0;
    uv_mutex_unlock(&warned_lock);
}

static void edc_https_warned_register_atexit(void)
{
    static bool registered = false;
    if (!registered)
    {
        atexit(edc_https_client_global_cleanup);
        registered = true;
    }
}

static bool edc_https_warn_first_time(const char *kind, const char *host)
{
    uv_once(&warned_once, edc_https_warned_init);
    const char *h = host ? host : "?";
    bool first = false;
    uv_mutex_lock(&warned_lock);
    int i = 0;
    for (; i < warned_count; i++)
    {
        size_t klen = strlen(kind);
        if (strncmp(warned_keys[i], kind, klen) == 0 && warned_keys[i][klen] == '|' &&
            strcmp(warned_keys[i] + klen + 1, h) == 0)
            break;
    }
    if (i == warned_count)
    {
        first = true; /* not seen before: this line is news */
        if (warned_count < EDC_HTTPS_WARNED_MAX)
        {
            edc_https_warned_register_atexit();
            warned_keys[warned_count++] = sdscatprintf(sdsempty(), "%s|%s", kind, h);
        }
    }
    uv_mutex_unlock(&warned_lock);
    return first;
}

static struct edc_https_request *edc_https_request_new(struct edc_https_client *client, const char *url,
                                                       edc_https_event_fn fn, void *priv, int redirects_left)
{
    /* calloc, not malloc: this struct has grown several flags over time (tool_only-style
     * booleans, retry_pending, addr_phase) and each one was a chance to read an uninitialised
     * value on a path that does not set it. UBSan caught exactly that: a load of 190 as a
     * `bool` in edc_https_on_tcp_close, from a request that never went through the retry path.
     * Zeroing once here means a new field starts as "off" without every future addition having
     * to remember an explicit initialiser. */
    struct edc_https_request *req = calloc(1, sizeof(struct edc_https_request));
    if (!req)
        return NULL;
    req->client = client;
    req->priv = priv;
    req->fn = fn;
    req->header.field = NULL;
    req->header.value = NULL;
    req->header.next = NULL;

    req->status_code = 0;
    req->current_header_field = NULL;
    req->current_header_value = NULL;
    req->header_in_field = true;
    req->location = NULL;
    req->redirects_left = redirects_left;
    req->redirecting = false;

    llhttp_settings_init(&req->parser_settings);
    req->parser_settings.on_body = edc_https_on_body;
    req->parser_settings.on_header_field = edc_https_on_header_field;
    req->parser_settings.on_header_value = edc_https_on_header_value;
    req->parser_settings.on_headers_complete = edc_https_on_headers_complete;
    req->parser_settings.on_message_complete = edc_https_on_message_complete;

    llhttp_init(&req->parser, HTTP_RESPONSE, &req->parser_settings);

    req->mbedtls_recv_bufs = NULL;
    req->mbedtls_send_bufs = NULL;
    req->writing = false;
    req->url = sdsnew(url);
    if (yuarel_parse(&req->url_parser, req->url) < 0)
    {
        log_error("edc_https_client: invalid url: %s", url);
        sdsfree(req->url);
        free(req);
        return NULL;
    }
    req->plaintext = edc_https_url_is_plaintext(url);
    if (req->plaintext && !edc_https_is_loopback_host(req->url_parser.host))
    {
        /* Not refused, but never silent: this request will put its headers -- possibly
         * Authorization -- on the wire in the clear. A user who wrote http:// for an internal
         * server means it; anyone else should hear about it here rather than from a packet
         * capture. Once per host, not once per request: this is a property of the target
         * server, and a busy MCP session would otherwise repeat it thousands of times. No
         * repeat at debug level either -- a debug build keeps DEBUG lines in the same file, so
         * "quieter" has to mean silent or it is not quieter at all. */
        const char *host = req->url_parser.host ? req->url_parser.host : "?";
        if (edc_https_warn_first_time("plaintext", host))
            log_warn("edc_https_client: plaintext http:// to non-loopback host '%s' -- request headers, "
                     "including any credentials, are sent unencrypted",
                     host);
    }
    req->port = req->url_parser.port ? req->url_parser.port : (req->plaintext ? 80 : 443);

    /* yuarel stores the path without a leading '/'. Restore it once, here, so every caller
     * gets a usable request target instead of a fragment it has to know to repair. */
    {
        const char *p = req->url_parser.path;
        req->request_target = (p && p[0] == '/') ? sdsnew(p) : sdscatprintf(sdsempty(), "/%s", p ? p : "");
    }

    /* Decide the route once, here: the socket goes to the proxy when one applies, while the
     * TLS handshake and the Host header keep naming the target -- which is what CONNECT buys.
     * The decision is per request, not per client, because no_proxy is per host. */
    {
        struct edc_proxy proxy;
        const char *why = NULL;
        if (edc_proxy_resolve(req->url_parser.host, &proxy, &why))
        {
            req->proxy_host = proxy.host;
            req->proxy_port = proxy.port;
            req->proxy_auth = proxy.auth;
            req->proxy_state = 0;
            /* Same route decision for every request to this host: log it once, and stay quiet
             * after that (a repeated log_debug is not quieter -- a debug build keeps DEBUG
             * lines in the same file as INFO). */
            if (edc_https_warn_first_time("proxy", req->url_parser.host))
                log_info("edc_https_client: %s via proxy %s:%d", req->url_parser.host, req->proxy_host,
                         req->proxy_port);
        }
        else if (why)
        {
            /* Configured but unusable (a socks proxy, a malformed value). Said out loud rather
             * than silently going direct: a direct connection is exactly what the user's proxy
             * was meant to prevent, and on a locked-down network it just fails obscurely. Once
             * per host -- per request it is the same sentence forever. */
            if (edc_https_warn_first_time("no-proxy", req->url_parser.host))
                log_warn("edc_https_client: not using a proxy for %s: %s; connecting directly",
                         req->url_parser.host, why);
        }
    }

    /* The ssl context is initialized here, symmetric with mbedtls_ssl_free at teardown: a
     * request failing before the handshake (connect failure, timeout, closed at exit)
     * takes the same free path and must release it safely -- init used to happen only on
     * the handshake path, so reaching teardown another way freed an uninitialized
     * context. */
    mbedtls_ssl_init(&req->ssl);

    /* AF_UNSPEC, not uv_tcp_init(): the family is not known until the lookup answers, and the
     * answer may be either one. libuv then creates the socket when connecting, for whatever
     * family the address is. See the struct's note on |addrs|. */
    uv_tcp_init_ex(&client->loop, &req->socket, AF_UNSPEC);

    /* The timer starts at creation: connect failure, handshake failure, sent but no
     * reply -- all three hangs are covered. One-shot (repeat=0): the completion path
     * stops it, the expiry path takes the exact SAME route as a failure. */
    uv_timer_init(&client->loop, &req->timer);
    req->timer.data = req;
    uv_timer_start(&req->timer, edc_https_on_timeout, edc_https_timeout_ms(), 0);

    /* The socket + timer close-callback ledger (see the struct's note). */
    req->pending_closes = 2;
    return req;
}

/* ── Request teardown: socket and timer each owe a close callback ──
 * Both handles are embedded in struct edc_https_request, and libuv keeps reading/writing
 * this memory until the close callbacks have run (uv__finish_close's final
 * uv__queue_remove(&handle->handle_queue)). So free(req) must wait for BOTH -- whichever
 * closes last does not matter.
 *
 * The consequence of freeing early (measured on a real device): libuv treats the
 * reclaimed memory as a handle while unlinking and splices garbage into
 * loop->handle_queue; invisible at runtime (uv_run does not walk that chain), but at exit
 * edc_https_client_free()'s uv_walk() never finishes -- in the TUI that looks like
 * Ctrl+C hanging, 100% single-core userspace spin, and SIGINT/SIGTERM swallowed by
 * main.cpp's empty handler. */

static void edc_https_request_dispose(struct edc_https_request *req)
{
    struct edc_https_buf_list *node = req->mbedtls_recv_bufs;
    while (node)
    {
        struct edc_https_buf_list *next = node->next;
        free(node->buf.base);
        free(node);
        node = next;
    }

    node = req->mbedtls_send_bufs;
    while (node)
    {
        struct edc_https_buf_list *next = node->next;
        free(node->buf.base);
        free(node);
        node = next;
    }

    mbedtls_ssl_free(&req->ssl);
    /* The whole lookup result, not just the address that was tried: it is one allocation from
     * getaddrinfo and must be freed once, after the last attempt. */
    if (req->addrs)
        uv_freeaddrinfo(req->addrs);
    sdsfree(req->request_target);
    sdsfree(req->url);
    sdsfree(req->proxy_host);
    sdsfree(req->proxy_auth);
    sdsfree(req->proxy_reply);
    sdsfree(req->location);
    sdsfree(req->current_header_field);
    sdsfree(req->current_header_value);
    free(req);
}

/* One close callback arrived. Whoever is last does the actual free. */
static void edc_https_request_release(struct edc_https_request *req)
{
    if (--req->pending_closes > 0)
        return;
    edc_https_request_dispose(req);
}

static void edc_https_on_timer_close(uv_handle_t *handle)
{
    edc_https_request_release(EDC_CONTAINER_OF(handle, struct edc_https_request, timer));
}

/* Cancel the deadline: stop the timer + close (callback goes to edc_https_on_timer_close).
 * The expiry path may already have closed it; uv_is_closing blocks a double close -- that
 * callback counted on the earlier close. */
static void edc_https_request_close_timer(struct edc_https_request *req)
{
    uv_timer_stop(&req->timer);
    if (!uv_is_closing((uv_handle_t *)&req->timer))
        uv_close((uv_handle_t *)&req->timer, edc_https_on_timer_close);
}

int edc_https_client_connect(struct edc_https_client *client, const char *url, edc_https_event_fn fn, void *priv)
{
    if (!client || !url || !fn)
    {
        return -1;
    }

    /* Validate the URL up front so that ownership of @p priv is only taken when
     * the request can actually be created. yuarel_parse() is destructive, so it
     * must run on a throwaway copy rather than the caller's string. */
    {
        struct yuarel tmp;
        char *copy = strdup(url);
        if (!copy)
        {
            return -1;
        }
        int invalid = yuarel_parse(&tmp, copy) < 0;
        free(copy);
        if (invalid)
        {
            log_error("edc_https_client: invalid url: %s", url);
            return -1;
        }
        /* http:// is accepted for any host, loopback or not: an explicit plaintext URL is the
         * caller asking for plaintext (an internal MCP server without a certificate is the
         * ordinary case). request_new() warns when the host is not loopback. A redirect that
         * DOWNGRADES https to http is still refused -- that one would be plaintext by accident
         * rather than by request. */
    }

    struct edc_work *work = malloc(sizeof(struct edc_work));
    if (!work)
    {
        return -1;
    }
    work->url = strdup(url);
    if (!work->url)
    {
        free(work);
        return -1;
    }
    work->fn = fn;
    work->priv = priv;
    work->redirects_left = EDC_HTTPS_MAX_REDIRECTS;
    work->next = NULL;

    uv_mutex_lock(&client->work_mutex);
    EDC_LL_APPEND(struct edc_work, client->work_queue, work);
    uv_mutex_unlock(&client->work_mutex);

    uv_async_send(&client->work_async);
    return 0;
}

static void edc_https_on_tcp_close(uv_handle_t *handle);
/* Defined with the connect path further down; the close callback calls it to move on to the
 * next address after a failed connect. */
static void try_next_address(struct edc_https_request *req);
/* Same, for the state a failed attempt leaves behind: see its definition. */
static void edc_https_drop_pending_io(struct edc_https_request *req);
/* And for moving on after a HANDSHAKE failure, which happens after the connect succeeded
 * (the connect callback is not involved, so these are declared here too). */
static bool has_more_addresses(struct edc_https_request *req);
static void retry_next_address(struct edc_https_request *req);
/* Defined after the connect callback: the tunnel path reaches TLS through the same function. */
static void edc_https_start_tls(struct edc_https_request *req);
void edc_https_client_on_proxy_reply(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf);

const char *edc_https_request_get_host(struct edc_https_request *req)
{
    return req->url_parser.host;
}

const char *edc_https_request_get_path(struct edc_https_request *req)
{
    /* The request TARGET: an absolute path with a leading '/', which is what a request line
     * requires. "/" when the URL named no path at all.
     *
     * This used to return yuarel's own `path` field verbatim, and yuarel does not include the
     * leading slash -- "https://host/repos/x" parses to "repos/x". Four call sites build a
     * request line from this; three prepended their own '/' and worked, and the fourth did not:
     *
     *     GET repos/edgeclaw-chat/edgeclaw/releases HTTP/1.1
     *
     * which GitHub answers with 400 and an HTML error page. The update check read that page,
     * failed to parse it, and reported "nothing to offer" -- indistinguishable from being up
     * to date, so the fault was invisible until someone looked at the response.
     *
     * Returning the target rather than a fragment makes the correct call the easy one. */
    return req->request_target ? req->request_target : "/";
}

void *edc_https_request_get_priv(struct edc_https_request *req)
{
    return req->priv;
}

int edc_https_request_get_status(struct edc_https_request *req)
{
    return req->status_code;
}

/* Close a request handle exactly once.
 *
 * uv_close() asserts !uv__is_closing(handle), so reaching it twice is abort(), not a leak or
 * a warning. Twice is easy to reach: edc_https_client_free() uv_walk()s the loop and closes a
 * handle whose connect is still in flight, and libuv then reports that cancellation to the
 * connect callback as UV_ECANCELED -- so the callback's own uv_close() is the second one.
 * That is the offline-launch crash: the update check's 10s deadline expires with the connect
 * pending, teardown closes it, and the program dies in libuv's assert.
 *
 * Skipping the second close cannot skip a needed callback: the first close already scheduled
 * one, and it runs either way. */
static void edc_https_close_once(uv_handle_t *handle, uv_close_cb close_cb)
{
    if (!uv_is_closing(handle))
        uv_close(handle, close_cb);
}

static int edc_https_ssl_bio_send(void *ctx, const unsigned char *buf, size_t len);

void edc_https_request_set_timeout(struct edc_https_request *req, int timeout_ms, bool idle)
{
    if (!req)
        return;
    /* Call from the HS callback on the client's loop thread: the timer was already started at
     * request creation (with the global deadline), so re-arming it here is safe. */
    req->request_timeout_ms = timeout_ms;
    req->idle_deadline = idle;
    if (timeout_ms <= 0)
    {
        /* Disable the client's own deadline; the caller measures its own. */
        uv_timer_stop(&req->timer);
    }
    else
    {
        uv_timer_start(&req->timer, edc_https_on_timeout, (uint64_t)timeout_ms, 0);
    }
}

int edc_https_request_write(struct edc_https_request *req, const unsigned char *buf, size_t len)
{
    if (req && req->plaintext)
    {
        /* No TLS layer: hand the bytes straight to the socket write queue (the same lower
         * layer mbedtls would use through its bio). */
        return edc_https_ssl_bio_send(req, buf, len);
    }
    size_t written = 0;
    while (written < len)
    {
        int ret = mbedtls_ssl_write(&req->ssl, buf + written, len - written);
        if (ret < 0)
        {
            unsigned char errbuf[1024];
            mbedtls_strerror(ret, (char *)errbuf, sizeof(errbuf));
            sds message = sdscatprintf(sdsnew(NULL), "mbedtls ssl write failed: %s", (char *)errbuf);
            req->fn(req, EDC_HTTPS_EVENT_ERROR, message);
            sdsfree(message);
            edc_https_close_once((uv_handle_t *)req, edc_https_on_tcp_close);
            return -1;
        }
        written += (size_t)ret;
    }
    return (int)written;
}

static void edc_https_on_tcp_close(uv_handle_t *handle)
{
    struct edc_https_request *req = (struct edc_https_request *)handle;

    /* A failed connect handing over to the next address. The socket cannot be reused (its
     * connect failed, so its state is not one to connect from again), so it is re-created for
     * whatever family the next address is, and the request stays alive: this is not the end
     * of it, and releasing here would free a request the retry is about to use. */
    if (req->retry_pending)
    {
        req->retry_pending = false;
        if (uv_tcp_init_ex(&req->client->loop, &req->socket, AF_UNSPEC) != 0)
        {
            req->try_addr = NULL; /* cannot re-arm: report through the same path as none left */
        }
        /* Whatever the failed attempt left behind belongs to that attempt, not the next one:
         * unread ciphertext from the broken handshake would be fed to the new one, and the
         * captured bytes would make the next failure's message describe the previous peer. */
        edc_https_drop_pending_io(req);
        try_next_address(req);
        return;
    }

    /* A followed redirect: this hop is not the caller's answer, so no CLOSE is delivered --
     * from the caller's point of view one request was made and one answer arrived. The
     * follow-up is queued here rather than at header time so the socket is already gone. */
    if (req->redirecting && !req->redirect_failed)
    {
        /* Resolve BEFORE releasing: the failure path has to report through |req|, and the
         * callbacks dereference it (a NULL request is explicitly not allowed here). */
        sds next = edc_https_resolve_redirect(req->url, req->location);

        if (!next)
        {
            /* Refused (plaintext downgrade, or an unparseable Location). Same ERROR+CLOSE
             * pair as any other transport failure, so the caller needs no new branch. */
            req->fn(req, EDC_HTTPS_EVENT_ERROR, (void *)"redirect target rejected");
            req->fn(req, EDC_HTTPS_EVENT_CLOSE, NULL);
            edc_https_request_close_timer(req);
            edc_https_request_release(req);
            return;
        }

        edc_https_event_fn fn = req->fn;
        void *priv = req->priv;
        struct edc_https_client *client = req->client;
        const int left = req->redirects_left - 1;

        edc_https_request_close_timer(req);
        edc_https_request_release(req);

        edc_https_enqueue_work(client, next, fn, priv, left);
        sdsfree(next);
        return;
    }

    req->fn(req, EDC_HTTPS_EVENT_CLOSE, NULL);
    /* The socket side has arrived; the deadline side's close callback follows -- free only when both are in. */
    edc_https_request_close_timer(req);
    edc_https_request_release(req);
}

/* The deadline expired. DELIBERATELY reuses the failure route (ERROR then CLOSE), so the
 * upper layer needs no new branch for a timeout and the teardown order (error, then
 * close, then cancel the deadline at free) matches other failures. */
static void edc_https_on_timeout(uv_timer_t *timer)
{
    struct edc_https_request *req = (struct edc_https_request *)timer->data;
    /* Report the deadline actually in force: a per-request override (possibly idle-based) is
     * what the caller configured, not the global default. */
    int ms = req->request_timeout_ms > 0 ? req->request_timeout_ms : edc_https_timeout_ms();
    /* Name the target, not req->url: yuarel_parse() is destructive and splits it in place, so
     * by this point req->url holds only the scheme -- a real log line read
     * "request timed out after 15000 ms: http", which says nothing about WHICH request hung. */
    log_error("edc_https_client: request timed out after %d ms: %s://%s:%d%s", ms,
              req->plaintext ? "http" : "https", req->url_parser.host ? req->url_parser.host : "?",
              req->port, req->request_target ? req->request_target : "/");

    sds message = sdscatprintf(sdsnew(NULL), "request timed out after %d ms", ms);
    req->fn(req, EDC_HTTPS_EVENT_ERROR, message);
    sdsfree(message);

    uv_timer_stop(timer);
    edc_https_close_once((uv_handle_t *)timer, edc_https_on_timer_close);
    edc_https_close_once((uv_handle_t *)req, edc_https_on_tcp_close);
}

static void edc_https_client_drive_mbedtls(struct edc_https_request *req);

static void edc_https_client_on_tcp_write(uv_write_t *write_req, int status)
{
    struct edc_https_request *req = (struct edc_https_request *)write_req->handle;
    struct edc_https_buf_list *node = req->mbedtls_send_bufs;
    req->mbedtls_send_bufs = node->next;
    free(node->buf.base);
    free(node);
    free(write_req);

    if (status < 0)
    {
        sds message = sdscatprintf(sdsnew(NULL), "tcp write failed: %s", uv_strerror(status));
        req->fn(req, EDC_HTTPS_EVENT_ERROR, message);
        sdsfree(message);
        /* Do NOT close unconditionally: libuv delivers UV_ECANCELED right here when the
         * write queue is flushed *because* the handle is closing (uv__stream_destroy ->
         * uv__write_callbacks, which runs before close_cb). Calling uv_close() on the
         * handle being finished re-queues it ('assert(!uv__is_closing(handle))' is
         * compiled out under NDEBUG), so close_cb -- and with it one decrement of
         * pending_closes -- would run twice and edc_https_request_release() would free
         * the request twice. */
        if (!uv_is_closing((uv_handle_t *)req))
        {
            uv_close((uv_handle_t *)req, edc_https_on_tcp_close);
        }
        return;
    }

    if (req->mbedtls_send_bufs)
    {
        uv_write_t *wr = malloc(sizeof(uv_write_t));
        if (uv_write(wr, (uv_stream_t *)&req->socket, &req->mbedtls_send_bufs->buf, 1, edc_https_client_on_tcp_write) <
            0)
        {
            free(wr);
            sds message = sdscatprintf(sdsnew(NULL), "uv_write failed in on_tcp_write");
            req->fn(req, EDC_HTTPS_EVENT_ERROR, message);
            sdsfree(message);
            if (!uv_is_closing((uv_handle_t *)req))
            {
                uv_close((uv_handle_t *)req, edc_https_on_tcp_close);
            }
            return;
        }
    }
    else
    {
        req->writing = false;
        /* Plaintext: nothing for mbedtls to drive after a raw socket write. Driving it would
         * start a TLS handshake on a connection that is carrying clear HTTP. */
        if (!req->plaintext)
            edc_https_client_drive_mbedtls(req);
    }
}

static int edc_https_ssl_bio_send(void *ctx, const unsigned char *buf, size_t len)
{
    struct edc_https_request *req = (struct edc_https_request *)ctx;

    char *data = malloc(len);
    memcpy(data, buf, len);
    uv_buf_t wbuf = uv_buf_init(data, (unsigned int)len);
    /* EDC_LL_APPEND evaluates `add` exactly once, so the node constructor can be passed
     * directly -- passing it to utlist's LL_APPEND instead allocated two nodes per call and
     * leaked one (MSVC's NO_DECLTYPE path evaluates it several times). */
    EDC_LL_APPEND(struct edc_https_buf_list, req->mbedtls_send_bufs,
                  edc_https_buf_list_node(&wbuf, 0));

    if (!req->writing)
    {
        req->writing = true;
        uv_write_t *wr = malloc(sizeof(uv_write_t));
        if (uv_write(wr, (uv_stream_t *)&req->socket, &req->mbedtls_send_bufs->buf, 1, edc_https_client_on_tcp_write) <
            0)
        {
            free(wr);
            req->writing = false;
            sds message = sdscatprintf(sdsnew(NULL), "uv_write failed in bio_send");
            req->fn(req, EDC_HTTPS_EVENT_ERROR, message);
            sdsfree(message);
            edc_https_close_once((uv_handle_t *)req, edc_https_on_tcp_close);
            return -1;
        }
    }

    return (int)len;
}

static int edc_https_ssl_bio_recv(void *ctx, unsigned char *buf, size_t len)
{
    struct edc_https_request *req = (struct edc_https_request *)ctx;

    if (req->mbedtls_recv_bufs == NULL)
    {
        return MBEDTLS_ERR_SSL_WANT_READ;
    }

    size_t total = 0;
    struct edc_https_buf_list *node = req->mbedtls_recv_bufs;

    while (node != NULL && total < len)
    {
        size_t remaining = node->buf.len - node->offset;
        size_t to_copy = (len - total) < remaining ? (len - total) : remaining;

        memcpy(buf + total, node->buf.base + node->offset, to_copy);
        node->offset += to_copy;
        total += to_copy;

        if (node->offset >= node->buf.len)
        {
            struct edc_https_buf_list *old = node;
            node = node->next;
            free(old->buf.base);
            free(old);
        }
        else
        {
            break;
        }
    }

    req->mbedtls_recv_bufs = node;
    return (int)total;
}

static bool edc_https_client_drive_mbedtls_hs(struct edc_https_request *req)
{
    int ret = mbedtls_ssl_handshake(&req->ssl);
    if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE)
    {
        return false;
    }

    if (ret != 0)
    {
        /* Another address may be the one that speaks TLS.
         *
         * A handshake failure is not proof that the request is doomed: a name that resolves to
         * several addresses can have one answering TLS and another answering something else
         * entirely (measured: an internal gateway whose public address replies "HTTP/1.1 502 Bad
         * Gateway" in the clear on 443, while its internal address serves the API perfectly). The
         * connect succeeded in that case, so the retry has to start here rather than in the
         * connect callback -- which is exactly the gap the address-list comment above describes.
         *
         * Not through a proxy: the addresses are the PROXY's, the tunnel is already open, and a
         * TLS failure there is about the target's certificate. Retrying another proxy address
         * would re-do the CONNECT and could hide a real verification error behind a success. */
        if (!req->proxy_host && has_more_addresses(req))
        {
            retry_next_address(req);
            return false;
        }

        /* Name what actually happened when the peer did not speak TLS at all. A gateway,
         * captive portal or misconfigured load-balancer backend that answers plaintext HTTP on
         * a TLS port is common enough to be worth detecting, and mbedtls's own text for it
         * ("record layer failure", "wrong version number") reads like a certificate problem --
         * which is where it sends the reader. Measured on exactly this: an endpoint that
         * intermittently answered `HTTP/1.1 502 Bad Gateway` on 443 produced a handshake error
         * that looked like a CA issue. */
        sds message = NULL;
        if (req->handshake_peek_len >= 5 && memcmp(req->handshake_peek, "HTTP/", 5) == 0)
        {
            /* The status line, up to the CR: enough to identify the page without dumping a body. */
            size_t end = 0;
            while (end < req->handshake_peek_len && req->handshake_peek[end] != '\r' &&
                   req->handshake_peek[end] != '\n')
                end++;
            sds status = sdsnewlen(req->handshake_peek, end);
            message = sdscatprintf(sdsnew(NULL),
                                   "the server answered plaintext HTTP instead of TLS (\"%s\")%s%s -- "
                                   "a gateway, proxy or wrong port, not a certificate problem",
                                   status, req->peer_addr[0] ? " at " : "", req->peer_addr);
            sdsfree(status);
        }
        else
        {
            char buf[1024];
            mbedtls_strerror(ret, buf, sizeof(buf));
            message = sdscatprintf(sdsnew(NULL), "mbedtls handshake error%s%s: %s",
                                   req->peer_addr[0] ? " at " : "", req->peer_addr, buf);
        }
        req->fn(req, EDC_HTTPS_EVENT_ERROR, message);
        sdsfree(message);
        edc_https_close_once((uv_handle_t *)req, edc_https_on_tcp_close);
        return false;
    }

    req->handshake_done = true;
    req->fn(req, EDC_HTTPS_EVENT_HS, NULL);
    return true;
}

static bool edc_https_client_drive_mbedtls_read(struct edc_https_request *req)
{
    unsigned char buf[1024];
    int ret = mbedtls_ssl_read(&req->ssl, buf, sizeof(buf));

    if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE)
    {
        return false;
    }

    if (ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY)
    {
        /* Not logged: every normal TLS response ends this way, so this was one line per
         * request -- 1785 of them in one day of real use -- and it says nothing a completed
         * response does not already say. A real read failure below is still an error. */
        edc_https_close_once((uv_handle_t *)req, edc_https_on_tcp_close);
        return false;
    }

    if (ret < 0)
    {
        mbedtls_strerror(ret, (char *)buf, sizeof(buf));
        sds message = sdscatprintf(sdsnew(NULL), "mbedtls ssl read failed: %s", buf);
        req->fn(req, EDC_HTTPS_EVENT_ERROR, message);
        sdsfree(message);
        edc_https_close_once((uv_handle_t *)req, edc_https_on_tcp_close);
        return false;
    }

    llhttp_execute(&req->parser, (void *)buf, ret);
    return true;
}

static void edc_https_client_drive_mbedtls(struct edc_https_request *req)
{
    if (uv_is_closing((uv_handle_t *)&req->socket))
    {
        return;
    }

    /* Waiting for the proxy's CONNECT reply: TLS has not been set up on this socket yet, so
     * driving it here would push an unconfigured context and tear the tunnel down before it
     * exists. The write callback lands here once the CONNECT bytes have gone out -- hence the
     * guard rather than relying on it not being called. */
    if (req->proxy_state == 1)
    {
        return;
    }

    while (1)
    {
        if (req->ssl.private_state != MBEDTLS_SSL_HANDSHAKE_OVER)
        {
            if (!edc_https_client_drive_mbedtls_hs(req))
            {
                break;
            }
        }
        else if (!edc_https_client_drive_mbedtls_read(req))
        {
            break;
        }
    }
}

static void edc_https_client_alloc_read_buf(uv_handle_t *handle, size_t suggested_size, uv_buf_t *buf)
{
    *buf = uv_buf_init(malloc(1024 * 64), 64 * 1024);
}

void edc_https_client_on_tcp_read(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf)
{
    struct edc_https_request *req = (struct edc_https_request *)stream;
    if (nread == UV_EOF)
    {
        if (buf->base)
        {
            free(buf->base);
        }
        if (req->plaintext)
        {
            /* Plaintext: there is no mbedtls close-notify to drain; the socket EOF IS the end
             * of the response, same signal the TLS path gets from PEER_CLOSE_NOTIFY. */
            if (!uv_is_closing((uv_handle_t *)req))
                uv_close((uv_handle_t *)req, edc_https_on_tcp_close);
            return;
        }
        edc_https_client_drive_mbedtls(req);
        /* drive_mbedtls() may already have closed the handle (e.g. on
         * MBEDTLS_ERR_SSL_CONN_EOF or PEER_CLOSE_NOTIFY); closing twice is UB. */
        if (!uv_is_closing((uv_handle_t *)req))
        {
            uv_close((uv_handle_t *)req, edc_https_on_tcp_close);
        }
    }
    else if (nread < 0)
    {
        if (buf->base)
        {
            free(buf->base);
        }
        sds err_message = sdscatprintf(sdsnew(NULL), "tcp read failed: %s", uv_strerror((int)nread));
        req->fn(req, EDC_HTTPS_EVENT_ERROR, err_message);
        sdsfree(err_message);
        if (!uv_is_closing((uv_handle_t *)req))
        {
            uv_close((uv_handle_t *)req, edc_https_on_tcp_close);
        }
    }
    else
    {
        if (req->plaintext)
        {
            /* Plaintext: no TLS record layer, so the bytes ARE the HTTP response. Feed them
             * straight to llhttp; the same MSG/HEADER/CLOSE events reach the caller. */
            llhttp_execute(&req->parser, buf->base, (size_t)nread);
            if (buf->base)
                free(buf->base);
            return;
        }
        /* Remember the first bytes of the CONNECTION, before mbedtls consumes them: if the
         * handshake then fails, those bytes are what says why (a plaintext HTTP gateway page is
         * the common case -- see the failure branch in drive_mbedtls_hs). */
        if (!req->handshake_done && req->handshake_peek_len < sizeof(req->handshake_peek))
        {
            const size_t room = sizeof(req->handshake_peek) - req->handshake_peek_len;
            const size_t copy = ((size_t)nread < room) ? (size_t)nread : room;
            memcpy(req->handshake_peek + req->handshake_peek_len, buf->base, copy);
            req->handshake_peek_len += copy;
        }

        uv_buf_t actual = uv_buf_init(buf->base, (unsigned int)nread);
        EDC_LL_APPEND(struct edc_https_buf_list, req->mbedtls_recv_bufs,
                      edc_https_buf_list_node(&actual, 0));
        edc_https_client_drive_mbedtls(req);
    }
}

static void edc_https_client_on_tcp_connect(uv_connect_t *conn, int status);

/* Drop the IO state of an attempt that is being abandoned for the next address.
 *
 * The socket is closed and re-created for the retry, but the queues and the captured bytes are
 * this request's own memory: mbedtls_recv_bufs holds ciphertext the failed attempt had already
 * read, which the next handshake must not receive; and handshake_peek describes the peer that
 * just failed, so keeping it would make a later failure quote the wrong server. */
static void edc_https_drop_pending_io(struct edc_https_request *req)
{
    struct edc_https_buf_list *node = req->mbedtls_recv_bufs;
    while (node)
    {
        struct edc_https_buf_list *next = node->next;
        free(node->buf.base);
        free(node);
        node = next;
    }
    req->mbedtls_recv_bufs = NULL;

    node = req->mbedtls_send_bufs;
    while (node)
    {
        struct edc_https_buf_list *next = node->next;
        free(node->buf.base);
        free(node);
        node = next;
    }
    req->mbedtls_send_bufs = NULL;
    req->writing = false;

    req->handshake_peek_len = 0;
    req->handshake_done = false;
}

/* Whether try_next_address() would find another address to offer.
 *
 * Not just `try_addr != NULL`: the list is walked in two family passes, so an exhausted
 * IPv6 pass with IPv4 addresses still untouched is another attempt waiting to happen. */
static bool has_more_addresses(struct edc_https_request *req)
{
    if (req->try_addr)
        return true;
    return req->addr_phase == 0 && req->addrs != NULL;
}

/* Hand the next address to try_next_address(), via the socket's close callback.
 *
 * The socket cannot be reused for a different peer, so it is closed and re-created there (the
 * same handover a failed connect uses, see edc_https_on_tcp_close). Only called when
 * has_more_addresses() is true; when nothing is left the caller reports the error itself. */
static void retry_next_address(struct edc_https_request *req)
{
    req->retry_pending = true;
    edc_https_close_once((uv_handle_t *)req, edc_https_on_tcp_close);
}

/* Connect to the next address in the list, or report that none of them worked.
 *
 * The socket is initialised with AF_UNSPEC (see edc_https_request_new), so libuv creates it
 * for whatever family the address turns out to be. That is what allows one request to end up
 * on IPv4 or IPv6 depending on which one the network can actually reach.
 *
 * A synchronous uv_tcp_connect() failure (bad address, no memory) is skipped rather than
 * reported: it is not the answer, it is one more address that did not work. */
static void try_next_address(struct edc_https_request *req)
{
    const int want = (req->addr_phase == 0) ? AF_INET6 : AF_INET;

    while (req->try_addr)
    {
        struct addrinfo *ai = req->try_addr;
        req->try_addr = ai->ai_next;
        if (ai->ai_family != want)
            continue;
        /* Remember which peer this attempt is for: the error messages report it, and with
         * several addresses behind one name that is the fact that identifies the broken one. */
        req->peer_addr[0] = '\0';
        req->peer_port = 0;
        if (ai->ai_family == AF_INET)
        {
            const struct sockaddr_in *in4 = (const struct sockaddr_in *)ai->ai_addr;
            if (uv_ip4_name(in4, req->peer_addr, sizeof(req->peer_addr)) == 0)
                req->peer_port = ntohs(in4->sin_port);
        }
        else if (ai->ai_family == AF_INET6)
        {
            const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)ai->ai_addr;
            if (uv_ip6_name(in6, req->peer_addr, sizeof(req->peer_addr)) == 0)
                req->peer_port = ntohs(in6->sin6_port);
        }
        if (uv_tcp_connect(&req->conn, &req->socket, ai->ai_addr, edc_https_client_on_tcp_connect) == 0)
            return;
        /* A synchronous failure is one more address that did not work; keep going. */
    }

    if (req->addr_phase == 0 && req->addrs)
    {
        /* No IPv6 address worked (or there was none). Offer the IPv4 ones now.
         *
         * The socket MUST be re-created for this. libuv only creates a socket for the
         * address family when the handle was initialised AF_UNSPEC AND no fd exists yet
         * (maybe_new_socket returns early when sockfd != -1). A failed IPv6 attempt leaves
         * an AF_INET6 fd on the handle, so connecting an IPv4 address on it fails
         * synchronously with EINVAL for every candidate -- which is why /update, whose
         * raw.githubusercontent.com resolves to IPv6 first on an IPv4-only network, could
         * not fetch its installer while curl (which walks the same list with fresh sockets)
         * succeeded. Hand the family switch through the close callback, the same path the
         * per-address connect retry uses, so the socket is re-inited with AF_UNSPEC and
         * libuv creates an AF_INET one for the first IPv4 connect. A direct recursive call
         * here would keep the stale AF_INET6 fd. */
        req->addr_phase = 1;
        req->try_addr = req->addrs;
        retry_next_address(req);
        return;
    }

    /* Every address failed before even reaching the network. */
    sds err_message = req->peer_addr[0]
                          ? sdscatprintf(sdsnew(NULL), "tcp connect failed: no usable address (last tried %s)",
                                         req->peer_addr)
                          : sdsnew("tcp connect failed: no usable address");
    req->fn(req, EDC_HTTPS_EVENT_ERROR, err_message);
    sdsfree(err_message);
    edc_https_close_once((uv_handle_t *)req, edc_https_on_tcp_close);
}

/* The proxy's answer to CONNECT, read as plaintext.
 *
 * Only the status line matters: 200 means the tunnel is open and TLS starts from the next
 * byte. Everything the proxy says about itself (Via, Proxy-Agent) is for a human debugging a
 * proxy, not for this client, so the reply is consumed and dropped. */
void edc_https_client_on_proxy_reply(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf)
{
    struct edc_https_request *req = (struct edc_https_request *)stream;
    if (nread == 0)
    {
        /* Nothing available yet; the socket is still being read. */
        if (buf->base)
            free(buf->base);
        return;
    }
    if (nread < 0)
    {
        if (buf->base)
            free(buf->base);
        sds err_message = sdscatprintf(sdsnew(NULL), "proxy connect failed: %s", uv_strerror((int)nread));
        req->fn(req, EDC_HTTPS_EVENT_ERROR, err_message);
        sdsfree(err_message);
        edc_https_close_once((uv_handle_t *)req, edc_https_on_tcp_close);
        return;
    }

    req->proxy_reply = sdscatlen(req->proxy_reply, buf->base, (size_t)nread);
    if (buf->base)
        free(buf->base);

    /* A proxy that answers with more than this is not answering a CONNECT. */
    if (sdslen(req->proxy_reply) > (64u << 10))
    {
        req->fn(req, EDC_HTTPS_EVENT_ERROR, (void *)"proxy reply was larger than 64 KiB");
        edc_https_close_once((uv_handle_t *)req, edc_https_on_tcp_close);
        return;
    }

    const char *sep = strstr(req->proxy_reply, "\r\n\r\n");
    if (!sep)
        return; /* headers still arriving */

    int status = 0;
    if (sscanf(req->proxy_reply, "HTTP/%*d.%*d %d", &status) != 1)
        status = 0;

    if (status != 200)
    {
        /* The proxy's own words: "403 Forbidden", "407 Proxy Authentication Required" (the
         * credentials were wrong or missing), "502 Bad Gateway". Passing the status line
         * through is the difference between "the proxy said no" and "the network is down". */
        sds line = sdsnewlen(req->proxy_reply, strcspn(req->proxy_reply, "\r\n"));
        sds err_message = sdscatprintf(sdsnew(NULL), "proxy refused the tunnel: %s", line);
        req->fn(req, EDC_HTTPS_EVENT_ERROR, err_message);
        sdsfree(err_message);
        sdsfree(line);
        edc_https_close_once((uv_handle_t *)req, edc_https_on_tcp_close);
        return;
    }

    uv_read_stop(stream);

    /* Anything the proxy sent after its headers is the first bytes of the TLS stream. Cannot
     * normally happen -- the server cannot greet us before ClientHello -- but a proxy is free
     * to pipeline, and dropping those bytes would deadlock the handshake. */
    const size_t header_len = (size_t)(sep - req->proxy_reply) + 4;
    if (sdslen(req->proxy_reply) > header_len)
    {
        const size_t extra = sdslen(req->proxy_reply) - header_len;
        unsigned char *copy = malloc(extra);
        if (copy)
        {
            memcpy(copy, req->proxy_reply + header_len, extra);
            uv_buf_t actual = uv_buf_init((char *)copy, (unsigned int)extra);
            EDC_LL_APPEND(struct edc_https_buf_list, req->mbedtls_recv_bufs,
                          edc_https_buf_list_node(&actual, 0));
        }
    }
    sdsfree(req->proxy_reply);
    req->proxy_reply = NULL;

    edc_https_start_tls(req);
}

static void edc_https_client_on_tcp_connect(uv_connect_t *conn, int status)
{
    struct edc_https_request *req = (struct edc_https_request *)conn->handle;
    if (status < 0)
    {
        /* Another address may work. One family being unreachable is a property of the network,
         * not of the request: resetting every IPv4 handshake on the way to such a host is a
         * real way to be online and still unable to fetch anything from it.
         *
         * The retry cannot reuse this socket -- a socket whose connect failed is not one to
         * connect again -- so the close callback re-initialises it and calls back into
         * try_next_address(). retry_pending is what tells that callback to re-arm instead of
         * releasing the request. */
        if (status != UV_ECANCELED && req->try_addr)
        {
            req->retry_pending = true;
            edc_https_close_once((uv_handle_t *)req, edc_https_on_tcp_close);
            return;
        }

        /* UV_ECANCELED is not a failure of the request: it means this handle was closed
         * while the connect was pending, i.e. the caller already gave up and is tearing the
         * client down. Reporting an error to it then would be noise at best -- the deadline
         * that expired is the report -- and the close is already scheduled, so closing here
         * would abort (see edc_https_close_once). */
        if (status != UV_ECANCELED)
        {
            sds err_message = sdscatprintf(sdsnew(NULL), "tcp connect failed: %s", uv_strerror(status));
            req->fn(req, EDC_HTTPS_EVENT_ERROR, err_message);
            sdsfree(err_message);
        }
        edc_https_close_once((uv_handle_t *)req, edc_https_on_tcp_close);
        return;
    }

    /* A proxy applies and the tunnel is not up yet: the TCP peer is the proxy, so speak
     * CONNECT first. Only after its 200 does mbedtls take the socket, which is the whole point
     * of the tunnel -- the certificate and the Host header still name the target. */
    /* Plaintext loopback (local MCP server): no TLS handshake. Emit HS so the caller writes
     * its request headers through edc_https_request_write() exactly as on the TLS path, then
     * read raw bytes straight into llhttp. */
    if (req->plaintext)
    {
        uv_read_start((uv_stream_t *)req, edc_https_client_alloc_read_buf, edc_https_client_on_tcp_read);
        req->fn(req, EDC_HTTPS_EVENT_HS, NULL);
        return;
    }

    if (req->proxy_host && req->proxy_state == 0)
    {
        const int port = req->port;
        sds connect_req = sdscatprintf(sdsempty(),
                                       "CONNECT %s:%d HTTP/1.1\r\n"
                                       "Host: %s:%d\r\n"
                                       "%s%s"
                                       "\r\n",
                                       req->url_parser.host, port, req->url_parser.host, port,
                                       req->proxy_auth ? "Proxy-Authorization: " : "",
                                       req->proxy_auth ? req->proxy_auth : "");
        req->proxy_state = 1;
        req->proxy_reply = sdsempty();
        /* Raw bytes, not edc_https_request_write(): that goes through mbedtls_ssl_write, and
         * TLS has not been set up yet -- the CONNECT request is what makes TLS possible. The
         * bio send is the same socket write mbedtls would use, one layer down. */
        edc_https_ssl_bio_send(req, (const unsigned char *)connect_req, sdslen(connect_req));
        sdsfree(connect_req);
        uv_read_start((uv_stream_t *)req, edc_https_client_alloc_read_buf, edc_https_client_on_proxy_reply);
        return;
    }

    edc_https_start_tls(req);
}

/* Bring up TLS on a socket that is already connected (directly, or through a CONNECT tunnel).
 *
 * Split out of the connect callback so the tunnel path can reach it too: after the proxy's 200
 * the only thing that changes is who owns the socket before this point, not what happens from
 * here on. */
static void edc_https_start_tls(struct edc_https_request *req)
{
    struct edc_https_client *client = req->client;

    /* The ssl context was initialized in edc_https_request_new (symmetric with
     * mbedtls_ssl_free at teardown); this only does setup -- a request failing before the
     * handshake must still have a safely releasable context.
     *
     * A second pass happens when a handshake failure handed over to the next address, so the
     * context may already be configured: setup on a configured context leaks what it allocated,
     * hence free+init first. */
    if (req->tls_started)
    {
        mbedtls_ssl_free(&req->ssl);
        mbedtls_ssl_init(&req->ssl);
    }
    if (mbedtls_ssl_setup(&req->ssl, &client->ssl_conf) != 0)
    {
        sds err_message = sdscatprintf(sdsnew(NULL), "mbedtls ssl_setup failed");
        req->fn(req, EDC_HTTPS_EVENT_ERROR, err_message);
        sdsfree(err_message);
        edc_https_close_once((uv_handle_t *)req, edc_https_on_tcp_close);
        return;
    }
    req->tls_started = true;
    /* The TARGET hostname, not the proxy: the certificate is the target's, and SNI must say so
     * or the proxy's own certificate would be what gets verified. */
    mbedtls_ssl_set_hostname(&req->ssl, req->url_parser.host);
    mbedtls_ssl_set_bio(&req->ssl, req, edc_https_ssl_bio_send, edc_https_ssl_bio_recv, NULL);
    req->proxy_state = 2; /* from here the socket belongs to TLS */
    uv_read_start((uv_stream_t *)req, edc_https_client_alloc_read_buf, edc_https_client_on_tcp_read);
    edc_https_client_drive_mbedtls(req);
}

static void edc_https_on_resolved(uv_getaddrinfo_t *req, int status, struct addrinfo *res)
{
    struct edc_https_request *http_req = uv_req_get_data((uv_req_t *)req);

    /* This lookup held a reference to the request (see the work handler that started it), so
     * the request is alive here even if teardown has already run. Clearing the pointer first
     * makes that reference one-shot: nothing can cancel this req after it is freed below. */
    http_req->resolver = NULL;
    const bool closing = uv_is_closing((uv_handle_t *)&http_req->socket);

    if (status == UV_ECANCELED || closing)
    {
        /* Cancelled by teardown, or the socket is already closing. Nothing to report: the
         * caller that started the teardown is the one this would be reporting to. */
        if (res)
            uv_freeaddrinfo(res);
        free(req);
        edc_https_request_release(http_req);
        return;
    }

    if (status < 0)
    {
        sds err_message = sdscatprintf(sdsnew(NULL), "tcp connect failed: %s", uv_strerror(status));
        http_req->fn(http_req, EDC_HTTPS_EVENT_ERROR, err_message);
        sdsfree(err_message);
        edc_https_close_once((uv_handle_t *)&http_req->socket, edc_https_on_tcp_close);
        free(req);
        edc_https_request_release(http_req);
        return;
    }

    /* Test seam: force an unreachable IPv6 address into the list so the IPv6-first walk really
     * fails and hands over to IPv4 -- the exact /update failure, reproducible on a machine that
     * has no such DNS answer. Production never sets this.
     *
     * Build the node with getaddrinfo() rather than malloc: the whole list is freed once with
     * uv_freeaddrinfo() -> freeaddrinfo(), and each node must carry the allocator's own layout
     * (ai_addr included). A literal resolves to exactly one node, so no chain walk is needed. */
    {
        const char *forced6 = getenv(EDC_HTTPS_TEST_IPV6_FIRST_ENV);
        if (forced6 && *forced6)
        {
            struct addrinfo hints6;
            struct addrinfo *extra = NULL;
            memset(&hints6, 0, sizeof(hints6));
            hints6.ai_family = AF_INET6;
            hints6.ai_socktype = SOCK_STREAM;
            hints6.ai_protocol = IPPROTO_TCP;
            char port_s[16];
            snprintf(port_s, sizeof(port_s), "%d", http_req->port);
            if (getaddrinfo(forced6, port_s, &hints6, &extra) == 0)
            {
                extra->ai_next = res;
                res = extra;
            }
        }
    }

    /* Keep the whole list and walk it: the first address is not always the reachable one (see
     * the struct's note on |addrs|). The request owns it from here. */
    http_req->addrs = res;
    http_req->try_addr = res;
    free(req);
    /* The lookup held one |pending_closes| reference (added in on_work_async) solely to
     * keep the request alive until this callback ran. Its job is over: release it here,
     * exactly as the UV_ECANCELED and status<0 branches above already do. Missing this on
     * the success path stranded every DNS-successful request at one reference forever --
     * the socket and timer close callbacks alone could not bring the ledger to zero, so
     * the request (with its mbedtls SSL context, ~20 KB each) survived process exit.
     * valgrind: record 91, 14 requests / ~290 KB definitely lost. */
    edc_https_request_release(http_req);
    try_next_address(http_req);
}

static void on_work_async(uv_async_t *handle)
{
    struct edc_https_client *client = EDC_CONTAINER_OF(handle, struct edc_https_client, work_async);

    /* drain work queue */
    while (1)
    {
        uv_mutex_lock(&client->work_mutex);
        struct edc_work *work = client->work_queue;
        if (work)
            LL_DELETE(client->work_queue, work);
        uv_mutex_unlock(&client->work_mutex);

        if (!work)
            break;

        struct edc_https_request *http_req = edc_https_request_new(client, work->url, work->fn, work->priv,
                                                                  work->redirects_left);
        if (!http_req)
        {
            /* The URL was already validated in edc_https_client_connect(), so this
             * can only be reached on allocation/uv_tcp_init failure. Never invoke
             * fn() with a NULL request (the callback dereferences it). */
            log_error("edc_https_client: failed to create request for %s", work->url);
            free(work->url);
            free(work);
            continue;
        }

        struct addrinfo hints = {0};
        /* Both families. PF_INET here meant "IPv4 or nothing", which is invisible until the
         * network is one where IPv4 to a host is reset while IPv6 is fine -- then every
         * request to that host fails with "connection reset by peer" and looks like a server
         * problem. The addresses are tried in turn (try_next_address). */
        hints.ai_family = PF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;
        hints.ai_flags = 0;

        uv_getaddrinfo_t *req = malloc(sizeof(uv_getaddrinfo_t));
        uv_req_set_data((uv_req_t *)req, http_req);
        /* The lookup now holds a reference, so the request cannot be freed by its two close
         * callbacks while this is outstanding. See the field's declaration. */
        http_req->resolver = req;
        http_req->pending_closes++;
        /* Through a proxy the TCP peer is the proxy, so its name and port are what get
         * resolved. The target still supplies the TLS hostname and the Host header. */
        const bool tunnelled = http_req->proxy_host != NULL;
        const char *lookup_host = tunnelled ? http_req->proxy_host : http_req->url_parser.host;
        const int lookup_port = tunnelled ? http_req->proxy_port : http_req->port;
        sds port_s = sdscatprintf(sdsempty(), "%d", lookup_port);
        uv_getaddrinfo(&client->loop, req, edc_https_on_resolved, lookup_host, port_s, &hints);
        sdsfree(port_s);

        free(work->url);
        free(work);
    }
}

static void edc_https_client_thread(void *arg)
{
    struct edc_https_client *client = arg;
    uv_run(&client->loop, UV_RUN_DEFAULT);
}

static void edc_https_on_stop_async(uv_async_t *handle)
{
    struct edc_https_client *client = EDC_CONTAINER_OF(handle, struct edc_https_client, stop_async);
    uv_close((uv_handle_t *)handle, NULL);
    uv_close((uv_handle_t *)&client->work_async, NULL);
    uv_stop(&client->loop);
}

struct edc_https_client *edc_https_client_new(const char *cacert_path)
{

    struct edc_https_client *client = malloc(sizeof(struct edc_https_client));
    uv_loop_init(&client->loop);
    uv_async_init(&client->loop, &client->work_async, on_work_async);
    uv_async_init(&client->loop, &client->stop_async, edc_https_on_stop_async);
    uv_mutex_init(&client->work_mutex);
    client->work_queue = NULL;

    mbedtls_entropy_init(&client->entropy);
    mbedtls_ctr_drbg_init(&client->ctr_drbg);

#define _MBEDTLS_CHECK(__fn)                                                                                           \
    do                                                                                                                 \
    {                                                                                                                  \
        if ((ret = (__fn)) != 0)                                                                                       \
        {                                                                                                              \
            mbedtls_strerror(ret, buffer, sizeof(buffer));                                                             \
            log_error(#__fn " failed: %s", buffer);                                                                    \
            free(client);                                                                                              \
            return NULL;                                                                                               \
        }                                                                                                              \
    } while (0)

    int ret = 0;
    char buffer[512];

    _MBEDTLS_CHECK(mbedtls_ctr_drbg_seed(&client->ctr_drbg, mbedtls_entropy_func, &client->entropy, NULL, 0));

    mbedtls_ssl_config_init(&client->ssl_conf);
    _MBEDTLS_CHECK(mbedtls_ssl_config_defaults(&client->ssl_conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                               MBEDTLS_SSL_PRESET_DEFAULT));

    mbedtls_ssl_conf_rng(&client->ssl_conf, mbedtls_ctr_drbg_random, &client->ctr_drbg);

    mbedtls_x509_crt_init(&client->cacert);

    if (cacert_path)
    {
        int ret = mbedtls_x509_crt_parse_file(&client->cacert, cacert_path);
        if (ret == 0)
        {
            mbedtls_ssl_conf_ca_chain(&client->ssl_conf, &client->cacert, NULL);
            mbedtls_ssl_conf_authmode(&client->ssl_conf, MBEDTLS_SSL_VERIFY_REQUIRED);
        }
        else
        {
            char errbuf[256];
            mbedtls_strerror(ret, errbuf, sizeof(errbuf));
            log_error("edc_https_client: failed to load cacert '%s': %s", cacert_path, errbuf);
            mbedtls_ssl_conf_authmode(&client->ssl_conf, MBEDTLS_SSL_VERIFY_NONE);
        }
    }
    else
    {
        mbedtls_ssl_conf_authmode(&client->ssl_conf, MBEDTLS_SSL_VERIFY_NONE);
    }

    ret = uv_thread_create(&client->thread, edc_https_client_thread, client);
    if (ret < 0)
    {
        log_error("uv_thread_create failed: %s", uv_strerror(ret));
        free(client);
        return NULL;
    }

    return client;
}

static void edc_https_request_cleanup_close(uv_handle_t *handle)
{
    /* Shutdown fallback close (no CLOSE event): also goes through the "two close callbacks" ledger. */
    struct edc_https_request *req = (struct edc_https_request *)handle;
    edc_https_request_close_timer(req);
    edc_https_request_release(req);
}

static void edc_https_client_close_walk(uv_handle_t *handle, void *arg)
{
    (void)arg;
    /* A handle that is already closing is still in loop->handle_queue until its close
     * callback runs -- uv_walk() sees it, so without this guard shutdown would close it a
     * second time and the ledger below would be decremented twice (double free of the
     * request). Its callback is already scheduled; leave it alone. */
    if (uv_is_closing(handle))
        return;

    /* Both of a request's handles are torn down by its own ledger (their close callbacks
     * wait for the other before free, see edc_https_request_release). At exit an in-flight
     * request also reaches here -- so the timer side must be given a callback, never NULL. */
    if (handle->type == UV_TCP)
    {
        /* Cancel a name lookup that is still outstanding, so its reference is dropped now
         * rather than whenever the resolver happens to finish. The callback then runs with
         * UV_ECANCELED during the drain loop and releases the request. Without this, a lookup
         * to an unreachable DNS server would keep the request (and therefore the client)
         * alive for as long as the resolver takes. */
        struct edc_https_request *req = (struct edc_https_request *)handle;
        if (req->resolver)
            uv_cancel((uv_req_t *)req->resolver);

        uv_close(handle, edc_https_request_cleanup_close);
    }
    else if (handle->type == UV_TIMER)
        uv_close(handle, edc_https_on_timer_close);
    else
        uv_close(handle, NULL);
}

void edc_https_client_free(struct edc_https_client *client)
{
    uv_async_send(&client->stop_async);
    uv_thread_join(&client->thread);

    uv_walk(&client->loop, edc_https_client_close_walk, NULL);

    /* uv_close() is ASYNCHRONOUS: it only queues the handle, and libuv runs the close
     * callbacks on a later iteration. One UV_RUN_NOWAIT is not enough, because a close
     * callback here closes another handle: edc_https_request_cleanup_close() (the socket's)
     * calls edc_https_request_close_timer(), whose close callback is what finally drops the
     * request's last reference. Two iterations are the minimum, and a redirect or a second
     * in-flight request needs more.
     *
     * Running only one left the loop with handles still queued, so uv_loop_close() failed
     * with UV_EBUSY -- a return value nobody read -- the request ledger never reached zero,
     * and the still-registered handles pointed into the struct freed immediately below. The
     * wreckage surfaced later, in the NEXT client allocated on the same heap: an intermittent
     * segfault with no frame of ours in the stack. That is the shape m39 describes for
     * edc_actor_runner_free, which drains the same way for the same reason.
     *
     * A cancelled getaddrinfo completes from libuv's threadpool: uv_cancel() posts the
     * completion back through the loop's wq_async, which can take tens of milliseconds
     * under valgrind or on a loaded machine. UV_RUN_NOWAIT spins through 50 iterations in
     * microseconds, so that callback never ran before the loop was declared stuck and the
     * client (plus its in-flight requests) was left to leak. Give each iteration a small
     * yield so resolver completions actually get delivered. Still bounded -- 50 * 10 ms =
     * 0.5 s -- so a genuinely stuck handle cannot hang teardown. */
    for (int i = 0; i < 50 && uv_loop_alive(&client->loop); i++)
    {
        uv_run(&client->loop, UV_RUN_NOWAIT);
        uv_sleep(10);
    }

    if (uv_loop_alive(&client->loop))
    {
        /* Something did not close. Freeing `client` now hands libuv a dangling pointer, and
         * the failure would land in unrelated code later -- so leak instead, loudly. This is
         * the same trade edc_actor_runner_free makes. */
        log_error("edc_https_client: loop still alive after closing every handle (%d iterations); "
                  "leaking the client rather than freeing memory libuv still points at",
                  50);
        return;
    }

    const int closed = uv_loop_close(&client->loop);
    if (closed != 0)
    {
        log_error("edc_https_client: uv_loop_close failed: %s; leaking the client", uv_strerror(closed));
        return;
    }

    /* free any remaining work queue items */
    {
        struct edc_work *work, *tmp;
        LL_FOREACH_SAFE(client->work_queue, work, tmp)
        {
            free(work->url);
            free(work);
        }
    }
    uv_mutex_destroy(&client->work_mutex);

    mbedtls_ssl_config_free(&client->ssl_conf);
    mbedtls_ctr_drbg_free(&client->ctr_drbg);
    mbedtls_entropy_free(&client->entropy);
    mbedtls_x509_crt_free(&client->cacert);

    free(client);

    /* NOTE: the warning-dedup table is process-global and intentionally NOT cleared here.
     * "Once per host" spans clients, and clearing it would re-emit warnings for a host seen
     * by a previous client. It is released by the atexit handler only. */
}
