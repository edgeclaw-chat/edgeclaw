#ifndef EDC_VERSION_H
#define EDC_VERSION_H

#include <stddef.h>
#include <stdio.h>

#include "edc_version_gen.h"

#ifdef __cplusplus
extern "C"
{
#endif

const char *edc_version(void);

const char *edc_version_commit(void);

const char *edc_version_build_time(void);

int edc_version_banner(char *buf, size_t cap);

const char *edc_platform(void);

void edc_version_print(int schema_version, FILE *out);

void edc_usage_print(const char *program, FILE *out);

#ifdef __cplusplus
}
#endif

#endif
