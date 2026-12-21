#include "sds.h"
#ifndef __BC_TOOLSET_H__
#define __BC_TOOLSET_H__

#include "cJSON.h"
#include "edc_tools.h"
#include <stdbool.h>

struct edc_toolbox;
struct edc_task_group;

extern cJSON *edc_toolset_initial(struct edc_toolbox *tb, uint32_t scope);

extern cJSON *edc_toolset_replay(cJSON *initial, cJSON *history, bool *has_non_additive);

extern cJSON *edc_toolset_resolve(struct edc_toolbox *tb, cJSON *history, uint32_t scope);

extern sds edc_toolset_render_prompt(struct edc_toolbox *tb, uint32_t scope, cJSON *decl);

extern bool edc_toolset_note_change(struct edc_toolbox *tb, struct edc_task_group *group, cJSON *added_schemas,
                                    const char **removed_names, size_t n_removed, const char *reason);

#endif
