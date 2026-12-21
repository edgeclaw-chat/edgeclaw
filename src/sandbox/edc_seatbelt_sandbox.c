
#include "edc_seatbelt_sandbox.h"

#include <stddef.h>

#if defined(__APPLE__)

#include "edc_compat.h"
#include "log.h"
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

typedef int (*edc_sandbox_init_fn)(const char *profile, uint64_t flags, char **errorbuf);
typedef void (*edc_sandbox_free_error_fn)(char *errorbuf);

struct edc_seatbelt_api
{
    edc_sandbox_init_fn init;
    edc_sandbox_free_error_fn free_error;
};

static bool seatbelt_api_load(struct edc_seatbelt_api *api)
{
    memset(api, 0, sizeof(*api));

    void *h = dlopen("/usr/lib/libsandbox.1.dylib", RTLD_LAZY | RTLD_LOCAL);

    api->init = (edc_sandbox_init_fn)dlsym(RTLD_DEFAULT, "sandbox_init");
    api->free_error = (edc_sandbox_free_error_fn)dlsym(RTLD_DEFAULT, "sandbox_free_error");

    if (!api->init && h)
        api->init = (edc_sandbox_init_fn)dlsym(h, "sandbox_init");
    if (!api->free_error && h)
        api->free_error = (edc_sandbox_free_error_fn)dlsym(h, "sandbox_free_error");

    return api->init != NULL;
}

bool edc_seatbelt_available(void)
{
    struct edc_seatbelt_api api;
    return seatbelt_api_load(&api);
}

bool edc_seatbelt_apply(const char *profile, char **err)
{
    if (err)
        *err = NULL;
    if (!profile)
        return false;

    struct edc_seatbelt_api api;
    if (!seatbelt_api_load(&api))
    {
        if (err)
            *err = strdup("sandbox_init unavailable (libsandbox not loaded)");
        return false;
    }

    char *e = NULL;
    int rc = api.init(profile, 0, &e);
    if (rc != 0)
    {
        if (err)
            *err = strdup(e ? e : "sandbox_init failed");
        if (e && api.free_error)
            api.free_error(e);
        return false;
    }

    if (e && api.free_error)
        api.free_error(e);
    return true;
}

struct sbuf
{
    char *p;
    size_t len;
    size_t cap;
    bool oom;
};

static void sbuf_need(struct sbuf *b, size_t extra)
{
    if (b->oom)
        return;
    if (b->len + extra + 1 <= b->cap)
        return;
    size_t cap = b->cap ? b->cap : 1024;
    while (cap < b->len + extra + 1)
        cap *= 2;
    char *np = realloc(b->p, cap);
    if (!np)
    {
        b->oom = true;
        return;
    }
    b->p = np;
    b->cap = cap;
}

static void sbuf_addn(struct sbuf *b, const char *s, size_t n)
{
    sbuf_need(b, n);
    if (b->oom)
        return;
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}

static void sbuf_adds(struct sbuf *b, const char *s)
{
    sbuf_addn(b, s, strlen(s));
}

static bool sbuf_path(struct sbuf *b, const char *filter, const char *path)
{
    char real[PATH_MAX];
    if (!realpath(path, real))
        return false;

    sbuf_adds(b, "(");
    sbuf_adds(b, filter);
    sbuf_adds(b, " \"");
    for (const char *p = real; *p; p++)
    {
        if (*p == '"' || *p == '\\')
        {
            char esc[2] = {'\\', *p};
            sbuf_addn(b, esc, 2);
        }
        else
            sbuf_addn(b, p, 1);
    }
    sbuf_adds(b, "\")");
    return true;
}

struct entry
{
    char *path;   /* resolved */
    bool rw;
    size_t depth;
};

static int entry_cmp(const void *va, const void *vb)
{
    const struct entry *a = va;
    const struct entry *b = vb;
    if (a->depth != b->depth)
        return a->depth < b->depth ? -1 : 1;
    if (a->rw != b->rw)
        return a->rw ? 1 : -1;
    return 0;
}

static size_t count_paths(const char **paths)
{
    size_t n = 0;
    while (paths && paths[n])
        n++;
    return n;
}

static void emit_capabilities(struct sbuf *b)
{
    sbuf_adds(b,
              "(allow process-exec)\n"
              "(allow process-fork)\n"
              "(allow process-info-pidinfo (target self))\n"
              "(allow signal)\n"
              "(allow sysctl-read)\n"
              "(allow system-info)\n"
              "(allow mach-lookup)\n"
              "(allow ipc-posix-shm)\n"
              "(allow pseudo-tty)\n"
              "(allow network-outbound network-inbound system-socket)\n"
              "(allow file-write* (literal \"/dev/null\") (literal \"/dev/stdout\") (literal \"/dev/stderr\")"
              " (literal \"/dev/stdin\") (literal \"/dev/tty\"))\n"
              "(allow file-write* (regex #\"^/dev/fd/\"))\n"
              "(allow file-map-executable)\n"
              "(allow file-read-metadata)\n");
}

static void emit_read_baseline(struct sbuf *b)
{
    sbuf_adds(b, "(allow file-read* (literal \"/\"))\n");
    sbuf_adds(b,
              "(allow file-read*"
              " (subpath \"/usr/lib\") (subpath \"/usr/share\")"
              " (subpath \"/System\") (subpath \"/System/Volumes/Preboot\")"
              " (subpath \"/Library/Apple\") (subpath \"/private/var/db/dyld\")"
              " (subpath \"/private/etc\") (subpath \"/dev\"))\n");
}

char *edc_seatbelt_build_profile(const char **ro_paths, const char **rw_paths, const char **deny_paths,
                                 bool strict_read)
{
    struct sbuf b = {0};
    size_t nro = count_paths(ro_paths);
    size_t nrw = count_paths(rw_paths);

    struct entry *entries = calloc(nro + nrw + 1, sizeof(*entries));
    if (!entries)
        return NULL;

    size_t n = 0;
    for (size_t i = 0; i < nrw; i++)
    {
        char real[PATH_MAX];
        if (!realpath(rw_paths[i], real))
        {
            continue;
        }
        entries[n].path = strdup(real);
        entries[n].rw = true;
        entries[n].depth = strlen(real);
        n++;
    }
    for (size_t i = 0; i < nro; i++)
    {
        char real[PATH_MAX];
        if (!realpath(ro_paths[i], real))
        {
            continue;
        }
        entries[n].path = strdup(real);
        entries[n].rw = false;
        entries[n].depth = strlen(real);
        n++;
    }
    qsort(entries, n, sizeof(*entries), entry_cmp);

    sbuf_adds(&b, "(version 1)\n(deny default)\n");
    emit_capabilities(&b);

    if (!strict_read)
    {
        sbuf_adds(&b, "(allow file-read*)\n");
    }
    else
        emit_read_baseline(&b);

    for (size_t i = 0; i < n; i++)
    {
        struct entry *e = &entries[i];
        if (e->rw)
        {
            sbuf_adds(&b, strict_read ? "(allow file-read* file-write* " : "(allow file-write* ");
            sbuf_path(&b, "subpath", e->path);
            sbuf_adds(&b, ")\n");
        }
        else
        {
            if (strict_read)
            {
                sbuf_adds(&b, "(allow file-read* ");
                sbuf_path(&b, "subpath", e->path);
                sbuf_adds(&b, ")\n");
            }
            sbuf_adds(&b, "(deny file-write* ");
            sbuf_path(&b, "subpath", e->path);
            sbuf_adds(&b, ")\n");
        }
        free(e->path);
    }
    free(entries);

    for (size_t i = 0; deny_paths && deny_paths[i]; i++)
    {
        char real[PATH_MAX];
        if (!realpath(deny_paths[i], real))
        {
            log_warn("seatbelt: deny entry '%s' does not resolve -- it matches nothing, so what it "
                     "names is NOT masked",
                     deny_paths[i]);
            continue;
        }
        sbuf_adds(&b, "(deny file-read* file-write* ");
        sbuf_path(&b, "subpath", real);
        sbuf_adds(&b, ")\n");
    }

    if (b.oom)
    {
        free(b.p);
        return NULL;
    }
    if (!b.p)
        b.p = strdup("");
    return b.p;
}

bool edc_seatbelt_probe(const char *profile, char **err)
{
    if (err)
        *err = NULL;
    if (!profile)
        return false;

    pid_t pid = fork();
    if (pid < 0)
    {
        if (err)
            *err = strdup(strerror(errno));
        return false;
    }
    if (pid == 0)
    {
        char *e = NULL;
        if (!edc_seatbelt_apply(profile, &e))
            _exit(125);
        free(e);
        execl("/usr/bin/true", "true", (char *)NULL);
        _exit(127);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0)
    {
        if (errno != EINTR)
        {
            if (err)
                *err = strdup(strerror(errno));
            return false;
        }
    }

    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return true;

    char msg[256];
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (WIFSIGNALED(status))
        snprintf(msg, sizeof(msg), "profile cannot start a process (probe killed by signal %d)", WTERMSIG(status));
    else if (code == 125)
        snprintf(msg, sizeof(msg),
                 "sandbox_init refused the profile -- already inside a sandbox? Seatbelt profiles cannot be nested");
    else
        snprintf(msg, sizeof(msg), "profile cannot start a process (probe exited %d)", code);
    if (err)
        *err = strdup(msg);
    log_warn("seatbelt: %s", msg);
    return false;
}

#else /* !__APPLE__ */

char *edc_seatbelt_build_profile(const char **ro_paths, const char **rw_paths, const char **deny_paths,
                                 bool strict_read)
{
    (void)ro_paths;
    (void)rw_paths;
    (void)deny_paths;
    (void)strict_read;
    return NULL;
}

bool edc_seatbelt_apply(const char *profile, char **err)
{
    (void)profile;
    if (err)
        *err = NULL;
    return false;
}

bool edc_seatbelt_probe(const char *profile, char **err)
{
    (void)profile;
    if (err)
        *err = NULL;
    return false;
}

bool edc_seatbelt_available(void)
{
    return false;
}

#endif /* __APPLE__ */
