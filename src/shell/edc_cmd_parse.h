#ifndef __BC_CMD_PARSE_H__
#define __BC_CMD_PARSE_H__

#include "edc_msg_part.h"
#include "sds.h"
#include <stdbool.h>

#define EDC_TASK_DESC_MAX 30

struct edc_cmd_task_opts
{
    sds desc;
    sds input;
    bool bg;
    bool new_group;
    bool literal;
    sds *dep_ids;
    int dep_count;
    bool leave_foreground;
    sds unknown_option;
    const struct edc_msg_part *parts;
    int nparts;
};

size_t edc_cmd_shell_option_count(void);
const char *edc_cmd_shell_option_text(size_t index);
const char *edc_cmd_shell_option_brief(size_t index);

extern sds edc_cmd_unquote(const char *s, const char **end_out);

extern void edc_cmd_parse_task_opts(sds arg, struct edc_cmd_task_opts *opts);

extern void edc_cmd_task_opts_free(struct edc_cmd_task_opts *opts);

#endif
