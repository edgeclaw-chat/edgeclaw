#ifndef EDC_PATH_H
#define EDC_PATH_H

#include "sds.h"

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

static inline bool edc_path_is_absolute(const char *path)
{
    if (!path || !path[0])
        return false;
    if (path[0] == '/')
        return true;
#ifdef _WIN32
    if (path[0] == '\\')
        return true;
    const char drive = path[0];
    const bool is_letter = (drive >= 'A' && drive <= 'Z') || (drive >= 'a' && drive <= 'z');
    return is_letter && path[1] == ':' && (path[2] == '\\' || path[2] == '/');
#else
    return false;
#endif
}

static inline bool edc_path_is_sep(char c)
{
#ifdef _WIN32
    return c == '\\' || c == '/';
#else
    return c == '/';
#endif
}

static inline int edc_path_prefix_len(const char *path, const char *prefix)
{
    if (!path || !prefix)
        return -1;

    size_t len = strlen(prefix);
    while (len > 1 && edc_path_is_sep(prefix[len - 1]))
        len--;
    if (len == 0)
        return 0;

    for (size_t i = 0; i < len; i++)
    {
        const char a = path[i];
        if (a == '\0')
            return -1;
        if (edc_path_is_sep(a) && edc_path_is_sep(prefix[i]))
            continue;
#ifdef _WIN32
        const char lower_a = (a >= 'A' && a <= 'Z') ? (char)(a - 'A' + 'a') : a;
        char p = prefix[i];
        if (p >= 'A' && p <= 'Z')
            p = (char)(p - 'A' + 'a');
        if (lower_a != p)
            return -1;
#else
        if (a != prefix[i])
            return -1;
#endif
    }

    if (path[len] != '\0' && !edc_path_is_sep(path[len]))
        return -1;
    return (int)len;
}

static inline bool edc_path_is_within(const char *path, const char *prefix)
{
    return edc_path_prefix_len(path, prefix) >= 0;
}

sds edc_path_norm(const char *path);

sds edc_path_abs(const char *base, const char *path);

sds edc_path_display(const char *path);

bool edc_path_equal(const char *a, const char *b);

#endif /* EDC_PATH_H */
