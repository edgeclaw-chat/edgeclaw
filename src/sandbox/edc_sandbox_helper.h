#ifndef EDC_SANDBOX_HELPER_H
#define EDC_SANDBOX_HELPER_H

#include "sds.h"
#include <stdbool.h>

struct edc_config;

sds edc_sandbox_helper_path(struct edc_config *conf);

bool edc_sandbox_helper_prepare(struct edc_config *conf, const char *cmd, sds *out_file, char ***out_args);

#endif
