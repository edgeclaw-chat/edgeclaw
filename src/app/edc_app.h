#ifndef __EDC_APP_H__
#define __EDC_APP_H__

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct edc_app;

struct edc_actor;
struct edc_config;

extern struct edc_app *edc_app_new(bool setup, int sandbox_override, int memo_extract_override, int mcp_override);

typedef void (*edc_update_found_observer)(const char *tag, void *ud);
extern void edc_app_set_update_observer(struct edc_app *app, edc_update_found_observer fn, void *ud);

typedef void (*edc_project_config_prompt_observer)(int64_t session_id, const char *workdir,
                                                   const char *findings, void *ud);
extern void edc_app_set_project_config_prompt_observer(struct edc_app *app,
                                                       edc_project_config_prompt_observer fn, void *ud);
extern bool edc_app_offer_project_config(struct edc_app *app, int64_t session_id, const char *workdir);

extern bool edc_app_apply_project_mcp_decision(struct edc_app *app, int64_t session_id,
                                               const char *workdir, const char *selected_keys);

extern bool edc_app_test_session_project_mcp_decision(const struct edc_app *app, int64_t session_id,
                                                      char *buf, size_t cap);
extern int64_t edc_app_test_active_session_id(const struct edc_app *app);

extern bool edc_app_update_can_self_upgrade(const struct edc_app *app);

typedef void (*edc_upgrade_done_observer)(bool ok, const char *detail, void *ud);
extern bool edc_app_update_start(struct edc_app *app, const char *tag, edc_upgrade_done_observer on_done, void *ud);
extern void edc_app_update_cancel(struct edc_app *app);

extern void edc_app_update_manual_hint(const struct edc_app *app, char *buf, size_t cap);

extern void edc_app_shutdown(struct edc_app *app);

extern void edc_app_free(struct edc_app *app);

extern struct edc_config *edc_app_config(const struct edc_app *app);
extern struct edc_actor *edc_app_channel_actor(const struct edc_app *app);

extern bool edc_app_set_llm_config(struct edc_app *app, const char *api_url, const char *model,
                                   const char *api_key);

extern bool edc_app_complete_setup(struct edc_app *app, const char *api_url, const char *model, const char *api_key,
                                   int context_window);

extern bool edc_app_mark_onboarded(struct edc_app *app);

extern bool edc_app_test_endpoint(struct edc_app *app, const char *api_url, const char *api_key, int timeout_ms,
                                  char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
