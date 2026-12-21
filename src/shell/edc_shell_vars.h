#ifndef __EDC_SHELL_VARS_H__
#define __EDC_SHELL_VARS_H__

#include "sds.h"
#include <stdbool.h>

typedef sds (*edc_shell_var_resolver_fn)(const char *name, void *user_data);

sds edc_shell_expand_vars(const char *input, edc_shell_var_resolver_fn resolver, void *user_data, sds *out_error);

#endif
