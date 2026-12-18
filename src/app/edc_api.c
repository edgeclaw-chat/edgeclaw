
/* The frontend's projection onto the C++ <-> C boundary: message fields, string readers, and
 * the few things the frontend does. No business logic here, only projection; `app->` never
 * appears -- the config/channel accessors are the only way in. */
#include "edc_api.h"
#include "edc_compat.h"
#include "edc_path.h"
#include "edc_sandbox.h"
#include "edc_file_index.h"
#include "edc_path_guard.h"

#include "edc_actor.h"
#include "edc_app.h"
#include "edc_channel_actor.h"
#include "edc_cmd_parse.h"
#include "edc_commands.h"
#include "edc_config.h"
#include "edc_file_utils.h"
#include "edc_models.h"
#include "edc_payload.h"
#include "edc_prompts.h"
#include "edc_resources.h"
#include "edc_skills.h"
#include "edc_text_passes.h"
#include "log.h"
#include "sds.h"
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

_Static_assert(EDC_RENDER_MARKDOWN == EDC_APP_RENDER_MARKDOWN,
               "the EDC_APP_RENDER_* mirror in edc_api.h must match edc_render_pref_t");

const char *edc_app_message_content(const struct edc_channel_message *message)
{
    return message ? message->content : NULL;
}

const char *edc_app_message_header(const struct edc_channel_message *message)
{
    return message ? message->header : NULL;
}

const char *edc_app_message_highlight_lang(const struct edc_channel_message *message)
{
    return message ? message->highlight_lang : NULL;
}

const char *edc_app_message_task_id(const struct edc_channel_message *message)
{
    return message ? message->task_id : NULL;
}

const char *edc_app_message_session_id(const struct edc_channel_message *message)
{
    return message ? message->session_id : NULL;
}

int edc_app_message_is_user(const struct edc_channel_message *message)
{
    return message ? message->message_type == EDC_CHANNEL_MESSAGE_USER_TYPE : 0;
}

int edc_app_message_is_tool(const struct edc_channel_message *message)
{
    return message ? message->message_type == EDC_CHANNEL_MESSAGE_TOOL_TYPE : 0;
}

int edc_app_message_is_thought(const struct edc_channel_message *message)
{
    return message ? message->message_type == EDC_CHANNEL_MESSAGE_THOUGHT_TYPE : 0;
}

int edc_app_message_is_resp(const struct edc_channel_message *message)
{
    return message ? message->message_type == EDC_CHANNEL_MESSAGE_RESP_TYPE : 0;
}

int edc_app_message_is_sys(const struct edc_channel_message *message)
{
    return message ? message->message_type == EDC_CHANNEL_MESSAGE_SYS_TYPE : 0;
}

int edc_app_message_is_task_history(const struct edc_channel_message *message)
{
    return message ? message->message_type == EDC_CHANNEL_MESSAGE_TASK_HISTORY_TYPE : 0;
}

int edc_app_message_is_interface_feedback(const struct edc_channel_message *message)
{
    return message ? (message->interface_feedback ? 1 : 0) : 0;
}

int edc_app_message_is_chat_bubble_page(const struct edc_channel_message *message)
{
    return message ? message->message_type == EDC_CHANNEL_MESSAGE_CHAT_BUBBLE_PAGE_TYPE : 0;
}

int edc_app_message_is_session_tabs(const struct edc_channel_message *message)
{
    return message ? message->message_type == EDC_CHANNEL_MESSAGE_SESSION_TABS_TYPE : 0;
}

const char *edc_app_message_mid(const struct edc_channel_message *message)
{
    return message ? message->header : NULL;
}

int edc_app_message_is_message_payload(const struct edc_channel_message *message)
{
    return message ? message->message_type == EDC_CHANNEL_MESSAGE_MESSAGE_PAYLOAD_TYPE : 0;
}

int edc_app_message_is_task_snapshot(const struct edc_channel_message *message)
{
    return message ? message->message_type == EDC_CHANNEL_MESSAGE_TASK_SNAPSHOT_TYPE : 0;
}

int edc_app_message_is_task_tree_changed(const struct edc_channel_message *message)
{
    return message ? message->message_type == EDC_CHANNEL_MESSAGE_TASK_TREE_CHANGED_TYPE : 0;
}

int edc_app_message_from_active_task(const struct edc_channel_message *message)
{
    return (message && message->from_active_task) ? 1 : 0;
}

int edc_app_message_render_pref(const struct edc_channel_message *message)
{
    return message ? (int)message->render_pref : EDC_APP_RENDER_PLAIN;
}

static bool copy_sds_into(const sds value, char *buf, size_t cap)
{
    if (!buf || cap == 0)
        return false;
    buf[0] = '\0';
    if (!value)
        return false;
    const bool ok = sdslen(value) < cap;
    if (ok)
        memcpy(buf, value, sdslen(value) + 1);
    return ok;
}

bool edc_app_config_model(const struct edc_app *app, char *buf, size_t cap)
{
    struct edc_config *cfg = edc_app_config(app);
    return cfg ? copy_sds_into(cfg->llm_api_conf.model, buf, cap) : copy_sds_into(NULL, buf, cap);
}

bool edc_app_config_api_url(const struct edc_app *app, char *buf, size_t cap)
{
    struct edc_config *cfg = edc_app_config(app);
    return cfg ? copy_sds_into(cfg->llm_api_conf.api_url, buf, cap) : copy_sds_into(NULL, buf, cap);
}

bool edc_app_config_api_key(const struct edc_app *app, char *buf, size_t cap)
{
    struct edc_config *cfg = edc_app_config(app);
    return cfg ? copy_sds_into(cfg->llm_api_conf.api_key, buf, cap) : copy_sds_into(NULL, buf, cap);
}

bool edc_app_config_theme(const struct edc_app *app, char *buf, size_t cap)
{
    struct edc_config *cfg = edc_app_config(app);
    return cfg ? copy_sds_into(cfg->theme, buf, cap) : copy_sds_into(NULL, buf, cap);
}

bool edc_app_config_home(const struct edc_app *app, char *buf, size_t cap)
{
    struct edc_config *cfg = edc_app_config(app);
    return cfg ? copy_sds_into(cfg->edc_home, buf, cap) : copy_sds_into(NULL, buf, cap);
}

int edc_app_config_theme_rev(const struct edc_app *app)
{
    struct edc_config *cfg = edc_app_config(app);
    return cfg ? cfg->theme_rev : 0;
}

bool edc_app_sandbox_enabled(const struct edc_app *app)
{
    struct edc_config *cfg = edc_app_config(app);
    return cfg && cfg->enable_sandbox;
}

bool edc_app_shell_syntax(const struct edc_app *app)
{
    struct edc_config *cfg = edc_app_config(app);
    return cfg && cfg->shell_syntax;
}

bool edc_app_sidebar_visible(const struct edc_app *app)
{
    struct edc_config *cfg = edc_app_config(app);
    return cfg ? cfg->sidebar_visible : true;
}

bool edc_app_sidebar_on_left(const struct edc_app *app)
{
    struct edc_config *cfg = edc_app_config(app);
    return cfg && cfg->sidebar_on_left;
}

int edc_app_config_sidebar_rev(const struct edc_app *app)
{
    struct edc_config *cfg = edc_app_config(app);
    return cfg ? cfg->sidebar_rev : 0;
}

bool edc_app_sidebar_apply(const struct edc_app *app, bool visible, bool on_left)
{
    struct edc_config *cfg = edc_app_config(app);
    if (!cfg)
        return false;
    bool ok = true;
    if (cfg->sidebar_visible != visible)
        ok = edc_config_set_sidebar_visible(cfg, visible);
    if (cfg->sidebar_on_left != on_left)
        ok = edc_config_set_sidebar_side(cfg, on_left) && ok;
    return ok;
}

edc_input_mode edc_app_input_mode(const struct edc_app *app, const char *text)
{
    struct edc_config *cfg = edc_app_config(app);
    sds err = NULL;
    const edc_in_kind kind = edc_commands_input_kind(cfg, text, &err);
    if (err)
    {
        sdsfree(err);
        return EDC_INPUT_REJECTED;
    }
    switch (kind)
    {
    case EDC_IN_COMMAND:
        return EDC_INPUT_COMMAND;
    case EDC_IN_LOCALSHELL:
        return EDC_INPUT_LOCALSHELL;
    case EDC_IN_SHELL:
        return EDC_INPUT_SHELL;
    case EDC_IN_MESSAGE:
    default:
        return EDC_INPUT_TEXT;
    }
}

int edc_app_onboarded(const struct edc_app *app)
{
    struct edc_config *cfg = edc_app_config(app);
    return cfg && cfg->onboarded;
}

int edc_app_config_context_window(const struct edc_app *app)
{
    struct edc_config *cfg = edc_app_config(app);
    return cfg ? cfg->context_window : 0;
}

size_t edc_app_models_providers(void)
{
    return edc_models_provider_count();
}
const char *edc_app_models_provider_id(size_t index)
{
    return edc_models_provider_id(index);
}
const char *edc_app_models_provider_name(const char *provider_id)
{
    return edc_models_provider_name(provider_id);
}
const char *edc_app_models_provider_api(const char *provider_id)
{
    return edc_models_provider_api(provider_id);
}
const char *edc_app_models_provider_env_name(const char *provider_id, size_t index)
{
    return edc_models_provider_env_name(provider_id, index);
}
size_t edc_app_models_count(const char *provider_id)
{
    return edc_models_model_count(provider_id);
}
const char *edc_app_models_model_id(const char *provider_id, size_t index)
{
    return edc_models_model_id_at(provider_id, index);
}
const char *edc_app_models_model_name(const char *model_id)
{
    struct edc_model_info info;
    return edc_models_model_info(model_id, &info) ? info.name : NULL;
}
int edc_app_models_model_context(const char *model_id)
{
    struct edc_model_info info;
    return edc_models_model_info(model_id, &info) ? (int)info.context : 0;
}
int edc_app_models_model_output(const char *model_id)
{
    struct edc_model_info info;
    return edc_models_model_info(model_id, &info) ? (int)info.output : 0;
}
int edc_app_models_model_is_chat(const char *model_id)
{
    return edc_models_is_chat_model(model_id);
}

size_t edc_app_cmd_count(void)
{
    return edc_commands_doc_count();
}
const char *edc_app_cmd_text(size_t index)
{
    return edc_commands_doc_cmd(index);
}
const char *edc_app_cmd_brief(size_t index)
{
    return edc_commands_doc_brief(index);
}
size_t edc_app_cmd_family_count(void)
{
    return edc_commands_family_count();
}
const char *edc_app_cmd_family_name(size_t index)
{
    return edc_commands_family_name(index);
}
const char *edc_app_cmd_family_brief(size_t index)
{
    return edc_commands_family_brief(index);
}

const char *edc_app_shell_option_text(size_t index)
{
    return edc_cmd_shell_option_text(index);
}
size_t edc_app_shell_option_count(void)
{
    return edc_cmd_shell_option_count();
}
const char *edc_app_shell_option_brief(size_t index)
{
    return edc_cmd_shell_option_brief(index);
}

size_t edc_app_prompts(const struct edc_app *app, const char *workdir, char *buf, size_t cap)
{
    if (buf && cap > 0)
        buf[0] = '\0';
    const struct edc_config *cfg = edc_app_config(app);
    if (!cfg || !cfg->workspace)
        return 0;

    UT_array *roots = edc_resource_dirs(cfg, workdir);
    UT_array *prompts = edc_prompts_list_roots(roots, cfg);
    edc_resource_dirs_free(roots);
    const size_t count = utarray_len(prompts);

    size_t used = 0;
    for (size_t i = 0; i < count; i++)
    {
        struct edc_prompt **slot = (struct edc_prompt **)utarray_eltptr(prompts, (unsigned)i);
        struct edc_prompt *p = slot ? *slot : NULL;
        if (p && p->name)
        {
            sds line = sdscatprintf(sdsempty(), "%s\t%s\n", p->name,
                                    (p->description && sdslen(p->description)) ? p->description : "");
            if (buf && used + sdslen(line) + 1 <= cap)
            {
                memcpy(buf + used, line, sdslen(line));
                used += sdslen(line);
                buf[used] = '\0';
            }
            sdsfree(line);
        }
        edc_prompt_free(p);
    }
    utarray_free(prompts);
    return count;
}

int edc_app_mention_exists(struct edc_app *app, const char *workdir, const char *path)
{
    if (!app || !path || !*path)
        return 0;
    struct edc_config *cfg = edc_app_config(app);
    if (!cfg)
        return 0;

    EdcError *error = NULL;
    sds safe = edc_sandbox_verify_path_at(cfg, (workdir && workdir[0]) ? workdir : NULL, path, false, &error);
    if (!safe)
    {
        if (error)
            edc_error_free(error);
        return 0;
    }
    struct stat st;
    const int exists = stat(safe, &st) == 0 ? 1 : 0;
    sdsfree(safe);
    return exists;
}

size_t edc_app_file_candidates(struct edc_app *app, const char *workdir, const char *query, char *buf, size_t cap)
{
    if (buf && cap > 0)
        buf[0] = '\0';
    const struct edc_config *cfg = edc_app_config(app);
    if (!cfg)
        return 0;

    /* The rw/ro lists do NOT apply here -- this is what the user is looking at, not a
     * permission check. The deny list does, as for every other reader. */
    sds fallback = NULL;
    const char *root = (workdir && workdir[0]) ? workdir : NULL;
    if (!root)
    {
        fallback = edc_cwd();
        root = fallback;
    }

    struct edc_path_rules rules = {
        .root = NULL,
        .refuse_symlink = false,
        .deny_paths = cfg->enable_sandbox ? cfg->sandbox_deny_paths : NULL,
    };
    EdcError *error = NULL;
    sds safe = edc_path_guard_resolve(&rules, root, &error);
    if (!safe)
    {
        /* Logged, or the popup silently never opens. */
        log_warn("file candidates: cannot list '%s': %s", root, error && error->message ? error->message : "?");
        if (error)
            edc_error_free(error);
        if (fallback)
            sdsfree(fallback);
        return 0;
    }
    const size_t rows = edc_file_index_query(safe, query, buf, cap);
    if (rows == 0)
        log_info("file candidates: none for root='%s' query='%s'", safe, query ? query : "");
    sdsfree(safe);
    if (fallback)
        sdsfree(fallback);
    return rows;
}

void edc_app_file_candidates_reset(void)
{
    edc_file_index_reset();
}

size_t edc_app_skills(const struct edc_app *app, const char *workdir, char *buf, size_t cap)
{
    if (buf && cap > 0)
        buf[0] = '\0';
    const struct edc_config *cfg = edc_app_config(app);
    if (!cfg || !cfg->workspace)
        return 0;

    UT_array *roots = edc_resource_dirs(cfg, workdir);
    UT_array *skills = edc_skills_load_roots(roots, cfg);
    edc_resource_dirs_free(roots);
    const size_t count = utarray_len(skills);

    size_t used = 0;
    for (size_t i = 0; i < count; i++)
    {
        struct edc_skill **slot = (struct edc_skill **)utarray_eltptr(skills, (unsigned)i);
        struct edc_skill *sk = slot ? *slot : NULL;
        if (sk && sk->name)
        {
            struct edc_skill_meta_entry *e = NULL;
            HASH_FIND_STR(sk->meta, "description", e);
            sds line =
                sdscatprintf(sdsempty(), "%s\t%s\n", sk->name, (e && e->value && sdslen(e->value)) ? e->value : "");
            if (buf && used + sdslen(line) + 1 <= cap)
            {
                memcpy(buf + used, line, sdslen(line));
                used += sdslen(line);
                buf[used] = '\0';
            }
            sdsfree(line);
        }
        edc_skill_free(sk);
    }
    utarray_free(skills);
    return count;
}

bool edc_app_history_path(char *buf, size_t cap)
{
    if (!buf || cap == 0)
        return false;
    buf[0] = '\0';

    sds home = edc_config_resolve_bc_home();
    if (!home)
        return false;
    sds path = edc_path_join(home, ".tui_history", NULL);
    sdsfree(home);
    if (!path)
        return false;

    const bool ok = sdslen(path) < cap;
    if (ok)
        memcpy(buf, path, sdslen(path) + 1);
    sdsfree(path);
    return ok;
}

void edc_app_channel_adapter_init(struct edc_app *app, void *instance,
                                  void (*on_send)(void *, struct edc_channel_message *))
{
    edc_actor_t *channel = edc_app_channel_actor(app);
    if (!channel)
        return;
    edc_channel_adapter_init(channel, instance, on_send);
}

static void send_user_message_impl(struct edc_app *app, const char *session_id, const char *content,
                                   const char *payload_json, const char *mid)
{
    edc_actor_t *channel = edc_app_channel_actor(app);
    if (!channel)
        return;

    /* Empty input is a no-op by contract (edc_commands_input_kind). Without this guard
     * the scheduler's fall-through would turn it into a task with an empty LLM request. */
    if (!content || !*content)
        return;

    struct edc_payload *payload = edc_payload_from_json(payload_json);
    sds final_text = edc_text_passes_run(content, payload);

    struct edc_channel_message *message =
        edc_channel_message_new(edc_channel_adapter, EDC_CHANNEL_MESSAGE_USER_TYPE, final_text);
    message->payload = payload;
    if (mid && *mid)
        message->mid = sdsnew(mid);
    if (session_id && *session_id)
        message->session_id = sdsnew(session_id);

    edc_channel_actor_state_t *state = channel->state;
    edc_actor_msg_t *actor_msg =
        edc_actor_msg_new(BC_ACTOR_MSG_CHANNEL_RECV, channel, NULL, edc_channel_input_new(message),
                          (edc_actor_data_free_fn)edc_channel_input_free);
    edc_actor_send(state->observer, actor_msg);
}

void edc_app_send_user_message(struct edc_app *app, const char *session_id, const char *content,
                               const char *payload_json, const char *mid)
{
    send_user_message_impl(app, session_id, content, payload_json, mid);
}

/* The channel actor persists before displaying, so the stored bytes are the rendered bytes. */
void edc_app_publish_bubble(struct edc_app *app, const char *session_id, const char *kind, const char *content)
{
    edc_actor_t *channel = edc_app_channel_actor(app);
    if (!channel || !content)
        return;

    edc_channel_message_type type;
    if (kind && strcmp(kind, "user") == 0)
        type = EDC_CHANNEL_MESSAGE_USER_TYPE;
    else if (kind && strcmp(kind, "sys") == 0)
        type = EDC_CHANNEL_MESSAGE_SYS_TYPE;
    else
        return;

    struct edc_channel_message *msg =
        edc_channel_message_new(edc_channel_adapter, type, sdsnew(content));
    if (session_id && *session_id)
        msg->session_id = sdsnew(session_id);
    msg->interface_feedback = true;

    edc_actor_send(channel,
                   edc_actor_msg_new_sub_type(BC_ACTOR_MSG_CHANNEL_SEND, edc_channel_adapter, NULL, NULL, msg,
                                              (edc_actor_data_free_fn)edc_channel_message_free));
}

/* Answered as a MESSAGE_PAYLOAD message: header = |mid|, content = the payload JSON. */
void edc_app_request_message_payload(struct edc_app *app, const char *mid)
{
    edc_actor_t *channel = edc_app_channel_actor(app);
    if (!channel || !mid || !*mid)
        return;

    edc_channel_actor_state_t *state = channel->state;
    if (!state || !state->observer)
        return;

    edc_actor_msg_t *msg = edc_actor_msg_new(BC_ACTOR_MSG_MESSAGE_PAYLOAD, channel, NULL, sdsnew(mid),
                                             (edc_actor_data_free_fn)sdsfree);
    edc_actor_send(state->observer, msg);
}

/* Built on the scheduler thread; answered as TASK_SNAPSHOT through the adapter. */
void edc_app_request_task_snapshot(struct edc_app *app, const char *session_id)
{
    edc_actor_t *channel = edc_app_channel_actor(app);
    if (!channel)
        return;

    edc_channel_actor_state_t *state = channel->state;
    if (!state || !state->observer)
        return;

    sds tag = sdsnew(session_id);
    edc_actor_msg_t *msg = edc_actor_msg_new(BC_ACTOR_MSG_TASK_SNAPSHOT, channel, NULL, tag,
                                             (edc_actor_data_free_fn)sdsfree);
    edc_actor_send(state->observer, msg);
}

/* The store lives on the scheduler thread, so the UI asks and waits for SESSION_TABS. */
void edc_app_request_session_tabs(struct edc_app *app)
{
    edc_actor_t *channel = edc_app_channel_actor(app);
    if (!channel)
        return;
    edc_channel_actor_state_t *state = channel->state;
    if (!state || !state->observer)
        return;
    edc_actor_msg_t *msg = edc_actor_msg_new(BC_ACTOR_MSG_SESSION_TABS, channel, NULL, NULL, NULL);
    edc_actor_send(state->observer, msg);
}

/* The store lives on the scheduler thread, so the UI asks and waits for CHAT_BUBBLE_PAGE. */
void edc_app_request_chat_bubble_page(struct edc_app *app, const char *request_json)
{
    edc_actor_t *channel = edc_app_channel_actor(app);
    if (!channel || !request_json || !*request_json)
        return;

    edc_channel_actor_state_t *state = channel->state;
    if (!state || !state->observer)
        return;

    char *tag = strdup(request_json);
    if (!tag)
        return;
    edc_actor_msg_t *msg = edc_actor_msg_new(BC_ACTOR_MSG_CHAT_BUBBLE_PAGE, channel, NULL, tag,
                                             (edc_actor_data_free_fn)free);
    edc_actor_send(state->observer, msg);
}

bool edc_app_ensure_parent_dir(struct edc_app *app, const char *path)
{
    if (!path)
        return false;

    sds parent = edc_path_dirname(path);
    if (!parent || !parent[0])
    {
        if (parent)
            sdsfree(parent);
        return false;
    }

    const struct edc_config *cfg = edc_app_config(app);
    const char *root = cfg ? cfg->workspace : NULL;
    bool ok = false;
    if (root && root[0])
    {
        char *parent_real = realpath(parent, NULL);
        char *root_real = realpath(root, NULL);
        /* Whole-segment aware: "<workspace>-evil" is not inside, and Windows separators and
         * case are handled. A parent that does not exist yet is compared as given. */
        ok = edc_path_is_within(parent_real ? parent_real : parent, root_real ? root_real : root);
        free(parent_real);
        free(root_real);
    }
    if (ok)
    {
        EdcError *err = NULL;
        ok = edc_dir_create_with_parents(parent, 0755, &err);
        if (err)
        {
            log_warn("edc_app_ensure_parent_dir: mkdir %s: %s", parent, err->message);
            edc_error_free(err);
        }
    }
    sdsfree(parent);
    return ok;
}

bool edc_app_write_file(struct edc_app *app, const char *path, const char *data, size_t len, bool append,
                        bool under_workspace)
{
    if (!path || (!data && len > 0))
        return false;

    const struct edc_config *cfg = edc_app_config(app);
    const char *root = (under_workspace && cfg) ? cfg->workspace : NULL;
    FILE *f = edc_file_fopen_safe(path, append ? "a" : "w", root);
    if (!f)
        return false;

    bool ok = (len == 0) || (fwrite(data, 1, len, f) == len);
    fclose(f);
    return ok;
}
