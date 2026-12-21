#ifndef EDC_DATETIME_UTILS_H
#define EDC_DATETIME_UTILS_H

#include "sds.h"
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

sds edc_datetime_timestamp(void);

time_t edc_datetime_now(void);

int64_t edc_datetime_now_ms(void);

sds edc_datetime_format(time_t t);

sds edc_datetime_format_min(time_t t);

bool edc_datetime_parse(const char *s, time_t *out);

#endif
