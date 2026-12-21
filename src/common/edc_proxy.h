#ifndef __BC_EDC_PROXY_H__
#define __BC_EDC_PROXY_H__

#include "sds.h"

#include <stdbool.h>

struct edc_proxy
{
    sds host;
    int port;
    sds auth;
};

bool edc_proxy_resolve(const char *target_host, struct edc_proxy *out, const char **why);

void edc_proxy_clear(struct edc_proxy *p);

#endif
