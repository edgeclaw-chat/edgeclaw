#ifndef EDC_FILE_INDEX_H
#define EDC_FILE_INDEX_H

#include <stddef.h>

size_t edc_file_index_query(const char *root, const char *query, char *buf, size_t cap);

void edc_file_index_reset(void);

#endif
