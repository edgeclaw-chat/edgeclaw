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

/* The current topic is baked into the group-memory body as a marked section, so it rides the
 * stable (fold-time) cache prefix instead of the per-request title hint. section() renders it,
 * strip_section() removes any prior copy (idempotent refresh), and bake_into_memory() writes the
 * current title into the group's persisted memory body. Rename does NOT call bake -- the tool
 * call's own result carries the new title in history; bake runs on first title and on fold. */
extern sds edc_group_title_section(const char *title);
extern sds edc_group_title_strip_section(const char *body);
extern bool edc_group_title_bake_into_memory(struct edc_task_group *group);

#endif
