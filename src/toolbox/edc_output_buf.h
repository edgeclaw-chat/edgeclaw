#ifndef __EDC_OUTPUT_BUF_H__
#define __EDC_OUTPUT_BUF_H__

#include "sds.h"
#include <stdbool.h>
#include <stddef.h>

struct edc_output_buf
{
    sds data;
    size_t total;
    size_t cap;
    bool truncated;
};

extern void edc_output_buf_init(struct edc_output_buf *b, size_t cap);

extern void edc_output_buf_append(struct edc_output_buf *b, const char *p, size_t n);

extern bool edc_output_buf_over(const struct edc_output_buf *b, size_t hard_max);

extern void edc_output_buf_truncation_note(const struct edc_output_buf *b, char *out, size_t out_cap);

extern void edc_output_buf_free(struct edc_output_buf *b);

extern void edc_output_buf_size_str(size_t n, char *buf, size_t buf_cap);

#endif
