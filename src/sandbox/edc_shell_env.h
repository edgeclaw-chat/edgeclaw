#ifndef __EDC_SHELL_ENV_H__
#define __EDC_SHELL_ENV_H__

#include "sds.h"
#include <stdbool.h>

bool edc_shell_env_name_allowed(const char *name);
void edc_shell_env_set_extra(char **extra);
char **edc_shell_env_build(void);
void edc_shell_env_free(char **envp);

#endif
