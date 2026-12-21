#ifndef __BC_NS_SANDBOX_H__
#define __BC_NS_SANDBOX_H__

#include <stdbool.h>

bool edc_ns_sandbox_apply(const char **ro_paths, const char **rw_paths, const char **deny_paths, bool *enforced);

#endif
