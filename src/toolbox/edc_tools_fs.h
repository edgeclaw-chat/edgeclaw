#ifndef __BC_TOOLS_FS_H__
#define __BC_TOOLS_FS_H__

#include "sds.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct edc_toolbox;
extern void edc_tools_fs_register(struct edc_toolbox *tb);

extern sds edc_fs_read_file_window(const char *p, size_t len, int64_t offset, int64_t limit);

extern sds edc_fs_strip_bom_for_tool(sds content, bool bom_is_metadata, bool *had_bom);

#endif
