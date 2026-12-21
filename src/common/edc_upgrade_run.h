#ifndef __EDC_UPGRADE_RUN_H__
#define __EDC_UPGRADE_RUN_H__

#include <stdbool.h>

#include <uv.h>

typedef void (*edc_upgrade_done_fn)(bool ok, const char *detail, void *ud);

struct edc_upgrade_run;

struct edc_upgrade_run *edc_upgrade_run_start(uv_loop_t *loop, const char *cacert_path, const char *script_url,
                                             const char *tag, const char *install_dir, int timeout_ms,
                                             edc_upgrade_done_fn on_done, void *ud);

void edc_upgrade_run_stop(struct edc_upgrade_run *run);

#endif
