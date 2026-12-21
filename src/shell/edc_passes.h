#ifndef __EDC_PASSES_H__
#define __EDC_PASSES_H__
#include "edc_ast.h"
#include "sds.h"
#include <stdbool.h>

struct edc_config;
struct edc_scheduler;
struct edc_session_manager;

struct edc_pass_ctx
{
    struct edc_config *conf;
    struct edc_session_manager *sm;
    struct edc_scheduler *sched;
    const char *workdir;
};

bool edc_passes_run(const struct edc_pass_ctx *ctx, edc_ast *ast, sds *out_error);

bool edc_pass_mentions(const struct edc_pass_ctx *ctx, edc_ast *ast, sds *out_error);

#endif
