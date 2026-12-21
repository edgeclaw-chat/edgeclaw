#ifndef __EDC_HTTPS_CLIENT_INTERNAL_H__
#define __EDC_HTTPS_CLIENT_INTERNAL_H__

#include <stdbool.h>

#include "sds.h"

bool edc_https_status_is_redirect(int status);

typedef enum
{
    EDC_HTTPS_REDIRECT_NONE = 0,
    EDC_HTTPS_REDIRECT_FOLLOW,
    EDC_HTTPS_REDIRECT_FAIL
} edc_https_redirect_action;

edc_https_redirect_action edc_https_redirect_decide(int status, bool has_location, int redirects_left);

sds edc_https_resolve_redirect(const char *base_url, const char *location);

#endif
