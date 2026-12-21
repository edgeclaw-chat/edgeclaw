#include "edc_update.h"

#include "cJSON.h"
#include "edc_https_client.h"
#include "edc_semver.h"

#include <stdlib.h>
#include <string.h>
#include <uv.h>

#define EDC_UPDATE_RELEASES_URL "https://github.com/edgeclaw-chat/edgeclaw/releases.atom"

#define EDC_UPDATE_CHECK_DELAY_MS 10000

const char *edc_update_target(void)
{
#if defined(_WIN32)
#if defined(_M_ARM64) || defined(__aarch64__)
    return "edgeclaw_aarch64_windows";
#else
    return "edgeclaw_amd64_windows";
#endif
#elif defined(__APPLE__)
#if defined(__aarch64__) || defined(__arm64__)
    return "edgeclaw_aarch64_macos";
#else
    return "edgeclaw_amd64_macos";
#endif
#else
#if defined(__aarch64__)
    return "edgeclaw_aarch64_linux";
#elif defined(__arm__)
    return "edgeclaw_arm_linux";
#elif defined(__riscv) && __riscv_xlen == 64
    return "edgeclaw_riscv64_linux_musl";
#elif defined(__riscv) && __riscv_xlen == 32
    return "edgeclaw_riscv32_linux_musl";
#else
    return "edgeclaw_amd64_linux";
#endif
#endif
}

sds edc_update_releases_url(void)
{
    const char *env = getenv("EDGECLAW_UPDATE_RELEASES_URL");
    return sdsnew((env && *env) ? env : EDC_UPDATE_RELEASES_URL);
}

const char *edc_update_current_version(const char *fallback)
{
    const char *env = getenv("EDGECLAW_UPDATE_CURRENT_VERSION");
    return (env && *env) ? env : fallback;
}

uint64_t edc_update_check_delay_ms(void)
{
    const char *env = getenv("EDGECLAW_UPDATE_CHECK_DELAY_MS");
    if (env && *env)
    {
        const long v = strtol(env, NULL, 10);
        if (v >= 0)
            return (uint64_t)v;
    }
    return EDC_UPDATE_CHECK_DELAY_MS;
}

static sds asset_name(const char *tag)
{
    return sdscatprintf(sdsempty(), "%s_%s.tar.gz", edc_update_target(), tag);
}

static bool release_has_asset(cJSON *assets, const char *want)
{
    if (!assets || !cJSON_IsArray(assets))
        return false;
    for (int i = 0; i < cJSON_GetArraySize(assets); i++)
    {
        cJSON *a = cJSON_GetArrayItem(assets, i);
        cJSON *name = a ? cJSON_GetObjectItem(a, "name") : NULL;
        if (name && cJSON_IsString(name) && strcmp(name->valuestring, want) == 0)
            return true;
    }
    return false;
}

struct update_state
{
    uv_mutex_t m;
    uv_cond_t c;
    int done;
    int status;
    int first_status;
    int err;
    sds body;
    size_t max;
    int over;
    const char *method;
};

static void update_on_event(struct edc_https_request *req, int ev, void *data)
{
    (void)data;
    struct update_state *st = edc_https_request_get_priv(req);
    if (!st)
        return;

    switch (ev)
    {
    case EDC_HTTPS_EVENT_HS: {
        const char *path = edc_https_request_get_path(req);
        const char *host = edc_https_request_get_host(req);
        const char *method = (st->method && *st->method) ? st->method : "GET";
        const char *accept = !strcmp(method, "HEAD") ? "*/*" : "application/atom+xml";
        sds hdr = sdscatprintf(sdsempty(),
                               "%s %s HTTP/1.1\r\nHost: %s\r\n"
                               "User-Agent: edgeclaw-update-check\r\n"
                               "Accept: %s\r\n"
                               "Connection: close\r\n\r\n",
                               method, path && path[0] ? path : "/", host ? host : "", accept);
        edc_https_request_write(req, (const unsigned char *)hdr, (size_t)sdslen(hdr));
        sdsfree(hdr);
        break;
    }
    case EDC_HTTPS_EVENT_HEADER: {
        const int s = edc_https_request_get_status(req);
        if (s > 0 && st->first_status == 0)
            st->first_status = s;
        st->status = s;
        break;
    }
    case EDC_HTTPS_EVENT_MSG: {
        uv_buf_t *buf = data;
        if (buf && buf->base)
        {
            if (!st->over && st->body && sdslen(st->body) + buf->len > st->max)
            {
                st->over = 1;
            }
            if (!st->over && st->body)
                st->body = sdscatlen(st->body, buf->base, buf->len);
            free(buf->base);
        }
        break;
    }
    case EDC_HTTPS_EVENT_ERROR:
        st->err = 1;
        break;
    case EDC_HTTPS_EVENT_CLOSE:
        uv_mutex_lock(&st->m);
        st->done = 1;
        uv_cond_signal(&st->c);
        uv_mutex_unlock(&st->m);
        break;
    default:
        break;
    }
}

static bool pick_from_root(cJSON *root, const char *current_version, bool allow_pre, sds *out_tag, sds *out_asset)
{
    if (out_tag)
        *out_tag = NULL;
    if (out_asset)
        *out_asset = NULL;

    const sds target = sdsnew(edc_update_target());
    sds best_tag = NULL;
    sds best_asset = NULL;

    for (int i = 0; i < cJSON_GetArraySize(root); i++)
    {
        cJSON *rel = cJSON_GetArrayItem(root, i);
        if (!rel || !cJSON_IsObject(rel))
            continue;

        cJSON *draft = cJSON_GetObjectItem(rel, "draft");
        if (draft && cJSON_IsTrue(draft))
            continue;
        cJSON *pre = cJSON_GetObjectItem(rel, "prerelease");
        if (!allow_pre && pre && cJSON_IsTrue(pre))
            continue;

        cJSON *tag = cJSON_GetObjectItem(rel, "tag_name");
        if (!tag || !cJSON_IsString(tag) || !tag->valuestring[0])
            continue;

        sds want = asset_name(tag->valuestring);
        const bool has = release_has_asset(cJSON_GetObjectItem(rel, "assets"), want);
        sdsfree(want);
        if (!has)
            continue;

        if (!edc_semver_is_newer(tag->valuestring, current_version))
            continue;

        if (best_tag && !edc_semver_is_newer(tag->valuestring, best_tag))
            continue;

        sdsfree(best_tag);
        sdsfree(best_asset);
        best_tag = sdsnew(tag->valuestring);
        best_asset = asset_name(tag->valuestring);
    }

    sdsfree(target);

    if (!best_tag)
        return false;

    if (out_tag)
        *out_tag = best_tag;
    else
        sdsfree(best_tag);
    if (out_asset)
        *out_asset = best_asset;
    else
        sdsfree(best_asset);
    return true;
}

static sds *feed_tags(const char *feed, size_t *out_n)
{
    if (!feed || !*feed)
        return NULL;
    if (out_n)
        *out_n = 0;

    size_t n = 0, cap = 8;
    sds *tags = sds_malloc((cap + 1) * sizeof(*tags));
    if (!tags)
        return NULL;
    tags[0] = NULL;

    const char *p = feed;
    while ((p = strstr(p, "<entry")) != NULL)
    {
        const char *entry_end = strstr(p, "</entry>");
        const char *id = strstr(p, "<id>");
        if (!id || (entry_end && id > entry_end))
            break;
        p = id + 4;
        const char *end = strstr(p, "</id>");
        if (!end || (entry_end && end > entry_end))
            break;
        const char *slash = NULL;
        for (const char *q = p; q < end; q++)
            if (*q == '/')
                slash = q;
        const char *tag = slash ? slash + 1 : p;
        size_t len = (size_t)(end - tag);
        if (len > 0)
        {
            if (n + 1 >= cap)
            {
                cap *= 2;
                sds *grown = sds_realloc(tags, (cap + 1) * sizeof(*tags));
                if (!grown)
                    break;
                tags = grown;
            }
            tags[n++] = sdsnewlen(tag, len);
            tags[n] = NULL;
        }
        p = end + 5;
    }

    if (out_n)
        *out_n = n;
    if (n == 0)
    {
        sds_free(tags);
        return NULL;
    }
    return tags;
}

static bool tag_channel_ok(const char *tag, bool allow_pre)
{
    return allow_pre || strchr(tag, '-') == NULL;
}

#define EDC_UPDATE_FETCH_ATTEMPTS 3

static edc_update_outcome fetch_once(struct edc_https_client *client, const char *url, const char *method,
                                     sds *out_body, size_t max_bytes, int timeout_ms, int *out_status,
                                     int *out_first_status)
{
    struct update_state st;
    memset(&st, 0, sizeof(st));
    uv_mutex_init(&st.m);
    uv_cond_init(&st.c);
    st.body = sdsempty();
    st.max = max_bytes > 0 ? max_bytes : 1u << 20;
    st.method = method;

    edc_update_outcome result = EDC_UPDATE_CONNECT_FAILED;
    if (edc_https_client_connect(client, url, update_on_event, &st) == 0)
    {
        uv_mutex_lock(&st.m);
        while (!st.done)
        {
            if (uv_cond_timedwait(&st.c, &st.m, (uint64_t)(timeout_ms > 0 ? timeout_ms : 1) * 1000000ULL) != 0)
                break;
        }
        const int done = st.done, status = st.status, err = st.err, over = st.over;
        const int first_status = st.first_status;
        uv_mutex_unlock(&st.m);

        *out_status = done ? status : 0;
        if (out_first_status)
            *out_first_status = done ? first_status : 0;
        if (!done)
            result = EDC_UPDATE_TIMEOUT;
        else if (err)
            result = EDC_UPDATE_CONNECT_FAILED;
        else if (over)
            result = EDC_UPDATE_BODY_TOO_LARGE;
        else if (status == 0)
            result = EDC_UPDATE_NO_RESPONSE;
        else
            result = EDC_UPDATE_OK;
    }

    if (out_body && result == EDC_UPDATE_OK)
    {
        *out_body = st.body;
        st.body = NULL;
    }
    sdsfree(st.body);
    uv_cond_destroy(&st.c);
    uv_mutex_destroy(&st.m);
    return result;
}

bool edc_update_check_ex(const char *cacert_path, const char *api_url, const char *current_version, bool allow_pre,
                         size_t max_bytes, int timeout_ms, sds *out_tag, sds *out_asset, edc_update_diag *diag)
{
    if (diag)
    {
        diag->outcome = EDC_UPDATE_BAD_ARG;
        diag->http_status = 0;
    }

    if (out_tag)
        *out_tag = NULL;
    if (out_asset)
        *out_asset = NULL;
    if (!api_url || !api_url[0] || !current_version)
        return false;

    struct edc_https_client *client = edc_https_client_new(cacert_path);
    if (!client)
    {
        if (diag)
            diag->outcome = EDC_UPDATE_CONNECT_FAILED;
        return false;
    }
    if (diag)
        diag->outcome = EDC_UPDATE_CONNECT_FAILED;

    int status = 0;
    sds feed = NULL;
    edc_update_outcome fetch_result = EDC_UPDATE_CONNECT_FAILED;
    for (int attempt = 0; attempt < EDC_UPDATE_FETCH_ATTEMPTS; attempt++)
    {
        fetch_result = fetch_once(client, api_url, "GET", &feed, max_bytes, timeout_ms, &status, NULL);
        if (fetch_result != EDC_UPDATE_TIMEOUT && fetch_result != EDC_UPDATE_NO_RESPONSE)
            break;
    }
    if (diag && fetch_result == EDC_UPDATE_OK)
        diag->http_status = status;

    bool ok = false;
    if (fetch_result != EDC_UPDATE_OK)
    {
        if (diag)
            diag->outcome = fetch_result;
    }
    else if (status != 200)
    {
        if (diag)
            diag->outcome = EDC_UPDATE_HTTP_STATUS;
    }
    else
    {
        size_t tags_n = 0;
        sds *tags = feed_tags(feed, &tags_n);
        if (!tags)
        {
            if (diag)
                diag->outcome = EDC_UPDATE_MALFORMED;
        }
        else
        {
            sds *ordered = NULL;
            size_t ordered_n = 0;
            for (size_t i = 0; tags[i]; i++)
            {
                if (!tag_channel_ok(tags[i], allow_pre) ||
                    !edc_semver_is_newer(tags[i], current_version))
                    continue;
                size_t pos = 0;
                while (pos < ordered_n && edc_semver_is_newer(ordered[pos], tags[i]))
                    pos++;
                sds *grown = sds_realloc(ordered, (ordered_n + 2) * sizeof(*grown));
                if (!grown)
                    break;
                ordered = grown;
                memmove(ordered + pos + 1, ordered + pos, (ordered_n - pos) * sizeof(*ordered));
                ordered[pos] = tags[i];
                ordered[++ordered_n] = NULL;
                tags[i] = NULL;
            }

            sds download_base;
            const char *atom = strstr(api_url, "/releases.atom");
            if (atom)
                download_base = sdscatprintf(sdsnewlen(api_url, (size_t)(atom - api_url)), "/releases/download");
            else
                download_base = sdscatprintf(sdsnew(api_url), "/download");

            bool probe_failed = false;
            for (size_t i = 0; i < ordered_n && !ok; i++)
            {
                sds asset = asset_name(ordered[i]);
                sds probe_url = sdscatprintf(sdsempty(), "%s/%s/%s", download_base, ordered[i], asset);
                int probe_status = 0, probe_first = 0;
                edc_update_outcome pr = EDC_UPDATE_CONNECT_FAILED;
                for (int attempt = 0; attempt < EDC_UPDATE_FETCH_ATTEMPTS; attempt++)
                {
                    pr = fetch_once(client, probe_url, "HEAD", NULL, max_bytes, timeout_ms, &probe_status,
                                    &probe_first);
                    if (probe_first == 200 || probe_first == 302 ||
                        (pr != EDC_UPDATE_TIMEOUT && pr != EDC_UPDATE_NO_RESPONSE))
                        break;
                }
                sdsfree(probe_url);
                const bool asset_exists = probe_first == 200 || probe_first == 302;
                if (asset_exists)
                {
                    if (out_tag)
                        *out_tag = sdsdup(ordered[i]);
                    if (out_asset)
                        *out_asset = asset;
                    else
                        sdsfree(asset);
                    ok = true;
                }
                else
                {
                    if (pr != EDC_UPDATE_OK && !probe_failed)
                        probe_failed = true;
                    sdsfree(asset);
                }
            }
            sdsfree(download_base);

            if (diag)
            {
                if (ok)
                    diag->outcome = EDC_UPDATE_OK;
                else if (probe_failed)
                    diag->outcome = EDC_UPDATE_NO_RESPONSE;
                else
                    diag->outcome = EDC_UPDATE_UP_TO_DATE;
            }

            for (size_t i = 0; ordered && ordered[i]; i++)
                sdsfree(ordered[i]);
            sds_free(ordered);
        }
        for (size_t i = 0; i < tags_n; i++)
            if (tags[i])
                sdsfree(tags[i]);
        sds_free(tags);
    }

    sdsfree(feed);
    edc_https_client_free(client);
    return ok;
}

bool edc_update_check(const char *cacert_path, const char *api_url, const char *current_version, bool allow_pre,
                      size_t max_bytes, int timeout_ms, sds *out_tag, sds *out_asset)
{
    return edc_update_check_ex(cacert_path, api_url, current_version, allow_pre, max_bytes, timeout_ms, out_tag,
                               out_asset, NULL);
}

bool edc_update_pick(const char *releases_json, const char *current_version, bool allow_pre, sds *out_tag, sds *out_asset)
{
    if (out_tag)
        *out_tag = NULL;
    if (out_asset)
        *out_asset = NULL;
    if (!releases_json || !current_version)
        return false;

    cJSON *root = cJSON_Parse(releases_json);
    if (!root)
        return false;
    if (!cJSON_IsArray(root))
    {
        cJSON_Delete(root);
        return false;
    }

    const bool got = pick_from_root(root, current_version, allow_pre, out_tag, out_asset);
    cJSON_Delete(root);
    return got;
}

static const char *const k_outcome_names[] = {
    [EDC_UPDATE_OK] = "an offer",
    [EDC_UPDATE_UP_TO_DATE] = "up to date",
    [EDC_UPDATE_BAD_ARG] = "bad argument",
    [EDC_UPDATE_CONNECT_FAILED] = "could not connect",
    [EDC_UPDATE_TIMEOUT] = "timed out",
    [EDC_UPDATE_NO_RESPONSE] = "no response before the peer closed",
    [EDC_UPDATE_HTTP_STATUS] = "non-200 status",
    [EDC_UPDATE_BODY_TOO_LARGE] = "response past the cap",
    [EDC_UPDATE_MALFORMED] = "response is not the release list",
};

const char *edc_update_outcome_name(edc_update_outcome outcome)
{
    const size_t n = sizeof(k_outcome_names) / sizeof(k_outcome_names[0]);
    return ((size_t)outcome < n && k_outcome_names[outcome]) ? k_outcome_names[outcome] : "unknown outcome";
}
