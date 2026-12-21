#include "edc_path_guard.h"

#include "edc_compat.h"
#include "edc_path.h"
#include "edc_file_utils.h"

#include <inttypes.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif

static int prefix_match_len(const char *resolved, char *const *paths)
{
    if (!paths || !resolved)
        return -1;

    int best = -1;
    for (int i = 0; paths[i]; i++)
    {
        char *entry = realpath(paths[i], NULL);
        if (!entry)
            continue;
        const int len = edc_path_prefix_len(resolved, entry);
        if (len > best)
            best = len;
        free(entry);
    }
    return best;
}

static bool denied(const struct edc_path_rules *rules, const char *resolved)
{
    if (!rules->deny_paths)
        return false;
    return prefix_match_len(resolved, rules->deny_paths) >= 0;
}

static bool within_root(const char *resolved, const char *root)
{
    if (!root || !root[0])
        return true;

    char *root_real = realpath(root, NULL);
    if (!root_real)
        return false;
    const bool ok = edc_path_is_within(resolved, root_real);
    free(root_real);
    return ok;
}

sds edc_path_guard_resolve(const struct edc_path_rules *rules, const char *path, EdcError **error)
{
    if (error)
        *error = NULL;
    if (!rules || !path || !path[0])
    {
        edc_error_set(error, EDC_ERR_INVAL, "empty path");
        return NULL;
    }

    sds joined = NULL;
    if (rules->base && rules->base[0] && !edc_path_is_absolute(path))
        joined = edc_path_join(rules->base, path, NULL);
    else
        joined = sdsnew(path);

    struct stat lst;
    if (rules->refuse_symlink && lstat(joined, &lst) == 0 && S_ISLNK(lst.st_mode))
    {
        edc_error_set(error, EDC_ERR_FAILED, "'%s' is a symlink; refusing to use it", path);
        sdsfree(joined);
        return NULL;
    }

    char *resolved = realpath(joined, NULL);
    if (!resolved && rules->writable)
    {
        sds parent = edc_path_dirname(joined);
        char *parent_real = realpath(parent, NULL);
        sdsfree(parent);
        if (parent_real)
        {
            const char *last_sep = NULL;
            for (const char *q = joined; *q; q++)
                if (edc_path_is_sep(*q))
                    last_sep = q;
            sds rebuilt = edc_path_join(parent_real, last_sep ? last_sep + 1 : joined, NULL);
            free(parent_real);
            resolved = strdup(rebuilt);
            sdsfree(rebuilt);
        }
    }
    if (!resolved)
    {
        edc_error_set(error, EDC_ERR_FAILED, "cannot resolve '%s': %s", path, strerror(errno));
        sdsfree(joined);
        return NULL;
    }
    sdsfree(joined);

    if (!within_root(resolved, rules->root))
    {
        edc_error_set(error, EDC_ERR_FAILED, "'%s' is outside %s", path, rules->root);
        free(resolved);
        return NULL;
    }

    if (rules->refuse_hardlink && stat(resolved, &lst) == 0 && S_ISREG(lst.st_mode) && lst.st_nlink > 1)
    {
        edc_error_set(error, EDC_ERR_FAILED,
                      "'%s' has %" PRIu64 " links (a hardlink to another file); refusing to use it", path,
                      (uint64_t)lst.st_nlink);
        free(resolved);
        return NULL;
    }

    if (denied(rules, resolved))
    {
        edc_error_set(error, EDC_ERR_FAILED, "'%s' is in a denied directory", path);
        free(resolved);
        return NULL;
    }

    sds out = sdsnew(resolved);
    free(resolved);
    return out;
}

sds edc_path_guard_read(const struct edc_path_rules *rules, const char *path, size_t max_bytes, EdcError **error)
{
    sds resolved = edc_path_guard_resolve(rules, path, error);
    if (!resolved)
        return NULL;

    int fd = open(resolved, O_RDONLY | O_NOFOLLOW);
    if (fd < 0)
    {
        edc_error_set(error, EDC_ERR_FAILED, "open '%s' failed: %s", resolved, strerror(errno));
        sdsfree(resolved);
        return NULL;
    }

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
    {
        edc_error_set(error, EDC_ERR_FAILED, "'%s' is not a regular file", resolved);
        close(fd);
        sdsfree(resolved);
        return NULL;
    }
    if (max_bytes > 0 && (size_t)st.st_size > max_bytes)
    {
        edc_error_set(error, EDC_ERR_FAILED, "'%s' is larger than %zu bytes", resolved, max_bytes);
        close(fd);
        sdsfree(resolved);
        return NULL;
    }

    sds out = sdsempty();
    char chunk[8192];
    ssize_t n;
    while ((n = read(fd, chunk, sizeof(chunk))) > 0)
    {
        if (max_bytes > 0 && sdslen(out) + (size_t)n > max_bytes)
        {
            edc_error_set(error, EDC_ERR_FAILED, "'%s' grew past %zu bytes", resolved, max_bytes);
            sdsfree(out);
            close(fd);
            sdsfree(resolved);
            return NULL;
        }
        out = sdscatlen(out, chunk, (size_t)n);
    }
    close(fd);
    sdsfree(resolved);
    return out;
}
