#include "edc_file_index.h"
#include "edc_compat.h"
#include "edc_path.h"

#include "edc_file_utils.h"
#include "sds.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <uv.h>

#define EDC_FILES_MAX_RESULTS 20

static const char *const kSkipDirs[] = {
    ".git",      ".hg",        ".svn",         "node_modules", "build",     "bazel-out",
    "bazel-bin", "bazel-testlogs", "__pycache__", ".cache",      ".venv",     "venv",
    "target",    ".idea",      ".vscode",      "dist",         ".next",     ".gradle",
};

struct hit
{
    sds path; /* absolute */
    bool dir;
};

struct list_ctx
{
    const char *dir;
    const char *prefix;
    size_t plen;
    struct hit *hits;
    size_t n;
};

static bool skip_dir(const char *name)
{
    for (size_t i = 0; i < sizeof(kSkipDirs) / sizeof(kSkipDirs[0]); i++)
        if (strcmp(name, kSkipDirs[i]) == 0)
            return true;
    return false;
}

static bool prefix_ci(const char *name, const char *prefix, size_t plen)
{
    for (size_t i = 0; i < plen; i++)
    {
        if (!name[i] || tolower((unsigned char)name[i]) != tolower((unsigned char)prefix[i]))
            return false;
    }
    return true;
}

static void list_cb(const char *name, int type, void *ud)
{
    struct list_ctx *c = ud;
    if (c->n >= EDC_FILES_MAX_RESULTS)
        return;
    if (!prefix_ci(name, c->prefix, c->plen))
        return;

    bool dir = (type == UV_DIRENT_DIR);
    if (type == UV_DIRENT_UNKNOWN)
    {
        sds probe = sdscatprintf(sdsempty(), "%s%s", c->dir, name);
        struct stat st;
        dir = (stat(probe, &st) == 0) && S_ISDIR(st.st_mode);
        sdsfree(probe);
    }
    if (c->plen == 0 && dir && skip_dir(name))
        return;

    c->hits = realloc(c->hits, sizeof(*c->hits) * (c->n + 1));
    c->hits[c->n].path = sdscatprintf(sdsempty(), "%s%s", c->dir, name);
    c->hits[c->n].dir = dir;
    c->n++;
}

static int hit_cmp(const void *a, const void *b)
{
    const struct hit *ha = a, *hb = b;
    if (ha->dir != hb->dir)
        return ha->dir ? -1 : 1;
    return strcmp(ha->path, hb->path);
}

void edc_file_index_reset(void)
{
}

size_t edc_file_index_query(const char *root, const char *query, char *buf, size_t cap)
{
    if (buf && cap > 0)
        buf[0] = '\0';
    if (!buf || cap == 0)
        return 0;

    const char *q = query ? query : "";

    sds expanded = NULL;
    bool absolute = false;
    if (q[0] == '~')
    {
        sds home = edc_homedir();
        if (!home || !home[0])
        {
            if (home)
                sdsfree(home);
            return 0;
        }
        if (q[1] == '\0')
            expanded = home;
        else if (edc_path_is_sep(q[1]))
            expanded = sdscat(home, q + 1);
        else
        {
            sdsfree(home);
            return 0;
        }
        q = expanded;
        absolute = true;
    }
    else if (edc_path_is_absolute(q))
    {
        absolute = true;
    }

    const char *last = NULL;
    for (const char *c = q; *c; c++)
        if (edc_path_is_sep(*c))
            last = c;
    sds dir_part = last ? sdsnewlen(q, (size_t)(last - q) + 1) : sdsempty();
    sds prefix = sdsnew(last ? last + 1 : q);

    const char *base = (root && root[0]) ? root : NULL;
    sds dir_joined = NULL;
    if (absolute)
    {
        dir_joined = sdslen(dir_part) ? sdsdup(dir_part) : sdsnew("/");
    }
    else if (!base)
    {
        dir_joined = sdslen(dir_part) ? sdsdup(dir_part) : sdsnew(".");
    }
    else
    {
        dir_joined = sdslen(dir_part) ? edc_path_join(base, dir_part, NULL) : sdsnew(base);
    }

    char *dir_real = realpath(dir_joined, NULL);
    sdsfree(dir_joined);
    sdsfree(dir_part);
    if (!dir_real)
    {
        sdsfree(prefix);
        if (expanded)
            sdsfree(expanded);
        return 0;
    }

    const size_t dir_len = strlen(dir_real);
    const bool dir_ended = dir_len > 0 && edc_path_is_sep(dir_real[dir_len - 1]);
    sds dir_with_slash = sdscatprintf(sdsempty(), "%s%s", dir_real, dir_ended ? "" : "/");
    struct list_ctx ctx = {.dir = dir_with_slash, .prefix = prefix, .plen = sdslen(prefix)};

    EdcError *error = NULL;
    edc_dir_foreach(dir_real, list_cb, &ctx, &error);
    if (error)
        edc_error_free(error);

    if (ctx.n > 1)
        qsort(ctx.hits, ctx.n, sizeof(*ctx.hits), hit_cmp);

    char *base_real = (!absolute && base) ? realpath(base, NULL) : NULL;

    size_t used = 0, rows = 0;

    if (!absolute && base_real && sdslen(prefix) == 0 && q[0])
    {
        size_t qlen = strlen(q);
        const bool stepped_in = qlen > 0 && edc_path_is_sep(q[qlen - 1]);
        while (qlen > 1 && edc_path_is_sep(q[qlen - 1]))
            qlen--;
        const int inside_len = edc_path_prefix_len(dir_real, base_real);
        const bool inside = inside_len >= 0 && (size_t)inside_len < strlen(dir_real);
        if (stepped_in && inside)
        {
            const int need = snprintf(buf + used, cap - used, "%.*s\ts\n", (int)qlen, q);
            if (need > 0 && (size_t)need < cap - used)
            {
                used += (size_t)need;
                rows++;
            }
        }
    }
    free(dir_real);

    for (size_t i = 0; i < ctx.n && rows < EDC_FILES_MAX_RESULTS; i++)
    {
        const char *path = ctx.hits[i].path;
        if (!absolute && base_real)
        {
            const int cut = edc_path_prefix_len(path, base_real);
            if (cut >= 0 && (size_t)cut < strlen(path))
            {
                path += cut;
                if (edc_path_is_sep(*path))
                    path++;
            }
        }

        sds shown = edc_path_display(path);
        const int need = snprintf(buf + used, cap - used, "%s%s\t%c\n", shown ? shown : path,
                                  ctx.hits[i].dir ? "/" : "", ctx.hits[i].dir ? 'd' : 'f');
        if (shown)
            sdsfree(shown);
        if (need < 0 || (size_t)need >= cap - used)
            break;
        used += (size_t)need;
        rows++;
    }

    for (size_t i = 0; i < ctx.n; i++)
        sdsfree(ctx.hits[i].path);
    free(ctx.hits);
    sdsfree(dir_with_slash);
    sdsfree(prefix);
    if (base_real)
        free(base_real);
    if (expanded)
        sdsfree(expanded);
    return rows;
}
