#ifndef __EDC_UPDATE_SERVICE_H__
#define __EDC_UPDATE_SERVICE_H__

#include <stdbool.h>
#include <stdint.h>

#include <uv.h>

#include "sds.h"

struct edc_update_service;

#define EDC_UPDATE_POLL_INTERVAL_MS (10 * 60 * 1000)

typedef void (*edc_update_found_fn)(const char *tag, const char *asset, void *ud);

struct edc_update_service *edc_update_service_start(uv_loop_t *loop, const char *cacert_path, const char *api_url,
                                                    const char *current_version, bool allow_pre, uint64_t delay_ms,
                                                    uint64_t interval_ms, edc_update_found_fn on_found, void *ud);

void edc_update_service_stop(struct edc_update_service *svc);

#endif
