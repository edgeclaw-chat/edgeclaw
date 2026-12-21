#ifndef EDC_EXECUTOR_H
#define EDC_EXECUTOR_H

#include "edc_config.h"
#include "edc_task.h"
#include "sds.h"
#include "cJSON.h"
#include <stdbool.h>
#include <stdint.h>

struct edc_executor;

typedef enum
{
    EDC_EVENT_START,
    EDC_EVENT_EXEC_DONE,
    EDC_EVENT_TOOL_STARTED,
    EDC_EVENT_TOOL_DONE,
    EDC_EVENT_SIGNAL,
} edc_event_kind;

typedef enum
{
    EDC_REASON_STOP = 0,
    EDC_REASON_TOOL_CALL,
    EDC_REASON_OTHER,
    EDC_REASON_LENGTH,
    EDC_REASON_CONTEXT_EXCEEDED,
} edc_reason;

struct edc_tool_call
{
    const char *id;
    const char *name;
    cJSON *args;
};

struct edc_event_exec
{
    bool failed;
    const char *error_message;
    int http_status;
    edc_reason reason;
    sds content;
    cJSON *msg;
    void *tool_calls_raw;
    const struct edc_tool_call *calls;
    int n_calls;
    int prompt_tokens;
    int completion_tokens;
    int total_tokens;
    int cached_tokens;
};

struct edc_event_tool_done
{
    const char *call_id;
    const char *name;
    sds result;
    bool has_next;
};

struct edc_event_signal
{
    edc_task_signal sig;
};

struct edc_event
{
    edc_event_kind kind;
    const char *request_id;
    union
    {
        struct edc_event_exec exec;
        const char *call_id;
        struct edc_event_tool_done tool_done;
        struct edc_event_signal signal;
    } as;
};

typedef enum
{
    EDC_STEP_BLOCKED,
    EDC_STEP_DONE,
    EDC_STEP_ERROR,
} edc_step_outcome;

struct edc_advance_result
{
    edc_step_outcome outcome;

    bool changed;

    bool settled;

    const char *notice;

    char warning[256];
};

struct edc_executor_ops
{
    bool (*send_llm)(void *ctx, struct edc_task *task, void *request_id);

    void (*dispatch_tools)(void *ctx, struct edc_task *task, void *tool_calls, void *request_id);

    int (*redispatch_tools)(void *ctx, struct edc_task *task, void *request_id);
};

struct edc_advance_result edc_executor_advance_llm_resp(struct edc_executor *ex, struct edc_task *task,                                                       void *request_id, void *resp);

struct edc_advance_result edc_executor_advance_tool_resp(struct edc_executor *ex, struct edc_task *task,
                                                         void *request_id, void *req);

struct edc_tool_emit_view
{
    const char *header;
    const char *content;
    edc_render_pref_t render_pref;
    const char *highlight_lang;
};
bool edc_executor_view_tool_emit(void *emit_msg, struct edc_tool_emit_view *out);

struct edc_executor
{
    const struct edc_executor_ops *ops;
    void *ctx;
    const struct edc_config *config;
};

void edc_executor_init(struct edc_executor *ex, const struct edc_executor_ops *ops, void *ctx,
                       const struct edc_config *config);

struct edc_advance_result edc_executor_advance(struct edc_executor *ex, struct edc_task *task, struct edc_event *ev);

#endif
