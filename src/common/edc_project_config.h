#ifndef __EDC_PROJECT_CONFIG_H__
#define __EDC_PROJECT_CONFIG_H__

#include "sds.h"

#include <stdbool.h>
#include <stddef.h>

enum
{
    EDC_PROJECT_EDGECLAW = 1u << 0,
    EDC_PROJECT_PI       = 1u << 1,
    EDC_PROJECT_OPENCODE = 1u << 2,
    EDC_PROJECT_CLAUDE   = 1u << 3,
};

unsigned edc_project_config_detect(const char *workdir, char *warn, size_t warn_cap);

const char *edc_project_tool_name(unsigned bit);

struct edc_project_server
{
    unsigned tool_bit;
    sds key;
    sds name; /* "everything" */
};

struct edc_project_server_list
{
    struct edc_project_server *items;
    int count;
};

void edc_project_server_list_free(struct edc_project_server_list *list);

char *edc_project_decision_json(const struct edc_project_server_list *discovered,
                                const char *const *selected, char *buf, size_t cap);

int edc_project_decision_parse(const struct edc_project_server_list *discovered, const char *json,
                               bool *checked);

#endif
