#ifndef EDC_REGEX_H
#define EDC_REGEX_H

#include <stdbool.h>
#include <stddef.h>

#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

struct edc_regex
{
    pcre2_code *code;
    pcre2_match_data *match_data;
};

bool edc_regex_compile(struct edc_regex *re, const char *pattern, size_t length,
                       bool ignore_case, int *out_error, PCRE2_SIZE *out_offset);

bool edc_regex_match(const struct edc_regex *re, const char *text, size_t length);

void edc_regex_free(struct edc_regex *re);

#endif /* EDC_REGEX_H */
