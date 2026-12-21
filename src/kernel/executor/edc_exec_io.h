#ifndef __EDC_EXEC_IO_H__
#define __EDC_EXEC_IO_H__

#include "edc_config.h"
#include "edc_error.h"
#include "sds.h"
#include "utarray.h"
#include <stdint.h>
#include <cJSON.h>

struct edc_task;

typedef enum
{
    BC_LLM_FINISH_REASON_STOP,
    BC_LLM_FINISH_REASON_TOOL_CALL,
    BC_LLM_FINISH_REASON_LENGTH,
    BC_LLM_FINISH_REASON_SENSITIVE,
    BC_LLM_FINISH_REASON_NETWORK_ERROR,
    BC_LLM_FINISH_REASON_CONTEXT_EXCEEDED,
    BC_LLM_FINISH_REASON_UNKNOWN,
} edc_llm_actor_finish_reason_t;

typedef enum
{
    BC_LLM_CHAT_ROLE_USER,
    BC_LLM_CHAT_ROLE_ASSISTANT,
    BC_LLM_CHAT_ROLE_SYSTEM,
} edc_llm_actor_role_t;

typedef enum
{
    BC_LLM_TOOL_CALL_TYPE_FUNCTION,
} edc_llm_actor_tool_call_type_t;

struct edc_llm_chat_tool_call
{
    sds id;
    edc_llm_actor_tool_call_type_t type;
    size_t index;
    struct
    {
        sds name;
        cJSON *arguments;
    } function;
};

struct edc_llm_usage
{
    int64_t prompt_tokens;
    int64_t completion_tokens;
    int64_t total_tokens;
    int64_t cached_tokens;
};

struct edc_llm_actor_resp
{
    edc_llm_actor_finish_reason_t reason;
    size_t index;
    sds content;
    sds reasoning_content;
    edc_llm_actor_role_t role;

    UT_array *tool_calls;
    cJSON *msg;
    EdcError *error;

    int http_status;

    struct edc_llm_usage usage;
};

struct edc_toolbox_actor_req
{
    sds name;
    cJSON *args;
    sds call_id;
    edc_channel_type call_from_type;
    struct edc_task *task;
    sds result;
    struct edc_toolbox_actor_req *next;
};

struct edc_toolbox_emit_msg
{
    sds header;
    sds content;
    edc_render_pref_t render_pref;
    sds highlight_lang;
};

#endif
