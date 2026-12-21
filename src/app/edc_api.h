#ifndef __EDC_API_H__
#define __EDC_API_H__

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stddef.h>

struct edc_app;
struct edc_channel_message;

extern const char *edc_app_message_content(const struct edc_channel_message *message);
extern const char *edc_app_message_header(const struct edc_channel_message *message);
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

enum
{
    EDC_APP_RENDER_PLAIN = 0,
    EDC_APP_RENDER_MARKDOWN = 1,
};

extern bool edc_app_config_model(const struct edc_app *app, char *buf, size_t cap);
extern bool edc_app_config_api_url(const struct edc_app *app, char *buf, size_t cap);
extern bool edc_app_config_api_key(const struct edc_app *app, char *buf, size_t cap);
extern bool edc_app_config_theme(const struct edc_app *app, char *buf, size_t cap);
extern bool edc_app_config_home(const struct edc_app *app, char *buf, size_t cap);
extern int edc_app_config_theme_rev(const struct edc_app *app);
extern bool edc_app_sandbox_enabled(const struct edc_app *app);
extern bool edc_app_shell_syntax(const struct edc_app *app);
extern bool edc_app_sidebar_visible(const struct edc_app *app);
extern bool edc_app_sidebar_on_left(const struct edc_app *app);
extern int edc_app_config_sidebar_rev(const struct edc_app *app);
extern bool edc_app_sidebar_apply(const struct edc_app *app, bool visible, bool on_left);

typedef enum
{
    EDC_INPUT_TEXT = 0,
    EDC_INPUT_COMMAND,    /* /… */
    EDC_INPUT_LOCALSHELL,
    EDC_INPUT_SHELL,
    EDC_INPUT_REJECTED,
} edc_input_mode;

extern edc_input_mode edc_app_input_mode(const struct edc_app *app, const char *text);
extern int edc_app_onboarded(const struct edc_app *app);
extern int edc_app_config_context_window(const struct edc_app *app);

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

extern size_t edc_app_cmd_count(void);
extern const char *edc_app_cmd_text(size_t index);
extern const char *edc_app_cmd_brief(size_t index);
extern size_t edc_app_cmd_family_count(void);
extern const char *edc_app_cmd_family_name(size_t index);
extern const char *edc_app_cmd_family_brief(size_t index);

extern size_t edc_app_shell_option_count(void);
extern const char *edc_app_shell_option_text(size_t index);
extern const char *edc_app_shell_option_brief(size_t index);
extern size_t edc_app_prompts(const struct edc_app *app, const char *workdir, char *buf, size_t cap);

extern int edc_app_mention_exists(struct edc_app *app, const char *workdir, const char *path);

extern size_t edc_app_file_candidates(struct edc_app *app, const char *workdir, const char *query, char *buf,
                                      size_t cap);
extern void edc_app_file_candidates_reset(void);

extern size_t edc_app_skills(const struct edc_app *app, const char *workdir, char *buf, size_t cap);

extern bool edc_app_history_path(char *buf, size_t cap);

extern void edc_app_channel_adapter_init(struct edc_app *app, void *instance,
                                         void (*on_send)(void *, struct edc_channel_message *));
extern void edc_app_send_user_message(struct edc_app *app, const char *session_id, const char *content,
                                      const char *payload_json, const char *mid);
extern void edc_app_publish_bubble(struct edc_app *app, const char *session_id, const char *kind,
                                   const char *content);
extern void edc_app_request_message_payload(struct edc_app *app, const char *mid);
extern const char *edc_app_message_mid(const struct edc_channel_message *message);
extern int edc_app_message_is_message_payload(const struct edc_channel_message *message);
extern int edc_app_message_is_chat_bubble_page(const struct edc_channel_message *message);
extern int edc_app_message_is_session_tabs(const struct edc_channel_message *message);
extern int edc_app_message_is_interface_feedback(const struct edc_channel_message *message);

extern void edc_app_request_task_snapshot(struct edc_app *app, const char *session_id);

extern void edc_app_request_chat_bubble_page(struct edc_app *app, const char *request_json);
extern void edc_app_request_session_tabs(struct edc_app *app);
extern bool edc_app_write_file(struct edc_app *app, const char *path, const char *data, size_t len,
                               bool append, bool under_workspace);
extern bool edc_app_ensure_parent_dir(struct edc_app *app, const char *path);

#ifdef __cplusplus
}
#endif

#endif
