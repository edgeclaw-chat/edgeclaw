
#include "edc_sandbox_helper.h"

#include <stdlib.h>

sds edc_sandbox_helper_path(struct edc_config *conf)
{
    (void)conf;
    return NULL;
}

bool edc_sandbox_helper_prepare(struct edc_config *conf, const char *cmd, sds *out_file, char ***out_args)
{
    (void)conf;
    (void)cmd;
    (void)out_file;
    (void)out_args;
    return false;
}
