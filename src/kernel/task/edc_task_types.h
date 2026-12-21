#ifndef __EDC_TASK_TYPES_H__
#define __EDC_TASK_TYPES_H__

typedef enum
{
    TASK_DEP_JOIN,
    TASK_DEP_SEQUENCE,
    TASK_DEP_BARRIER,
    TASK_DEP_UNLESS,
    TASK_DEP_FOLD_HOLD,
} edc_task_dep_type;

typedef enum
{
    EDC_END_NONE = 0,
    EDC_END_INTERRUPTED,
    EDC_END_STOPPED,
    EDC_END_FAILED,
    EDC_END_BLOCKED,
    EDC_END_SKIPPED,
} edc_task_end;

typedef enum
{
    EDC_FAIL_NONE = 0,
    EDC_FAIL_AUTH,
    EDC_FAIL_CONTEXT_OVERFLOW,
    EDC_FAIL_RATE_LIMIT,
    EDC_FAIL_TRANSPORT,
    EDC_FAIL_OTHER,
} edc_task_fail;

extern const char *edc_task_dep_type_name(edc_task_dep_type type);
extern edc_task_dep_type edc_task_classify_dep_type(const char *name);
extern const char *edc_task_fail_name(edc_task_fail fail);
extern edc_task_fail edc_task_classify_fail(const char *name);

#endif
