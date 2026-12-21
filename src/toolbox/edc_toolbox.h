#include "sds.h"
#ifndef __BC_TOOLBOX_H__
#define __BC_TOOLBOX_H__

#include "edc_actor.h"
#include "edc_config.h"
#include "edc_exec_io.h"
#include "edc_error.h"
#include <cJSON.h>
#include <stdbool.h>

struct edc_tool;
struct edc_task;

struct edc_toolbox
{
    struct edc_tool *tools;
    struct edc_config *conf;
    cJSON *schemas;
    cJSON *memory_schemas;
    edc_actor_t *scheduler;
    edc_actor_t *channel_actor;
};

struct edc_toolbox_call_ctx
{
    struct edc_toolbox *tb;
    edc_channel_type call_from_type;
    void *request_id;
    struct edc_task
        *task;
    struct edc_tool *tool;
    void *priv;
};

extern struct edc_toolbox_call_ctx *edc_toolbox_call_ctx_new(struct edc_toolbox *tb, edc_channel_type channel_type,
                                                             void *request_id, struct edc_task *task, void *priv);
extern void edc_toolbox_call_ctx_free(struct edc_toolbox_call_ctx *);
extern void edc_toolbox_emit_msg_free(void *p);
extern struct edc_toolbox *edc_toolbox_new(struct edc_config *conf, edc_actor_t *scheduler, edc_actor_t *channel_actor);
extern void edc_toolbox_free(struct edc_toolbox *tb);

extern sds edc_toolbox_spill_output(struct edc_toolbox *tb, const char *tool_name, const char *session_id,
                                    const char *content, size_t len);

extern void edc_toolbox_register(struct edc_toolbox *tb, struct edc_tool *tool);
extern bool edc_toolbox_unregister(struct edc_toolbox *tb, const char *name);
extern struct edc_tool *edc_toolbox_find(struct edc_toolbox *tb, const char *name);
extern void edc_toolbox_register_defaults(struct edc_toolbox *tb);
extern cJSON *edc_tool_to_schema(const struct edc_tool *tool);

extern void edc_toolbox_exec(struct edc_toolbox_call_ctx *, const char *name, cJSON *args,
                             void (*callback)(struct edc_toolbox_call_ctx *, sds, EdcError *));

extern void edc_toolbox_emit_tool_message_plain(struct edc_toolbox_call_ctx *ctx, const char *header,
                                                const char *content);
extern void edc_toolbox_emit_tool_message_md(struct edc_toolbox_call_ctx *ctx, const char *header, const char *content);
extern void edc_toolbox_emit_tool_message_code(struct edc_toolbox_call_ctx *ctx, const char *header,
                                               const char *content, const char *highlight_lang);
#endif
