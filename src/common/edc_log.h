#ifndef BC_LOG_H
#define BC_LOG_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif
void edc_log_init(void);
void edc_log_close(void);

/* Enable verbose file logging (DEBUG level) before or after edc_log_init(). Intended for the
 * --debug CLI flag: it makes the LLM actor dump full request/response bodies to the log. Set it
 * before edc_log_init() so the file callback is registered at DEBUG level. */
void edc_log_set_debug(bool enable);
bool edc_log_debug_enabled(void);

const char *edc_log_path(void);
#ifdef __cplusplus
}
#endif

#endif
