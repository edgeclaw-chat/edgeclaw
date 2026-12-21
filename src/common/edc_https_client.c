#include "edc_https_client.h"
#include "edc_https_client_internal.h"
#include "edc_proxy.h"

#include "edc_compat.h"

#include "llhttp.h"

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
    int redirects_left;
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
    uv_timer_t timer;
    mbedtls_ssl_context ssl;
    struct edc_https_buf_list *mbedtls_recv_bufs;
    struct edc_https_buf_list *mbedtls_send_bufs;
    bool writing;

    char handshake_peek[64];
    size_t handshake_peek_len;
    bool handshake_done;

    llhttp_t parser;
    llhttp_settings_t parser_settings;

    struct yuarel url_parser;
    sds url;

    sds request_target;

    struct edc_https_client *client;
    edc_https_event_fn fn;

    struct edc_https_header header;

    int status_code;

    int request_timeout_ms;
    bool idle_deadline;

    bool plaintext;

    sds current_header_field;
    sds current_header_value;
    bool header_in_field;

    void *priv;

    int pending_closes;

    uv_getaddrinfo_t *resolver;

    struct addrinfo *addrs;
    struct addrinfo *try_addr;
    int addr_phase;
    bool retry_pending;

    sds proxy_host;
    int proxy_port;
    sds proxy_auth;
    int proxy_state;
    sds proxy_reply;

    sds location;
    int redirects_left;
    bool redirecting;
    bool redirect_failed;

    int port;

    bool tls_started;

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

bool edc_https_status_is_redirect(int status)
{
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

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
            const char *path = parsed.path ? parsed.path : "";
            const char *slash = strrchr(path, '/');
            const size_t dir_len = slash ? (size_t)(slash - path) + 1 : 0;
            out = sdscatprintf(origin, "/%.*s%s", (int)dir_len, path, location);
        }
    }

    sdsfree(base);
    return out;
}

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

edc_https_redirect_action edc_https_redirect_decide(int status, bool has_location, int redirects_left)
{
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
        req->redirecting = true;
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

    if (req->redirecting)
        return 0;

    if (req->idle_deadline && req->request_timeout_ms > 0)
        uv_timer_start(&req->timer, edc_https_on_timeout, (uint64_t)req->request_timeout_ms, 0);

    char *data = malloc(length);
    memcpy(data, at, length);
    uv_buf_t buf = uv_buf_init(data, (unsigned int)length);
    req->fn(req, EDC_HTTPS_EVENT_MSG, &buf);
    return 0;
}

static void edc_https_on_tcp_close(uv_handle_t *handle);

static int edc_https_on_message_complete(llhttp_t *http)
{
    struct edc_https_request *req = EDC_CONTAINER_OF(http, struct edc_https_request, parser);

    if (req->redirecting && !uv_is_closing((uv_handle_t *)req))
        uv_close((uv_handle_t *)req, edc_https_on_tcp_close);

    return 0;
}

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

static bool edc_https_is_loopback_host(const char *host)
{
    if (!host || !*host)
        return false;
    if (strcasecmp(host, "localhost") == 0 || strcmp(host, "::1") == 0)
        return true;
    return strncmp(host, "127.", 4) == 0;
}

static bool edc_https_url_is_plaintext(const char *url)
{
    return url && strncasecmp(url, "http://", 7) == 0;
}

#define EDC_HTTPS_WARNED_MAX 8
static uv_once_t warned_once = UV_ONCE_INIT;
static uv_mutex_t warned_lock;
static char *warned_keys[EDC_HTTPS_WARNED_MAX];
static int warned_count;

static void edc_https_warned_init(void)
{
    uv_mutex_init(&warned_lock);
}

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
        first = true;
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
        const char *host = req->url_parser.host ? req->url_parser.host : "?";
        if (edc_https_warn_first_time("plaintext", host))
            log_warn("edc_https_client: plaintext http:// to non-loopback host '%s' -- request headers, "
                     "including any credentials, are sent unencrypted",
                     host);
    }
    req->port = req->url_parser.port ? req->url_parser.port : (req->plaintext ? 80 : 443);

    {
        const char *p = req->url_parser.path;
        req->request_target = (p && p[0] == '/') ? sdsnew(p) : sdscatprintf(sdsempty(), "/%s", p ? p : "");
    }

    {
        struct edc_proxy proxy;
        const char *why = NULL;
        if (edc_proxy_resolve(req->url_parser.host, &proxy, &why))
        {
            req->proxy_host = proxy.host;
            req->proxy_port = proxy.port;
            req->proxy_auth = proxy.auth;
            req->proxy_state = 0;
            if (edc_https_warn_first_time("proxy", req->url_parser.host))
                log_info("edc_https_client: %s via proxy %s:%d", req->url_parser.host, req->proxy_host,
                         req->proxy_port);
        }
        else if (why)
        {
            if (edc_https_warn_first_time("no-proxy", req->url_parser.host))
                log_warn("edc_https_client: not using a proxy for %s: %s; connecting directly",
                         req->url_parser.host, why);
        }
    }

    mbedtls_ssl_init(&req->ssl);

    uv_tcp_init_ex(&client->loop, &req->socket, AF_UNSPEC);

    uv_timer_init(&client->loop, &req->timer);
    req->timer.data = req;
    uv_timer_start(&req->timer, edc_https_on_timeout, edc_https_timeout_ms(), 0);

    req->pending_closes = 2;
    return req;
}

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
static void try_next_address(struct edc_https_request *req);
static void edc_https_drop_pending_io(struct edc_https_request *req);
static bool has_more_addresses(struct edc_https_request *req);
static void retry_next_address(struct edc_https_request *req);
static void edc_https_start_tls(struct edc_https_request *req);
void edc_https_client_on_proxy_reply(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf);

const char *edc_https_request_get_host(struct edc_https_request *req)
{
    return req->url_parser.host;
}

const char *edc_https_request_get_path(struct edc_https_request *req)
{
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
    req->request_timeout_ms = timeout_ms;
    req->idle_deadline = idle;
    if (timeout_ms <= 0)
    {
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

    if (req->retry_pending)
    {
        req->retry_pending = false;
        if (uv_tcp_init_ex(&req->client->loop, &req->socket, AF_UNSPEC) != 0)
        {
            req->try_addr = NULL;
        }
        edc_https_drop_pending_io(req);
        try_next_address(req);
        return;
    }

    if (req->redirecting && !req->redirect_failed)
    {
        sds next = edc_https_resolve_redirect(req->url, req->location);

        if (!next)
        {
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
    edc_https_request_close_timer(req);
    edc_https_request_release(req);
}

static void edc_https_on_timeout(uv_timer_t *timer)
{
    struct edc_https_request *req = (struct edc_https_request *)timer->data;
    int ms = req->request_timeout_ms > 0 ? req->request_timeout_ms : edc_https_timeout_ms();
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
        if (!req->proxy_host && has_more_addresses(req))
        {
            retry_next_address(req);
            return false;
        }

        sds message = NULL;
        if (req->handshake_peek_len >= 5 && memcmp(req->handshake_peek, "HTTP/", 5) == 0)
        {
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
            if (!uv_is_closing((uv_handle_t *)req))
                uv_close((uv_handle_t *)req, edc_https_on_tcp_close);
            return;
        }
        edc_https_client_drive_mbedtls(req);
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
            llhttp_execute(&req->parser, buf->base, (size_t)nread);
            if (buf->base)
                free(buf->base);
            return;
        }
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

static bool has_more_addresses(struct edc_https_request *req)
{
    if (req->try_addr)
        return true;
    return req->addr_phase == 0 && req->addrs != NULL;
}

static void retry_next_address(struct edc_https_request *req)
{
    req->retry_pending = true;
    edc_https_close_once((uv_handle_t *)req, edc_https_on_tcp_close);
}

static void try_next_address(struct edc_https_request *req)
{
    const int want = (req->addr_phase == 0) ? AF_INET6 : AF_INET;

    while (req->try_addr)
    {
        struct addrinfo *ai = req->try_addr;
        req->try_addr = ai->ai_next;
        if (ai->ai_family != want)
            continue;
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
    }

    if (req->addr_phase == 0 && req->addrs)
    {
        req->addr_phase = 1;
        req->try_addr = req->addrs;
        retry_next_address(req);
        return;
    }

    sds err_message = req->peer_addr[0]
                          ? sdscatprintf(sdsnew(NULL), "tcp connect failed: no usable address (last tried %s)",
                                         req->peer_addr)
                          : sdsnew("tcp connect failed: no usable address");
    req->fn(req, EDC_HTTPS_EVENT_ERROR, err_message);
    sdsfree(err_message);
    edc_https_close_once((uv_handle_t *)req, edc_https_on_tcp_close);
}

void edc_https_client_on_proxy_reply(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf)
{
    struct edc_https_request *req = (struct edc_https_request *)stream;
    if (nread == 0)
    {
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

    if (sdslen(req->proxy_reply) > (64u << 10))
    {
        req->fn(req, EDC_HTTPS_EVENT_ERROR, (void *)"proxy reply was larger than 64 KiB");
        edc_https_close_once((uv_handle_t *)req, edc_https_on_tcp_close);
        return;
    }

    const char *sep = strstr(req->proxy_reply, "\r\n\r\n");
    if (!sep)
        return;

    int status = 0;
    if (sscanf(req->proxy_reply, "HTTP/%*d.%*d %d", &status) != 1)
        status = 0;

    if (status != 200)
    {
        sds line = sdsnewlen(req->proxy_reply, strcspn(req->proxy_reply, "\r\n"));
        sds err_message = sdscatprintf(sdsnew(NULL), "proxy refused the tunnel: %s", line);
        req->fn(req, EDC_HTTPS_EVENT_ERROR, err_message);
        sdsfree(err_message);
        sdsfree(line);
        edc_https_close_once((uv_handle_t *)req, edc_https_on_tcp_close);
        return;
    }

    uv_read_stop(stream);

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
        if (status != UV_ECANCELED && req->try_addr)
        {
            req->retry_pending = true;
            edc_https_close_once((uv_handle_t *)req, edc_https_on_tcp_close);
            return;
        }

        if (status != UV_ECANCELED)
        {
            sds err_message = sdscatprintf(sdsnew(NULL), "tcp connect failed: %s", uv_strerror(status));
            req->fn(req, EDC_HTTPS_EVENT_ERROR, err_message);
            sdsfree(err_message);
        }
        edc_https_close_once((uv_handle_t *)req, edc_https_on_tcp_close);
        return;
    }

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
        edc_https_ssl_bio_send(req, (const unsigned char *)connect_req, sdslen(connect_req));
        sdsfree(connect_req);
        uv_read_start((uv_stream_t *)req, edc_https_client_alloc_read_buf, edc_https_client_on_proxy_reply);
        return;
    }

    edc_https_start_tls(req);
}

static void edc_https_start_tls(struct edc_https_request *req)
{
    struct edc_https_client *client = req->client;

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
    mbedtls_ssl_set_hostname(&req->ssl, req->url_parser.host);
    mbedtls_ssl_set_bio(&req->ssl, req, edc_https_ssl_bio_send, edc_https_ssl_bio_recv, NULL);
    req->proxy_state = 2;
    uv_read_start((uv_stream_t *)req, edc_https_client_alloc_read_buf, edc_https_client_on_tcp_read);
    edc_https_client_drive_mbedtls(req);
}

static void edc_https_on_resolved(uv_getaddrinfo_t *req, int status, struct addrinfo *res)
{
    struct edc_https_request *http_req = uv_req_get_data((uv_req_t *)req);

    http_req->resolver = NULL;
    const bool closing = uv_is_closing((uv_handle_t *)&http_req->socket);

    if (status == UV_ECANCELED || closing)
    {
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

    http_req->addrs = res;
    http_req->try_addr = res;
    free(req);
    edc_https_request_release(http_req);
    try_next_address(http_req);
}

static void on_work_async(uv_async_t *handle)
{
    struct edc_https_client *client = EDC_CONTAINER_OF(handle, struct edc_https_client, work_async);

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
            log_error("edc_https_client: failed to create request for %s", work->url);
            free(work->url);
            free(work);
            continue;
        }

        struct addrinfo hints = {0};
        hints.ai_family = PF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;
        hints.ai_flags = 0;

        uv_getaddrinfo_t *req = malloc(sizeof(uv_getaddrinfo_t));
        uv_req_set_data((uv_req_t *)req, http_req);
        http_req->resolver = req;
        http_req->pending_closes++;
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
    struct edc_https_request *req = (struct edc_https_request *)handle;
    edc_https_request_close_timer(req);
    edc_https_request_release(req);
}

static void edc_https_client_close_walk(uv_handle_t *handle, void *arg)
{
    (void)arg;
    if (uv_is_closing(handle))
        return;

    if (handle->type == UV_TCP)
    {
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

    for (int i = 0; i < 50 && uv_loop_alive(&client->loop); i++)
    {
        uv_run(&client->loop, UV_RUN_NOWAIT);
        uv_sleep(10);
    }

    if (uv_loop_alive(&client->loop))
    {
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

}
