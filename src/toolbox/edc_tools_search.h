#ifndef __BC_TOOLS_SEARCH_H__
#define __BC_TOOLS_SEARCH_H__

#include <stdint.h>
#include <stdbool.h>

struct edc_toolbox;
extern void edc_tools_search_register(struct edc_toolbox *tb);

extern bool edc_search_glob_match(const char *glob, const char *s);

#include "sds.h"
extern sds edc_search_run_blocking(const char *root, bool is_grep, const char *pattern, const char *glob,
                                   bool ignore_case, bool literal, int64_t limit);

#endif
