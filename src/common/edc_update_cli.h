#ifndef __EDC_UPDATE_CLI_H__
#define __EDC_UPDATE_CLI_H__

#include <stdbool.h>

#ifdef __cplusplus
extern "C"
{
#endif

int edc_update_check_cli(bool allow_pre, const char *current_override);

#ifdef __cplusplus
}
#endif

#endif
