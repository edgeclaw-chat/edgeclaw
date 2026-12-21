#ifndef EDC_SHELL_ENV_H
#define EDC_SHELL_ENV_H

#include <stdbool.h>

bool edc_shell_env_name_allowed(const char *name);

char **edc_shell_env_build(void);

void edc_shell_env_free(char **envp);

#endif
