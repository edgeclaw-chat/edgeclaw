#ifndef __BC_FOLD_FILES_H__
#define __BC_FOLD_FILES_H__

#include "sds.h"
#include <stdint.h>
#include <cJSON.h>
#include <stddef.h>

#define EDC_FOLD_MAX_TRACKED_FILES 50

struct edc_fold_files
{
    char **modified;
    size_t modified_n;
    char **read;
    size_t read_n;
};

extern struct edc_fold_files *edc_fold_files_new(void);
extern struct edc_fold_files *edc_fold_files_dup(const struct edc_fold_files *f);
extern void edc_fold_files_free(struct edc_fold_files *f);
extern size_t edc_fold_files_count(const struct edc_fold_files *f);

extern size_t edc_fold_files_modified_count(const struct edc_fold_files *f);
extern size_t edc_fold_files_read_count(const struct edc_fold_files *f);
extern const char *edc_fold_files_modified_at(const struct edc_fold_files *f, size_t i);
extern const char *edc_fold_files_read_at(const struct edc_fold_files *f, size_t i);

extern void edc_fold_files_add_modified(struct edc_fold_files *f, const char *path);
extern void edc_fold_files_add_read(struct edc_fold_files *f, const char *path);

extern void edc_fold_files_merge(struct edc_fold_files *dst, const struct edc_fold_files *src);

extern sds edc_fold_files_body(const char *summary);

extern sds edc_fold_files_render(const char *body, const struct edc_fold_files *f);

extern int64_t edc_fold_files_token_estimate(const struct edc_fold_files *f);

extern cJSON *edc_fold_files_to_json(const struct edc_fold_files *f);
extern struct edc_fold_files *edc_fold_files_from_json(const cJSON *j);

#endif
