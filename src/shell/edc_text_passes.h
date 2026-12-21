#ifndef __EDC_TEXT_PASSES_H__
#define __EDC_TEXT_PASSES_H__
#include "edc_payload.h"

#include <stdbool.h>

#ifdef __cplusplus
extern "C"
{
#endif

char *edc_text_passes_run(const char *raw, const struct edc_payload *payload);

char *edc_pass_paste(const char *text, const struct edc_payload *payload);

#ifdef __cplusplus
}
#endif

#endif
