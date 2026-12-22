#include "sds.h"
#ifndef __BC_TOOLS_H__
#define __BC_TOOLS_H__

#include "cJSON.h"
#include "edc_error.h"
#include "edc_param_types.h"
#include "uthash.h"
#include "utlist_fix.h"
#include <stdbool.h>
#include <stdint.h>

typedef void (*EdcDestroyNotify)(void *data);

#define EDC_TOOL_SCOPE_NORMAL (1u << 0)
#define EDC_TOOL_SCOPE_MEMORY (1u << 1)

#define EDC_TOOL_EXPOSURE_DIRECT 0
#define EDC_TOOL_EXPOSURE_DEFERRED 1

struct edc_tool_param
{
    sds name;
    struct edc_param_type *type;
    bool required;
    struct edc_tool_param *next;
};

extern struct edc_tool_param *edc_tool_param_new(char *name, struct edc_param_type *type, bool required);
extern void edc_tool_param_free(struct edc_tool_param *param);

struct edc_toolbox;
struct edc_tool;
struct edc_toolbox_call_ctx;
typedef void (*edc_tool_exec_async_fn)(struct edc_toolbox_call_ctx *ctx, struct edc_tool *, cJSON *,
                                       void (*callback)(struct edc_toolbox_call_ctx *ctx, sds, EdcError *));

typedef void (*edc_tool_abort_fn)(struct edc_toolbox_call_ctx *ctx);

struct edc_tool
{
    sds name;
    sds desc;
    sds snippet;
    sds guidelines;
    cJSON *raw_schema;
    uint32_t scope;
    sds owner;
    uint8_t exposure;
    bool searchable; /* indexed by tool_search (deferred discovery catalog) */
    struct edc_tool_param *params;
    void *priv;

    edc_tool_exec_async_fn exec;
    edc_tool_abort_fn abort;
    bool keep_full_output;
    EdcDestroyNotify priv_free_fn;
    UT_hash_handle hh;
};

extern struct edc_tool *edc_tool_new(const char *name, const char *desc, struct edc_tool_param *params,
                                     edc_tool_exec_async_fn exec);
extern void edc_tool_free(struct edc_tool *tool);
extern void edc_tool_set_snippet(struct edc_tool *tool, const char *snippet);
extern void edc_tool_set_guidelines(struct edc_tool *tool, const char *lines);
extern void edc_tool_set_raw_schema(struct edc_tool *tool, cJSON *schema);
extern void edc_tool_set_scope(struct edc_tool *tool, uint32_t scope);
extern void edc_tool_set_exposure(struct edc_tool *tool, uint8_t exposure);
extern void edc_tool_set_searchable(struct edc_tool *tool, bool searchable);
extern void edc_tool_set_owner(struct edc_tool *tool, const char *owner);
extern void edc_tool_set_abort(struct edc_tool *tool, edc_tool_abort_fn abort);
extern void edc_tool_set_keep_full_output(struct edc_tool *tool, bool keep);
extern struct edc_tool *edc_tool_new_v(const char *name, const char *desc, struct edc_tool_param **params,
                                       edc_tool_exec_async_fn exec);

extern sds edc_fs_unified_diff(const char *path, const char *old_text, const char *new_text,
                               int64_t first_line);
#endif
