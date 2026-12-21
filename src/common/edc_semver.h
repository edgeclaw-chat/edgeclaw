#ifndef __EDC_SEMVER_H__
#define __EDC_SEMVER_H__

#include <stdbool.h>

bool edc_semver_is_newer(const char *candidate, const char *current);

bool edc_semver_is_valid(const char *version);

#endif
