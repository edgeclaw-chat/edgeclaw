#include "edc_proxy.h"

#include "edc_compat.h"
#include "edc_string_utils.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const kProxyVars[] = {"https_proxy", "HTTPS_PROXY", "all_proxy", "ALL_PROXY"};
static const char *const kNoProxyVars[] = {"no_proxy", "NO_PROXY"};

static const char *first_env(const char *const *names, size_t n)
{
    for (size_t i = 0; i < n; i++)
    {
        const char *v = getenv(names[i]);
        if (v && v[0])
            return v;
    }
    return NULL;
}

static bool starts_with_ci(const char *s, const char *prefix)
{
    for (size_t i = 0; prefix[i]; i++)
    {
        if (s[i] == '\0')
            return false;
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)prefix[i]))
            return false;
    }
    return true;
}

static void host_only(char *host)
{
    while (*host == '.')
        memmove(host, host + 1, strlen(host));

    char *colon = strrchr(host, ':');
    if (colon && strchr(colon, ']') == NULL && strcmp(colon, ":") != 0)
    {
        if (strchr(host, '[') == NULL)
            *colon = '\0';
    }
}

static bool host_matches(const char *target, const char *entry)
{
    if (strcmp(entry, "*") == 0)
        return true;
    if (strcasecmp(target, entry) == 0)
        return true;

    const size_t tl = strlen(target);
    const size_t el = strlen(entry);
    if (el > 0 && tl > el && strcasecmp(target + (tl - el), entry) == 0 && target[tl - el - 1] == '.')
        return true;
    return false;
}

static bool no_proxy_excludes(const char *target_host)
{
    const char *np = first_env(kNoProxyVars, sizeof(kNoProxyVars) / sizeof(kNoProxyVars[0]));
    if (!np || !target_host)
        return false;

    const char *p = np;
    while (*p)
    {
        while (*p == ',' || *p == ' ' || *p == '\t')
            p++;
        if (!*p)
            break;

        const char *end = p;
        while (*end && *end != ',' && *end != ' ' && *end != '\t')
            end++;

        char entry[256];
        const size_t len = (size_t)(end - p);
        if (len > 0 && len < sizeof(entry))
        {
            memcpy(entry, p, len);
            entry[len] = '\0';
            host_only(entry);
            if (host_matches(target_host, entry))
                return true;
        }
        p = end;
    }
    return false;
}

static sds basic_auth(const char *userinfo)
{
    if (!userinfo || !userinfo[0])
        return NULL;
    sds encoded = edc_base64_encode((const unsigned char *)userinfo, strlen(userinfo));
    if (!encoded)
        return NULL;
    sds header = sdscatprintf(sdsempty(), "Basic %s", encoded);
    sdsfree(encoded);
    return header;
}

bool edc_proxy_resolve(const char *target_host, struct edc_proxy *out, const char **why)
{
    if (out)
    {
        out->host = NULL;
        out->port = 0;
        out->auth = NULL;
    }
    if (why)
        *why = NULL;

    const char *value = first_env(kProxyVars, sizeof(kProxyVars) / sizeof(kProxyVars[0]));
    if (!value)
        return false;

    if (target_host && no_proxy_excludes(target_host))
    {
        if (why)
            *why = "excluded by no_proxy";
        return false;
    }

    const char *rest = value;
    const char *scheme_end = strstr(value, "://");
    if (scheme_end)
    {
        const size_t scheme_len = (size_t)(scheme_end - value);
        if (scheme_len != 4 || !starts_with_ci(value, "http"))
        {
            if (why)
                *why = "only an http:// proxy is supported (socks and https:// proxies are not)";
            return false;
        }
        rest = scheme_end + 3;
    }

    char work[1024];
    snprintf(work, sizeof(work), "%s", rest);

    char *at = strrchr(work, '@');
    char *hostpart = work;
    sds auth = NULL;
    if (at)
    {
        *at = '\0';
        auth = basic_auth(work);
        hostpart = at + 1;
    }

    char *slash = strchr(hostpart, '/');
    if (slash)
        *slash = '\0';

    if (!hostpart[0])
    {
        sdsfree(auth);
        if (why)
            *why = "the proxy setting names no host";
        return false;
    }

    char host[1024];
    int port = 80;
    if (hostpart[0] == '[')
    {
        const char *close = strchr(hostpart, ']');
        if (!close)
        {
            sdsfree(auth);
            if (why)
                *why = "the bracketed IPv6 proxy address is unterminated";
            return false;
        }
        snprintf(host, sizeof(host), "%.*s", (int)(close - hostpart - 1), hostpart + 1);
        if (close[1] == ':' && close[2])
            port = atoi(close + 2);
    }
    else
    {
        char *colon = strrchr(hostpart, ':');
        if (colon)
        {
            *colon = '\0';
            if (colon[1])
                port = atoi(colon + 1);
        }
        snprintf(host, sizeof(host), "%s", hostpart);
    }

    if (port <= 0 || port > 65535)
    {
        sdsfree(auth);
        if (why)
            *why = "the proxy setting has an invalid port";
        return false;
    }

    if (out)
    {
        out->host = sdsnew(host);
        out->port = port;
        out->auth = auth;
        if (!out->host)
        {
            sdsfree(auth);
            if (why)
                *why = "out of memory reading the proxy setting";
            return false;
        }
    }
    else
    {
        sdsfree(auth);
    }
    return true;
}

void edc_proxy_clear(struct edc_proxy *p)
{
    if (!p)
        return;
    sdsfree(p->host);
    sdsfree(p->auth);
    p->host = NULL;
    p->auth = NULL;
    p->port = 0;
}
