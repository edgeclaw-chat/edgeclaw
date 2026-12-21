#ifndef EDC_FILE_UTILS_H
#define EDC_FILE_UTILS_H

#include "edc_error.h"
#include "sds.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>
#include <uv.h>

void edc_file_utils_init(uv_loop_t *loop);

sds edc_file_read(const char *path, EdcError **error);

sds edc_file_read_capped(const char *path, size_t max_bytes, size_t *out_size, EdcError **error);
bool edc_file_write(const char *path, const char *content, ssize_t len, EdcError **error);

sds edc_file_read_line_window(const char *path, int64_t offset, int64_t limit, size_t max_bytes,
                              int64_t *out_taken, int64_t *out_total, bool *out_line_cut, bool want_total,
                              bool *out_at_eof, EdcError **error);

struct edc_file_match
{
    uint64_t offset;
    int64_t line;
};

bool edc_file_scan_matches(const char *path, const char *needle, size_t needle_len, size_t max_matches,
                           struct edc_file_match **out, size_t *out_count, EdcError **error);

typedef bool (*edc_file_line_fn)(const char *line, size_t len, int64_t lineno, void *ctx);

bool edc_file_scan_lines(const char *path, edc_file_line_fn on_line, void *ctx, EdcError **error);

sds edc_file_read_range(const char *path, uint64_t offset, size_t cap, EdcError **error);

struct edc_file_span
{
    uint64_t offset;
    uint64_t len;
};

bool edc_file_replace_spans_atomic(const char *path, const struct edc_file_span *spans, size_t n,
                                   const char *replacement, size_t replacement_len, uint64_t prefix_skip,
                                   EdcError **error);

bool edc_file_is_utf8(const char *path, bool *out_valid, EdcError **error);

bool edc_file_restrict_owner(const char *path);

FILE *edc_file_fopen_safe(const char *path, const char *mode, const char *root);
bool edc_file_write_safe(const char *path, const char *content, ssize_t len, const char *root, EdcError **error);

bool edc_file_exists(const char *path);
bool edc_file_is_dir(const char *path);
bool edc_file_is_regular(const char *path);

bool edc_dir_create_with_parents(const char *path, int mode, EdcError **error);

typedef void (*edc_dir_entry_cb)(const char *name, int type, void *userdata);
bool edc_dir_foreach(const char *path, edc_dir_entry_cb cb, void *userdata, EdcError **error);

sds edc_path_join(const char *first, ...);
sds edc_path_dirname(const char *path);

sds edc_cwd(void);
sds edc_homedir(void);
sds edc_os_name(void);

#endif
