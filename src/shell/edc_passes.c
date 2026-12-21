#include "edc_passes.h"

#include <stddef.h>

typedef bool (*edc_pass_fn)(const struct edc_pass_ctx *ctx, edc_ast *ast, sds *out_error);

static const edc_pass_fn k_passes[] = {
    edc_pass_mentions,
};

bool edc_passes_run(const struct edc_pass_ctx *ctx, edc_ast *ast, sds *out_error)
{
    if (out_error)
        *out_error = NULL;
    if (!ast)
        return true;

    const size_t n = sizeof(k_passes) / sizeof(k_passes[0]);
    for (size_t i = 0; i < n; i++)
    {
        if (!k_passes[i])
            continue;
        if (!k_passes[i](ctx, ast, out_error))
            return false;
    }
    return true;
}
