#ifndef __EDC_RESOURCES_H__
#define __EDC_RESOURCES_H__

#include "sds.h"
#include "utarray.h"
#include <stdbool.h>

struct edc_config;

struct edc_resource_dir
{
    sds path;
};

UT_array *edc_resource_dirs(const struct edc_config *conf, const char *workdir);
void edc_resource_dirs_free(UT_array *dirs);

#endif
