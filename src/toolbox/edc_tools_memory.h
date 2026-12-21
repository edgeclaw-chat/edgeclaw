#ifndef __BC_TOOLS_MEMORY_H__
#define __BC_TOOLS_MEMORY_H__

#include <cJSON.h>
#include "sds.h"

struct edc_toolbox;

extern void edc_tools_memory_register(struct edc_toolbox *tb);

extern sds edc_tools_memory_call_header(const char *name, cJSON *args);

#endif
