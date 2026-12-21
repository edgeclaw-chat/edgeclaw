#ifndef __BC_TOKEN_ESTIMATE_H__
#define __BC_TOKEN_ESTIMATE_H__

#include <stdint.h>
#include <cJSON.h>
#include <stddef.h>

extern int64_t edc_token_estimate_text(const char *s);

extern int64_t edc_token_estimate_msg(const cJSON *msg);

extern int64_t edc_token_estimate_msgs(const cJSON *arr, size_t from, size_t to);

#endif
