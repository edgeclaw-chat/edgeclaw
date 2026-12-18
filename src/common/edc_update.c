#include "edc_update.h"

#include "cJSON.h"
#include "edc_https_client.h"
#include "edc_semver.h"

#include <stdlib.h>
#include <string.h>
#include <uv.h>

/* The public release feed. Served by github.com (not api.github.com), so it consumes none of
 * the 60 anonymous API requests per hour shared by every IP behind a NAT -- the rate limit
 * that used to turn --update-check into a misleading "up to date". The feed carries one entry
 * per release with its tag in <id>; archives are probed separately with HEAD, also on
 * github.com, which redirects to the asset without touching the API budget. */
#define EDC_UPDATE_RELEASES_URL "https://github.com/edgeclaw-chat/edgeclaw/releases.atom"

/* Default delay before the launch-time request; see edc_update_check_delay_ms(). */
#define EDC_UPDATE_CHECK_DELAY_MS 10000

/* The asset target for this build. Mirrors tools/install.sh's platform table -- those two
 * must agree, because one downloads what the other would have.
 *
 * No libc-musl distinction: the musl builds are published under their own target names, but a
 * running binary knows which one it is only by its own name, and getting that wrong would
 * fetch a build that cannot exec. The glibc target is the safe default; the pre-replace
 * `--version` probe refuses a binary that will not run. */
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
    /* RISC-V releases are statically linked against musl, matching the other
     * cross-compiled Linux targets; no glibc archive is published for these CPUs. */
    return "edgeclaw_riscv64_linux_musl";
#elif defined(__riscv) && __riscv_xlen == 32
    return "edgeclaw_riscv32_linux_musl";
#else
    return "edgeclaw_amd64_linux";
#endif
#endif
}

/* The release endpoint, honouring EDGECLAW_UPDATE_RELEASES_URL. See edc_update.h for why. */
sds edc_update_releases_url(void)
{
    const char *env = getenv("EDGECLAW_UPDATE_RELEASES_URL");
    return sdsnew((env && *env) ? env : EDC_UPDATE_RELEASES_URL);
}

/* The version to compare against, honouring EDGECLAW_UPDATE_CURRENT_VERSION. */
const char *edc_update_current_version(const char *fallback)
{
    const char *env = getenv("EDGECLAW_UPDATE_CURRENT_VERSION");
    return (env && *env) ? env : fallback;
}

/* Delay before the launch-time request, honouring EDGECLAW_UPDATE_CHECK_DELAY_MS. */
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

/* The archive name for |tag| on this target; the release workflow builds exactly this. */
static sds asset_name(const char *tag)
{
    return sdscatprintf(sdsempty(), "%s_%s.tar.gz", edc_update_target(), tag);
}

/* Does this release carry the archive we need? A release can exist without an asset for this
 * platform (a partial matrix), and offering it would produce a 404 at download time. */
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

/* ── the network half ───────────────────────────────────────────────────────
 * Everything above is pure; this is the one part that talks to the world. It is kept in its
 * own translation unit's worth of code (but the same file, so the selection rules and the
 * fetch stay in step) because the tests drive it through a local HTTP server instead of
 * GitHub.
 *
 * The blocking shape is copied deliberately from edc_endpoint_probe: the HTTPS client runs on
 * its own uv loop, so the caller waits on a condvar with a deadline. Sharing that shape means
 * one fewer thing that behaves differently from the rest of the codebase.
 */

struct update_state
{
    uv_mutex_t m;
    uv_cond_t c;
    int done;
    int status;  /* the last status line seen, 0 when none arrived */
    int first_status; /* the FIRST status line seen -- the authoritative host's own answer,
                       * before any redirect hop (whose CDN can be flaky) */
    int err;     /* an ERROR event fired (DNS/TLS/timeout) */
    sds body;    /* accumulated response body */
    size_t max;  /* stop accumulating past this */
    int over;    /* the body exceeded |max| */
    const char *method; /* "GET" for the feed, "HEAD" for an asset probe */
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
        /* No Authorization header: the releases endpoint is public, and sending a token to
         * it would be both unnecessary and a leak. */
        const char *path = edc_https_request_get_path(req);
        const char *host = edc_https_request_get_host(req);
        const char *method = (st->method && *st->method) ? st->method : "GET";
        /* A HEAD asset probe wants no representation; the feed wants the Atom XML. Neither
         * endpoint needs a GitHub API token -- both are plain github.com requests. */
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
        /* data is a uv_buf_t* owned by the caller -- it must be freed here either way. */
        uv_buf_t *buf = data;
        if (buf && buf->base)
        {
            if (!st->over && st->body && sdslen(st->body) + buf->len > st->max)
            {
                /* Stop keeping bytes, but let the transfer finish so the socket closes
                 * normally rather than through a teardown race. */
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

/* The selection rules, over an already-parsed array.
 *
 * Split out of edc_update_pick so the caller that has to tell "nothing newer" apart from
 * "the body was not the release list" can do so: parsing happens once, and its failure is
 * reported as EDC_UPDATE_MALFORMED by edc_update_check_ex rather than as an empty result.
 * |root| must be an array. */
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

        /* Drafts are invisible on the Releases page; a release candidate is only offered when
         * the caller asked for pre-releases. GitHub's own `prerelease` flag is the authority
         * here -- deriving it from the tag suffix would disagree with the release page. */
        cJSON *draft = cJSON_GetObjectItem(rel, "draft");
        if (draft && cJSON_IsTrue(draft))
            continue;
        cJSON *pre = cJSON_GetObjectItem(rel, "prerelease");
        if (!allow_pre && pre && cJSON_IsTrue(pre))
            continue;

        cJSON *tag = cJSON_GetObjectItem(rel, "tag_name");
        if (!tag || !cJSON_IsString(tag) || !tag->valuestring[0])
            continue;

        /* Only releases that actually carry this platform's archive are candidates, so an
         * older platform build is offered rather than a newer release that lacks it. */
        sds want = asset_name(tag->valuestring);
        const bool has = release_has_asset(cJSON_GetObjectItem(rel, "assets"), want);
        sdsfree(want);
        if (!has)
            continue;

        /* Strictly newer than the running build; equal is "already current". */
        if (!edc_semver_is_newer(tag->valuestring, current_version))
            continue;

        /* Keep the highest: the API returns newest-first, but relying on that would make the
         * result depend on a server-side ordering nobody promises. */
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

/* Pull release tags out of a GitHub Atom feed. Each entry looks like:
 *
 *   <id>tag:github.com,2008:Repository/1447922093/v0.1.14</id>
 *
 * The trailing component is the tag; install.sh reads the same place (not <title>, which
 * other projects fill with arbitrary prose). The feed omits drafts and is newest-first, but
 * the caller still picks the semver-highest candidate rather than trusting that order.
 * Returns an array of newly allocated sds tags (NULL-terminated); caller frees each and the
 * array. |out_n| receives the number of written entries: the caller needs that count because
 * it may null out entries whose ownership it transfers, making the array sparse. Returns
 * NULL when the body holds no recognisable release tags. */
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

    /* Only <id>s inside <entry> are releases. The feed itself has a leading <id> whose last
     * component is "releases" -- not a tag; skipping it is cleaner than relying on semver to
     * reject it downstream. */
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
        /* The tag is the last '/'-separated component of the id. */
        const char *slash = NULL;
        for (const char *q = p; q < end; q++)
            if (*q == '/')
                slash = q;
        const char *tag = slash ? slash + 1 : p;
        size_t len = (size_t)(end - tag);
        if (len > 0)
        {
            /* A pre-release tag carries '-' by this project's convention (release.yml marks
             * prereleases that way, and install.sh uses the same rule). Filtering here keeps
             * stable builds from ever probing a candidate they would refuse. */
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

/* Is this tag admissible for the channel? Mirrors install.sh/resolve_tag: a '-' in the tag
 * means pre-release. Drafts never appear in the feed at all. */
static bool tag_channel_ok(const char *tag, bool allow_pre)
{
    return allow_pre || strchr(tag, '-') == NULL;
}

/* How many times a no-answer failure is retried before giving up.
 *
 * Measured on the release feed through a transparent gateway: roughly 1 request in 30 came
 * back as a completed connection carrying NO HTTP status line (the gateway accepts the TCP
 * and TLS connection, then closes without answering). curl was 30/30 over the same interval,
 * so this is a transient on the path, not a broken client or a dead endpoint. Retrying the
 * same GET/HEAD a couple of times turns that flake into a normal answer. Only no-answer
 * failures are retried: a real 404/403/500 or a malformed body will not change on a second
 * request, and a deterministic failure in a test must stay one request. */
#define EDC_UPDATE_FETCH_ATTEMPTS 3

/* One fetch, parameterised by method ("GET" for the feed, "HEAD" for an asset probe).
 *
 * Fills |out_status| with the final status line and, for GET, accumulates the body into
 * |out_body|. Returns one of the connection-level outcomes; a non-200 status is NOT an error
 * here -- the caller decides what a 404 or a 302 means for that particular request.
 *
 * A CLOSE with no status line and no ERROR event is NOT EDC_UPDATE_OK. The HTTPS client treats
 * a clean peer close (close_notify) as the normal end of a response, so it cannot distinguish
 * "the peer finished answering" from "the peer never answered". Reporting OK with status 0
 * let the caller call that a 404 (no archive for this platform, so up to date) or print
 * "the connection closed before answering" with an empty status -- both wrong: nothing was
 * determined. Such a response is a TRANSPORT failure, distinct from an answered non-200. */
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
            result = EDC_UPDATE_NO_RESPONSE; /* clean close, but nothing was answered */
        else
            result = EDC_UPDATE_OK; /* status classification is the caller's job */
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

    /* 1. Fetch the Atom feed (one GET on github.com, zero API quota). A gateway that accepts
     * the connection and then closes without answering is transient -- measured at about 1 in
     * 30 on this very endpoint while curl succeeded every time -- so retry the no-answer
     * outcomes before concluding anything. `fetch_once` starts a fresh request each call; the
     * client owns a queue, so sequential requests on it are safe. */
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
            diag->outcome = fetch_result; /* TIMEOUT / CONNECT_FAILED / BODY_TOO_LARGE */
    }
    else if (status != 200)
    {
        /* github.com serves the feed without an API key, so a non-200 is a real failure;
         * recorded for the diagnostic, silent for the launch path. */
        if (diag)
            diag->outcome = EDC_UPDATE_HTTP_STATUS;
    }
    else
    {
        /* 2. Parse candidate tags. A body that is not a feed is MALFORMED, not "up to date". */
        size_t tags_n = 0;
        sds *tags = feed_tags(feed, &tags_n);
        if (!tags)
        {
            if (diag)
                diag->outcome = EDC_UPDATE_MALFORMED;
        }
        else
        {
            /* 3. Consider only tags newer than this build and admitted by the channel, highest
             * semver first. For each, HEAD its archive on github.com; a 404 (or any non-200)
             * means that release has no build for this platform, so fall through to the next.
             * This is the feed equivalent of the API's assets check. */
            sds *ordered = NULL;
            size_t ordered_n = 0;
            for (size_t i = 0; tags[i]; i++)
            {
                if (!tag_channel_ok(tags[i], allow_pre) ||
                    !edc_semver_is_newer(tags[i], current_version))
                    continue;
                /* Insert into |ordered|, keeping semver-descending order. */
                size_t pos = 0;
                while (pos < ordered_n && edc_semver_is_newer(ordered[pos], tags[i]))
                    pos++;
                sds *grown = sds_realloc(ordered, (ordered_n + 2) * sizeof(*grown));
                if (!grown)
                    break;
                ordered = grown;
                memmove(ordered + pos + 1, ordered + pos, (ordered_n - pos) * sizeof(*ordered));
                ordered[pos] = tags[i]; /* ownership moves to |ordered| */
                ordered[++ordered_n] = NULL;
                tags[i] = NULL;         /* and leave a hole in |tags| for the cleanup below */
            }

            /* Derive the asset download base from the feed URL: production's
             * ".../releases.atom" becomes ".../releases/download", and a test pointing the
             * feed at a local stub gets its asset probes on that same stub. */
            sds download_base;
            const char *atom = strstr(api_url, "/releases.atom");
            if (atom)
                download_base = sdscatprintf(sdsnewlen(api_url, (size_t)(atom - api_url)), "/releases/download");
            else
                download_base = sdscatprintf(sdsnew(api_url), "/download"); /* generic stub path */

            /* A no-answer on a probe is NOT evidence that the archive is missing -- that is
             * precisely the mistake that made a flaky gateway report "up to date". Retry it,
             * and remember that the round was incomplete if it never answered: such a check
             * determined nothing and must never be reported as a clean "up to date".
             *
             * Existence is decided from the FIRST status line, the answer github.com itself
             * gave before any redirect. GitHub replies 302 (to the release-assets CDN) when
             * the archive EXISTS and 404 when it does not. The client follows that redirect,
             * but the CDN hop is a separate host on a separate, flaky path -- measured here it
             * intermittently answered 618 or closed with no response. Treating the FINAL status
             * as authoritative made an existing v0.1.23 look like "no archive for this
             * platform", i.e. a confident but false "up to date". 200 (a stub answering the
             * probe directly) and 302 both mean the asset is there; only a real 404 from the
             * originating host means it is absent. */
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
                    /* A 302/200 from the origin already answers the existence question, so a
                     * failed CDN hop after it needs no retry. Otherwise retry only failures
                     * that a second attempt could plausibly fix. */
                    if (probe_first == 200 || probe_first == 302 ||
                        (pr != EDC_UPDATE_TIMEOUT && pr != EDC_UPDATE_NO_RESPONSE))
                        break;
                }
                sdsfree(probe_url);
                /* github.com's own answer is authoritative: 200 (a stub, or GitHub serving
                 * the asset directly) and 302 (redirect to the CDN, i.e. the archive exists)
                 * both prove presence, EVEN IF the later CDN hop failed or never answered --
                 * the whole point of using first_status. A 404 from GitHub means genuinely
                 * absent; anything else is inconclusive and marks the round incomplete. */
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
                    diag->outcome = EDC_UPDATE_NO_RESPONSE; /* an unprobed candidate, not "up to date" */
                else
                    diag->outcome = EDC_UPDATE_UP_TO_DATE;
            }

            /* |ordered| owns the tags it took; the rest stay in |tags|. Free each once,
             * using the sentinel-terminated loops where ownership never changed. */
            for (size_t i = 0; ordered && ordered[i]; i++)
                sdsfree(ordered[i]);
            sds_free(ordered);
        }
        /* |tags| is now SPARSE: every admitted tag's slot was set to NULL when its
         * ownership moved to |ordered|. A "walk until NULL" loop therefore stops at the
         * first hole and leaks every still-owned tag after it -- exactly valgrind record
         * 13 (sdsnewlen from feed_tags, definitely lost). Walk |tags_n| slots instead:
         * feed_tags() reported how many it wrote, so every index < tags_n is valid. */
        for (size_t i = 0; i < tags_n; i++)
            if (tags[i]) /* NULL = ownership moved to |ordered|, already freed there */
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

/* Names for the outcomes, indexed by the enum.
 *
 * Written as data, not a switch: this exists so callers can report the reason without each of
 * them keeping its own copy of the mapping, and callers that are not the diagnostic have no
 * business owning user-facing phrasing. A switch here would also put a line of unreachable
 * code per outcome in a coverage report, which is what prompted the table. */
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
