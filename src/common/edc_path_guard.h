#ifndef EDC_PATH_GUARD_H
#define EDC_PATH_GUARD_H

#include "edc_error.h"
#include "sds.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

struct edc_path_rules
{
    const char *base;
    const char *root;
    bool writable;
    bool refuse_symlink;
    bool refuse_hardlink;
    char *const *deny_paths;
};

sds edc_path_guard_resolve(const struct edc_path_rules *rules, const char *path, EdcError **error);

sds edc_path_guard_read(const struct edc_path_rules *rules, const char *path, size_t max_bytes, EdcError **error);

#endif
