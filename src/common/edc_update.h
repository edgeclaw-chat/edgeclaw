#ifndef __EDC_UPDATE_H__
#define __EDC_UPDATE_H__

#include <stdbool.h>
#include <stdint.h>

#include "sds.h"

const char *edc_update_target(void);

typedef enum edc_update_outcome
{
    EDC_UPDATE_OK = 0,
    EDC_UPDATE_UP_TO_DATE,
    EDC_UPDATE_BAD_ARG,
    EDC_UPDATE_CONNECT_FAILED,
    EDC_UPDATE_TIMEOUT,
    EDC_UPDATE_NO_RESPONSE,
    EDC_UPDATE_HTTP_STATUS,
    EDC_UPDATE_BODY_TOO_LARGE,
    EDC_UPDATE_MALFORMED,
} edc_update_outcome;

typedef struct edc_update_diag
{
    edc_update_outcome outcome;
    int http_status;
} edc_update_diag;

const char *edc_update_outcome_name(edc_update_outcome outcome);

bool edc_update_check_ex(const char *cacert_path, const char *api_url, const char *current_version, bool allow_pre,
                         size_t max_bytes, int timeout_ms, sds *out_tag, sds *out_asset,
                         edc_update_diag *diag);

bool edc_update_check(const char *cacert_path, const char *api_url, const char *current_version, bool allow_pre,
                      size_t max_bytes, int timeout_ms, sds *out_tag, sds *out_asset);

sds edc_update_releases_url(void);

const char *edc_update_current_version(const char *fallback);

uint64_t edc_update_check_delay_ms(void);

bool edc_update_pick(const char *releases_json, const char *current_version, bool allow_pre, sds *out_tag,
                     sds *out_asset);

#endif
