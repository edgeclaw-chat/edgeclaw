#ifndef __EDC_PROMPTS_H__
#define __EDC_PROMPTS_H__

#include "sds.h"
#include "utarray.h"
#include <stdbool.h>

struct edc_config;

struct edc_prompt
{
    sds name;
    sds description;
    sds argument_hint;
    sds body;
    sds source;
    sds *shadowed;
};

void edc_prompt_free(struct edc_prompt *prompt);

struct edc_prompt *edc_prompt_load(const char *dir, const char *name, const struct edc_config *conf);

UT_array *edc_prompts_list(const char *dir, const struct edc_config *conf);

struct edc_prompt *edc_prompt_load_roots(const UT_array *roots, const char *name, const struct edc_config *conf);
UT_array *edc_prompts_list_roots(const UT_array *roots, const struct edc_config *conf);

void edc_prompt_args_free(sds *args, int count);

sds edc_prompt_expand(const struct edc_prompt *prompt, sds *args, int argc);

#endif
