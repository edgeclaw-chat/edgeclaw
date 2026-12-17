#ifndef __EDC_API_H__
#define __EDC_API_H__

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stddef.h>

/* The frontend's C-safe projection of the app: no business logic here -- send an input,
 * request a tree, register an adapter, read a string.
 *
 * C++-safe: no header that pulls in sds (`SDS_HDR_VAR` does not compile as C++). sds fields
 * are therefore read through `(char *buf, size_t cap)` and messages through the read-only
 * window below. The two handle accessors in edc_app.h are this module's only way to the root;
 * `app->` never appears in the implementation. */
struct edc_app;
struct edc_channel_message;

/* The const char* values are BORROWED, lifetime = that message; everything else is int/bool. */
extern const char *edc_app_message_content(const struct edc_channel_message *message);
extern const char *edc_app_message_header(const struct edc_channel_message *message);
/* Optional language tag for tool/code output; NULL when none. */
extern const char *edc_app_message_highlight_lang(const struct edc_channel_message *message);
extern const char *edc_app_message_task_id(const struct edc_channel_message *message);
extern const char *edc_app_message_session_id(const struct edc_channel_message *message);
extern int edc_app_message_is_user(const struct edc_channel_message *message);
extern int edc_app_message_is_tool(const struct edc_channel_message *message);
extern int edc_app_message_is_thought(const struct edc_channel_message *message);
extern int edc_app_message_is_resp(const struct edc_channel_message *message);
extern int edc_app_message_is_sys(const struct edc_channel_message *message);
extern int edc_app_message_is_task_history(const struct edc_channel_message *message);
extern int edc_app_message_is_task_snapshot(const struct edc_channel_message *message);
extern int edc_app_message_is_task_tree_changed(const struct edc_channel_message *message);
extern int edc_app_message_from_active_task(const struct edc_channel_message *message);
extern int edc_app_message_render_pref(const struct edc_channel_message *message);

/* Mirrors common's edc_render_pref_t, inlined so C++ need not include the sds-family header;
 * the mapping is pinned by a _Static_assert in edc_api.c. Zero = PLAIN. */
enum
{
    EDC_APP_RENDER_PLAIN = 0,
    EDC_APP_RENDER_MARKDOWN = 1,
};

/* On success write |buf| and return true; on failure clear |buf| and return false.
 * |cap| = total buffer bytes including the trailing NUL. */
extern bool edc_app_config_model(const struct edc_app *app, char *buf, size_t cap);
extern bool edc_app_config_api_url(const struct edc_app *app, char *buf, size_t cap);
extern bool edc_app_config_api_key(const struct edc_app *app, char *buf, size_t cap);
/* "" for the built-in palette. */
extern bool edc_app_config_theme(const struct edc_app *app, char *buf, size_t cap);
/* Where colors/ lives, for the theme loader. */
extern bool edc_app_config_home(const struct edc_app *app, char *buf, size_t cap);
/* Monotonic; the TUI watches it to hot-apply /theme without a restart. */
extern int edc_app_config_theme_rev(const struct edc_app *app);
extern bool edc_app_sandbox_enabled(const struct edc_app *app);
/* ON by default; read per frame so the input line can show how the line will be read. */
extern bool edc_app_shell_syntax(const struct edc_app *app);
/* Task sidebar layout. The TUI reads these per frame (watching the revision) so
 * `/sidebar` hot-applies without a restart. Defaults: visible on the right. */
extern bool edc_app_sidebar_visible(const struct edc_app *app);
extern bool edc_app_sidebar_on_left(const struct edc_app *app);
extern int edc_app_config_sidebar_rev(const struct edc_app *app);
/* Apply a sidebar layout change as `/sidebar` would (persist + update + bump rev).
 * Exposed for the TUI's deterministic test seam; production never calls it. */
extern bool edc_app_sidebar_apply(const struct edc_app *app, bool visible, bool on_left);

/* The frontend's copy of the ONE predicate (edc_commands_input_kind), so a tag on the input
 * line can never disagree with what Enter does. |text| is the raw draft, not trimmed. */
typedef enum
{
    EDC_INPUT_TEXT = 0, /* one task, verbatim */
    EDC_INPUT_COMMAND,    /* /… */
    EDC_INPUT_LOCALSHELL, /* !… (never gated by the shell switch) */
    EDC_INPUT_SHELL,      /* a shell line: quoted strings ± the sigil + */
    EDC_INPUT_REJECTED,   /* already an error (unterminated quote, "+!cmd", …) */
} edc_input_mode;

extern edc_input_mode edc_app_input_mode(const struct edc_app *app, const char *text);
/* False until the user finished or skipped the setup page. */
extern int edc_app_onboarded(const struct edc_app *app);
extern int edc_app_config_context_window(const struct edc_app *app);

/* The embedded model catalog. All returned strings are BORROWED (lifetime = the loaded
 * catalog); sizes are counts. */
extern size_t edc_app_models_providers(void);
extern const char *edc_app_models_provider_id(size_t index);
extern const char *edc_app_models_provider_name(const char *provider_id);
extern const char *edc_app_models_provider_api(const char *provider_id);
extern const char *edc_app_models_provider_env_name(const char *provider_id, size_t index);
extern size_t edc_app_models_count(const char *provider_id);
extern const char *edc_app_models_model_id(const char *provider_id, size_t index);
extern const char *edc_app_models_model_name(const char *model_id);
extern int edc_app_models_model_context(const char *model_id);
extern int edc_app_models_model_output(const char *model_id);
extern int edc_app_models_model_is_chat(const char *model_id);

/* The shell's command table, for the completion palette. Static data, hence no app
 * parameter. Borrowed strings. */
extern size_t edc_app_cmd_count(void);
extern const char *edc_app_cmd_text(size_t index);
extern const char *edc_app_cmd_brief(size_t index);
extern size_t edc_app_cmd_family_count(void);
extern const char *edc_app_cmd_family_name(size_t index);
extern const char *edc_app_cmd_family_brief(size_t index);

/* What may follow a quoted description on a shell line. */
extern size_t edc_app_shell_option_count(void);
extern const char *edc_app_shell_option_text(size_t index);
extern const char *edc_app_shell_option_brief(size_t index);
/* One "<name>\t<description>" line per template; returns how many exist. |buf| is always
 * NUL-terminated, truncated to |cap| when the list does not fit. |workdir| is the displayed
 * session's bound directory (project roots are found by walking up from it); NULL/"" when no
 * session is bound. */
extern size_t edc_app_prompts(const struct edc_app *app, const char *workdir, char *buf, size_t cap);

/* True when |path| names something the mention pass would actually read (same resolution as
 * the pass, plus an existence check): the input line colours a reference only on a yes. */
extern int edc_app_mention_exists(struct edc_app *app, const char *workdir, const char *path);

/* Up to |cap| bytes of "<relative path>\t<f|d>\n" rows, best match first (20 max). The
 * directory is sandbox-checked: one that cannot be listed answers 0 rows. Safe on the UI
 * thread -- the tree is cached after the first walk. */
extern size_t edc_app_file_candidates(struct edc_app *app, const char *workdir, const char *query, char *buf,
                                      size_t cap);
/* The tree may have changed: walk again next time. */
extern void edc_app_file_candidates_reset(void);

/* The same, for `/skill`. |workdir| NULL/"" = the process cwd. */
extern size_t edc_app_skills(const struct edc_app *app, const char *workdir, char *buf, size_t cap);

/* `<bc_home>/.tui_history`. */
extern bool edc_app_history_path(char *buf, size_t cap);

/* Register the frontend as the only channel adapter: every on-screen message reaches
 * |on_send|. */
extern void edc_app_channel_adapter_init(struct edc_app *app, void *instance,
                                         void (*on_send)(void *, struct edc_channel_message *));
/* |session_id| NULL/"" = the active one. |payload_json| is the frontend's folded-paste map
 * (placeholder -> real bytes) or NULL; it is applied here, through the text-layer passes, so
 * what is queued is always the finished text -- the pass is idempotent, so a caller that
 * already expanded gets a no-op. |mid| (NULL = none) is the frontend-generated id, stored next
 * to the payload so edc_app_request_message_payload() can hand the payload back. */
extern void edc_app_send_user_message(struct edc_app *app, const char *session_id, const char *content,
                                      const char *payload_json, const char *mid);
/* Publish a self-authored bubble (user echo / interface feedback) into the durable log AND
 * the screen in one shot: the channel actor persists it before handing it back, so the stored
 * bytes are exactly the ones rendered. |kind| is "user" or "sys"; |content| is the text as
 * shown (already expanded). Marked interface_feedback so the display gate shows it on the
 * current tab although no active task produced it. */
extern void edc_app_publish_bubble(struct edc_app *app, const char *session_id, const char *kind,
                                   const char *content);
/* The store belongs to the scheduler thread, so the answer arrives as a MESSAGE_PAYLOAD
 * channel message (header = the mid, content = the payload JSON, "" = no such message). */
extern void edc_app_request_message_payload(struct edc_app *app, const char *mid);
extern const char *edc_app_message_mid(const struct edc_channel_message *message);
/* True for the MESSAGE_PAYLOAD reply above. */
extern int edc_app_message_is_message_payload(const struct edc_channel_message *message);
extern int edc_app_message_is_chat_bubble_page(const struct edc_channel_message *message);
extern int edc_app_message_is_session_tabs(const struct edc_channel_message *message);
extern int edc_app_message_is_interface_feedback(const struct edc_channel_message *message);

/* Built on the scheduler thread; answered as TASK_SNAPSHOT through the adapter. */
extern void edc_app_request_task_snapshot(struct edc_app *app, const char *session_id);

/* |request_json| = {session_id, before_seq, limit}; answered as a CHAT_BUBBLE_PAGE message. */
extern void edc_app_request_chat_bubble_page(struct edc_app *app, const char *request_json);
/* Ask the scheduler actor for the open-session tab list; answered as SESSION_TABS. */
extern void edc_app_request_session_tabs(struct edc_app *app);
/* |under_workspace| requires the path to be under config.workspace and rejects symlink
 * targets (see edc_file_fopen_safe). */
extern bool edc_app_write_file(struct edc_app *app, const char *path, const char *data, size_t len,
                               bool append, bool under_workspace);
/* The path must be under the workspace (same rule as edc_app_write_file). */
extern bool edc_app_ensure_parent_dir(struct edc_app *app, const char *path);

#ifdef __cplusplus
}
#endif

#endif
