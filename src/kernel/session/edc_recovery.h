#ifndef EDC_RECOVERY_H
#define EDC_RECOVERY_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

typedef enum
{
    EDC_RECOVERY_NONE = 0,
    EDC_RECOVERY_DB,
    EDC_RECOVERY_CONFIG,
    EDC_RECOVERY_KEY
} edc_recovery_kind;

struct edc_recovery_plan
{
    edc_recovery_kind kind;

    char *real_home;
    char *real_db;

    char *scratch_home;
    char *evidence_dir;

    char *reason;
};

char *edc_recovery_app_home(void);

edc_recovery_kind edc_recovery_detect(const char *app_home, char **out_reason);

edc_recovery_kind edc_recovery_classify_config(const char *app_home, char **out_reason);

edc_recovery_kind edc_recovery_classify_startup_failure(const char *app_home, char **out_reason);

bool edc_recovery_prepare(const char *app_home, edc_recovery_kind kind,
                          const char *reason, struct edc_recovery_plan *plan, char **out_error);

char *edc_recovery_guidance(const struct edc_recovery_plan *plan);

void edc_recovery_plan_free(struct edc_recovery_plan *plan);

bool edc_recovery_confirm(edc_recovery_kind kind, const char *reason);

#ifdef __cplusplus
}
#endif

#endif
