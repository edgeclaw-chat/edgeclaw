#ifndef __BC_GROUP_TITLE_H__
#define __BC_GROUP_TITLE_H__

#include "sds.h"
#include <stdbool.h>

struct edc_task_group;
struct edc_toolbox_call_ctx;
struct cJSON;

#define EDC_GROUP_TITLE_MAX_CHARS 48

#define EDC_GROUP_TITLE_COOLDOWN_SECS 30

extern sds edc_group_title_sanitize(const char *raw);

extern bool edc_group_title_set(struct edc_task_group *group, const char *raw);

extern void edc_group_title_inject(struct edc_task_group *group, struct cJSON *msgs);

#endif
