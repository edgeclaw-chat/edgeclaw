#ifndef EDC_LLM_ERROR_KIND_H
#define EDC_LLM_ERROR_KIND_H

typedef enum
{
    EDC_LLM_ERR_OTHER = 0,
    EDC_LLM_ERR_CONTEXT_OVERFLOW,
    EDC_LLM_ERR_RATE_LIMIT,
    EDC_LLM_ERR_AUTH,
    EDC_LLM_ERR_TRANSPORT,
} edc_llm_error_kind;

edc_llm_error_kind edc_llm_error_classify(int http_status, const char *message);

const char *edc_llm_error_kind_name(edc_llm_error_kind kind);

#endif
