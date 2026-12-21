#ifndef __EDC_MENTION_H__
#define __EDC_MENTION_H__
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

size_t edc_mention_parse(const char *text, size_t at, char **out_token, bool *out_self_closed);

char *edc_mention_name(const char *text, size_t at);

bool edc_mention_is_trailing_punct(char c);

bool edc_mention_is_space(char c);

#ifdef __cplusplus
}
#endif

#endif
