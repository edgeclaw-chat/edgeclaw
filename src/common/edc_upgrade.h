#ifndef __EDC_UPGRADE_H__
#define __EDC_UPGRADE_H__

#include <stdbool.h>

#include "sds.h"

typedef enum
{
    EDC_UPGRADE_METHOD_UNKNOWN = 0,

    EDC_UPGRADE_METHOD_INSTALLER,
} edc_upgrade_method;

const char *edc_upgrade_method_name(edc_upgrade_method m);

sds edc_platform_exe_path(void);

edc_upgrade_method edc_upgrade_detect(const char *exe_path, const char *home);

edc_upgrade_method edc_upgrade_detect_resolved(const char *exe_path, const char *home);

sds *edc_upgrade_argv(edc_upgrade_method method, const char *script_path, const char *tag, const char *dir);

void edc_upgrade_argv_free(sds *argv);

const char *edc_upgrade_unavailable_reason(edc_upgrade_method method);

sds edc_upgrade_manual_hint(const char *tag);

bool edc_upgrade_supported(void);

const char *edc_upgrade_installer_filename(void);

sds edc_upgrade_stage_script(const char *body);

void edc_upgrade_discard_script(const char *path);

sds *edc_upgrade_child_env(void);

void edc_upgrade_env_free(sds *env);

bool edc_upgrade_env_is_private(const char *entry);

#endif
