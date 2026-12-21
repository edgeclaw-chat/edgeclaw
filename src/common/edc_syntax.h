#ifndef EDC_SYNTAX_H
#define EDC_SYNTAX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    EDC_SYNTAX_COMMENT = 0,
    EDC_SYNTAX_KEYWORD,
    EDC_SYNTAX_STRING,
    EDC_SYNTAX_NUMBER,
    EDC_SYNTAX_FUNCTION,
    EDC_SYNTAX_VARIABLE,
    EDC_SYNTAX_TYPE,
    EDC_SYNTAX_OPERATOR,
    EDC_SYNTAX_CONSTANT,
    EDC_SYNTAX_PUNCTUATION,
    EDC_SYNTAX_DIFF_PLUS,
    EDC_SYNTAX_DIFF_MINUS,
    EDC_SYNTAX_COUNT,
} edc_syntax_group;

typedef struct {
    uint32_t start_byte;
    uint32_t end_byte;
    edc_syntax_group group;
} edc_syntax_span;

typedef struct {
    edc_syntax_span *spans;
    size_t count;
    size_t cap;
} edc_syntax_result;

bool edc_syntax_available(const char *lang);

int edc_syntax_highlight(const char *code, size_t len, const char *lang,
                          edc_syntax_result *out);

void edc_syntax_result_free(edc_syntax_result *out);

const char *edc_syntax_group_name(edc_syntax_group group);

#ifdef __cplusplus
}
#endif

#endif /* EDC_SYNTAX_H */
