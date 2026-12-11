#ifndef __EDC_APP_H__
#define __EDC_APP_H__

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The composition root: assembles config / session_manager / toolbox / scheduler / actors /
 * runner in edc_app_new(), and is opaque outside edc_app.c. The frontend projection lives in
 * edc_api.h instead -- no function here is business logic beyond set_llm_config.
 *
 * C++-safe: no header that pulls in sds (`SDS_HDR_VAR` does not compile as C++). */
struct edc_app;

/* Declared here, once: a `struct edc_scheduler` mentioned only in a parameter list is a
 * prototype-scope type, and GCC then reports "conflicting types" on the definition. */
struct edc_actor;
struct edc_config;

/* |sandbox_override|: -1 = keep the persisted value, 0 = force off, 1 = force on. Per-run,
 * not persisted.
 * |memo_extract_override|: -1 = keep the persisted config.json value (default off),
 * 0 = force automatic session-memo extraction off, 1 = force it on, for this run only.
 * |mcp_override|: -1 = keep config.json mcp.enabled, 0 = force MCP off (--no-mcp),
 * 1 = force on; per-run only. */
extern struct edc_app *edc_app_new(bool setup, int sandbox_override, int memo_extract_override, int mcp_override);

/* |tag| is only valid for the duration of the call. Runs on the actor-loop thread: an
 * observer must marshal to its own thread and must not block. */
typedef void (*edc_update_found_observer)(const char *tag, void *ud);
extern void edc_app_set_update_observer(struct edc_app *app, edc_update_found_observer fn, void *ud);

/* A session was just created in a workdir whose project config should be offered to the user.
 * |findings| is a newline-separated list of "key|display-name" lines (one per discovered MCP
 * server). All pointers are only valid for the duration of the call; the observer must marshal
 * to its own thread (copying what it needs) and must not block, like the update observer. */
typedef void (*edc_project_config_prompt_observer)(int64_t session_id, const char *workdir,
                                                   const char *findings, void *ud);
extern void edc_app_set_project_config_prompt_observer(struct edc_app *app,
                                                       edc_project_config_prompt_observer fn, void *ud);
/* Called from /session new after the session is bound. Must not block. Returns true when an
 * observer was invoked (i.e. there was something to prompt about). */
extern bool edc_app_offer_project_config(struct edc_app *app, int64_t session_id, const char *workdir);

/* Persist the user's decision on the identified session and connect the selected MCP servers.
 * |selected_keys| is a comma-separated list of "tool/name" keys (empty = load none). Safe to
 * call from any thread; marshalled onto the runner thread internally. */
extern bool edc_app_apply_project_mcp_decision(struct edc_app *app, int64_t session_id,
                                               const char *workdir, const char *selected_keys);

/* Diagnostic/test seam: read back a session's persisted project-MCP decision by numeric id.
 * Returns false when the session does not exist. Production never calls this. */
extern bool edc_app_test_session_project_mcp_decision(const struct edc_app *app, int64_t session_id,
                                                      char *buf, size_t cap);
/* Diagnostic/test seam: numeric id of the active session (0 when none). */
extern int64_t edc_app_test_active_session_id(const struct edc_app *app);

/* False means "tell the user to do it by hand", never "try anyway". */
extern bool edc_app_update_can_self_upgrade(const struct edc_app *app);

/* Returns false when nothing was started (already running, not upgradable, no thread).
 * |on_done| runs on the loop thread exactly once; after edc_app_update_cancel it may or may
 * not have fired yet. */
typedef void (*edc_upgrade_done_observer)(bool ok, const char *detail, void *ud);
extern bool edc_app_update_start(struct edc_app *app, const char *tag, edc_upgrade_done_observer on_done, void *ud);
extern void edc_app_update_cancel(struct edc_app *app);

/* Writes the manual upgrade command into |buf|; always non-empty. */
extern void edc_app_update_manual_hint(const struct edc_app *app, char *buf, size_t cap);

/* Idempotent, and it writes to disk: stop actor/runner -> persist every session -> drop
 * in-flight turns. Separate from edc_app_free so "persist" and "free" stay two steps. */
extern void edc_app_shutdown(struct edc_app *app);

/* Runs edc_app_shutdown() first, then frees scheduler / session_manager / config / toolbox. */
extern void edc_app_free(struct edc_app *app);

/* The only handles outside code gets from the root. */
extern struct edc_config *edc_app_config(const struct edc_app *app);
extern struct edc_actor *edc_app_channel_actor(const struct edc_app *app);

/* Persists to config.json, updates the in-memory config and refreshes llm_actor. A
 * NULL/empty argument leaves that field unchanged. Returns true when persisted. */
extern bool edc_app_set_llm_config(struct edc_app *app, const char *api_url, const char *model,
                                   const char *api_key);

/* The LLM settings write is the gate: on failure nothing else is touched and this returns
 * false; the context window and `onboarded` are best-effort. */
extern bool edc_app_complete_setup(struct edc_app *app, const char *api_url, const char *model, const char *api_key,
                                   int context_window);

/* Persists `onboarded` only, leaving the LLM settings alone. */
extern bool edc_app_mark_onboarded(struct edc_app *app);

/* BLOCKING for up to |timeout_ms|: call it off the UI/runner thread. Returns true when the
 * endpoint ANSWERED (any HTTP status), with a short human message written into |out|. */
extern bool edc_app_test_endpoint(struct edc_app *app, const char *api_url, const char *api_key, int timeout_ms,
                                  char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
