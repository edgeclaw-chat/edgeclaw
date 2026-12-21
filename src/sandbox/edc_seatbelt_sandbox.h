#ifndef __BC_SEATBELT_SANDBOX_H__
#define __BC_SEATBELT_SANDBOX_H__

#include <stdbool.h>

char *edc_seatbelt_build_profile(const char **ro_paths, const char **rw_paths, const char **deny_paths,
                                 bool strict_read);

bool edc_seatbelt_apply(const char *profile, char **err);

bool edc_seatbelt_probe(const char *profile, char **err);

bool edc_seatbelt_available(void);

#endif
