#include "edc_regex.h"

#define EDC_REGEX_OPTIONS (PCRE2_UTF | PCRE2_UCP)

bool edc_regex_compile(struct edc_regex *re, const char *pattern, size_t length,
                       bool ignore_case, int *out_error, PCRE2_SIZE *out_offset)
{
    re->code = NULL;
    re->match_data = NULL;

    uint32_t options = EDC_REGEX_OPTIONS | (ignore_case ? PCRE2_CASELESS : 0);
    int err = 0;
    PCRE2_SIZE off = 0;
    pcre2_code *code = pcre2_compile((PCRE2_SPTR)pattern, (PCRE2_SIZE)length,
                                     options, &err, &off, NULL);
    if (!code)
    {
        if (out_error)
            *out_error = err;
        if (out_offset)
            *out_offset = off;
        return false;
    }

    pcre2_match_data *md = pcre2_match_data_create_from_pattern(code, NULL);
    if (!md)
    {
        pcre2_code_free(code);
        if (out_error)
            *out_error = PCRE2_ERROR_NOMEMORY;
        if (out_offset)
            *out_offset = 0;
        return false;
    }

    re->code = code;
    re->match_data = md;
    return true;
}

bool edc_regex_match(const struct edc_regex *re, const char *text, size_t length)
{
    return pcre2_match(re->code, (PCRE2_SPTR)text, (PCRE2_SIZE)length, 0, 0,
                       re->match_data, NULL) >= 0;
}

void edc_regex_free(struct edc_regex *re)
{
    if (re->match_data)
        pcre2_match_data_free(re->match_data);
    if (re->code)
        pcre2_code_free(re->code);
    re->code = NULL;
    re->match_data = NULL;
}
