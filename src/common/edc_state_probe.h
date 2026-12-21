#ifndef EDC_STATE_PROBE_H
#define EDC_STATE_PROBE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

void edc_state_probe_init(void);

bool edc_state_probe_enabled(void);

void edc_state_probe_save(uint64_t dur_ns, size_t doc_bytes, int64_t io_bytes, int64_t rows,
                          int64_t n_tasks, int64_t n_msgs, bool ok, const char *session_id,
                          const char *tag);

void edc_state_probe_load(uint64_t dur_ns, int64_t rows, bool ok, int64_t n_tasks, int64_t n_msgs,
                          const char *session_id, const char *tag);

void edc_state_probe_summary(void);

uint64_t edc_state_probe_now_ns(void);

#ifdef __cplusplus
}
#endif

#endif
