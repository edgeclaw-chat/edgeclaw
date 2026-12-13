#include "edc_app.h"
#include "edc_scheduler.h"
#include "edc_actor.h"
#include "edc_channel_actor.h"
#include "edc_commands.h"
#include "edc_compat.h"
#include "edc_platform.h"
#include "edc_config.h"
#include "edc_mcp_project_parse.h"
#include "edc_project_config.h"
#include "edc_context.h"
#include "edc_endpoint_probe.h"
#include "edc_file_utils.h"
#include "edc_init_env.h"
#include "edc_llm_actor.h"
#include "edc_llm_request.h"
#include "edc_sandbox.h"
#include "edc_secret.h"
#include "edc_state_store.h"
#include "edc_session.h"
#include "edc_session_manager.h"
#include "edc_string_utils.h"
#include "edc_task.h"
#include "edc_task_group.h"
#include "edc_toolbox_actor.h"
#include "edc_toolbox.h"
#include "edc_mcp_registry.h"
#include "edc_toolset.h"
#include "edc_turn.h"
#include "edc_semver.h"
#include "edc_update.h"
#include "edc_update_service.h"
#include "edc_upgrade.h"
#include "edc_upgrade_run.h"
#include "edc_version.h"
#include "log.h"
#include "sds.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static sds app_tool_section(void *ctx)
{
    return edc_toolset_render_prompt((struct edc_toolbox *)ctx, EDC_TOOL_SCOPE_NORMAL, NULL);
}

/* A group's declaration set is resolved once and then frozen: one conversation must send
 * the same tools for its whole life. */
static cJSON *app_group_tools(void *ctx, struct edc_task *task)
{
    struct edc_toolbox *tb = (struct edc_toolbox *)ctx;
    if (!tb)
        return NULL;
    struct edc_task_group *group = task ? task->group : NULL;
    if (!group)
        return tb->schemas;

    if (!group->tools_decl)
    {
        cJSON *hist = edc_task_group_history_msgs(group, 0, -1);
        group->tools_decl = edc_toolset_resolve(tb, hist, EDC_TOOL_SCOPE_NORMAL);
        if (hist)
            cJSON_Delete(hist);
        group->toolset_epoch++;
        log_info("toolset: group %s declares %d tools (epoch %u)", edc_id_str(group->group_id),
                 group->tools_decl ? cJSON_GetArraySize(group->tools_decl) : 0, group->toolset_epoch);
    }
    return group->tools_decl;
}

/* Defined only here, opaque: outside code goes through the accessors below. There is no
 * session-store field -- edc_scheduler_open creates it and the scheduler owns it. */
struct edc_app
{
    struct edc_config *config;
    struct edc_toolbox *toolbox;
    struct edc_mcp_registry *mcp_registry; /* NULL when MCP is disabled */
    struct edc_scheduler *scheduler;

    edc_actor_t *channel_actor;
    edc_actor_t *llm_actor;
    edc_actor_t *toolbox_actor;

    edc_actor_runner_t *runner;

    struct edc_update_service *update_service; /* NULL = the check was not started */

    struct edc_upgrade_run *upgrade; /* at most one at a time */

    edc_update_found_observer update_observer;
    void *update_observer_ud;

    edc_project_config_prompt_observer project_config_prompt;
    void *project_config_prompt_ud;

    edc_upgrade_done_observer upgrade_done;
    void *upgrade_done_ud;

    bool shutdown_done; /* idempotence gate: persistence runs only once */
};

static sds app_update_url(void)
{
    return edc_update_releases_url();
}

static const char *app_update_current_version(void)
{
    return edc_update_current_version(edc_version());
}

static uint64_t app_update_delay_ms(void)
{
    return edc_update_check_delay_ms();
}

/* Runs on the loop thread, once per launch: must not block. */
static void app_update_found(const char *tag, const char *asset, void *ud)
{
    (void)asset;
    struct edc_app *app = ud;
    log_info("update: %s is available", tag ? tag : "(unknown)");
    if (app && app->update_observer)
        app->update_observer(tag, app->update_observer_ud);
}

void edc_app_set_update_observer(struct edc_app *app, edc_update_found_observer fn, void *ud)
{
    if (!app)
        return;
    app->update_observer = fn;
    app->update_observer_ud = ud;
}

void edc_app_set_project_config_prompt_observer(struct edc_app *app,
                                                edc_project_config_prompt_observer fn, void *ud)
{
    if (!app)
        return;
    app->project_config_prompt = fn;
    app->project_config_prompt_ud = ud;
}

bool edc_app_offer_project_config(struct edc_app *app, int64_t session_id, const char *workdir)
{
    if (!app || !app->project_config_prompt || !workdir || !workdir[0])
        return false;
    struct edc_project_server_list *list = edc_mcp_project_discover(workdir);
    if (!list || list->count == 0)
    {
        if (list)
            edc_project_server_list_free(list);
        return false;
    }
    /* findings = newline-separated "key|display-name"; the UI copies it on the loop thread. */
    sds findings = sdsempty();
    for (int i = 0; i < list->count; i++)
    {
        if (i)
            findings = sdscat(findings, "\n");
        findings = sdscatprintf(findings, "%s|%s", list->items[i].key, list->items[i].name);
    }
    app->project_config_prompt(session_id, workdir, findings, app->project_config_prompt_ud);
    sdsfree(findings);
    edc_project_server_list_free(list);
    return true;
}

/* Adapter for the command layer's offer hook: it holds the app as user data and calls the real
 * offer with the right argument order. */
static bool app_project_config_offer(int64_t session_id, const char *workdir, void *ud)
{
    return edc_app_offer_project_config((struct edc_app *)ud, session_id, workdir);
}

bool edc_app_update_can_self_upgrade(const struct edc_app *app)
{
    if (!app || !edc_upgrade_supported())
        return false;
    sds exe = edc_platform_exe_path();
    sds home = edc_homedir();
    const bool ok = exe && home && edc_upgrade_detect_resolved(exe, home) == EDC_UPGRADE_METHOD_INSTALLER;
    sdsfree(exe);
    sdsfree(home);
    return ok;
}

/* ── Deferred upgrade operations ──────────────────────────────────────────
 * edc_upgrade_run_start/stop create and close libuv handles on app->runner->loop. Those
 * handles MUST be touched on the thread that owns the loop (the runner thread): the update
 * callback already runs there, but a user-initiated upgrade (and the tests) call from other
 * threads. Doing uv_async_init/uv_timer_init while the runner is inside uv_run corrupts the
 * loop's handle queue (ASan saw a heap-use-after-free between the caller's uv_async_init and
 * the runner's uv__finish_close). So every op is marshalled onto the runner thread.
 *
 * The op is self-contained and heap-owned; the scheduler app_op port consumes it, signals
 * the caller through its condvar, and frees it. A caller already on the runner thread runs
 * the op inline instead -- waiting there would self-deadlock (the runner cannot process the
 * message while it is blocked waiting for it). */
enum edc_app_op_kind
{
    EDC_APP_OP_START,
    EDC_APP_OP_STOP,
    EDC_APP_OP_PROJECT_DECISION,
};

struct edc_app_op
{
    enum edc_app_op_kind kind;
    struct edc_app *app;
    /* START args (borrowed/duplicated by the runner before any wait returns): */
    sds tag;
    sds cacert;
    sds dir;
    sds script_url;
    edc_upgrade_done_observer on_done;
    void *ud;
    /* STOP arg: the run to stop, handed over (no longer used by the caller). */
    struct edc_upgrade_run *run;

    /* PROJECT_DECISION args. */
    int64_t session_id;
    sds workdir;
    sds selected_keys; /* comma-separated "tool/name" keys, or "" for none */

    uv_mutex_t mu;
    uv_cond_t done;
    bool finished;
    bool result; /* START: whether the run was created */
};

static void app_upgrade_done(bool ok, const char *detail, void *ud);

/* Runs ONLY on the runner thread (called by the scheduler app_op port, or inline when the
 * caller already is the runner thread). The caller handles signalling/cleanup. */
static void app_op_execute(struct edc_app *app, struct edc_app_op *op)
{
    switch (op->kind)
    {
    case EDC_APP_OP_START:
        if (op->run == NULL && op->script_url)
        {
            struct edc_upgrade_run *run =
                edc_upgrade_run_start(&app->runner->loop, op->cacert, op->script_url, op->tag, op->dir,
                                      120000, app_upgrade_done, app);
            op->result = run != NULL;
            if (run)
            {
                app->upgrade = run;
                app->upgrade_done = op->on_done;
                app->upgrade_done_ud = op->ud;
            }
        }
        break;
    case EDC_APP_OP_STOP:
        if (op->run)
        {
            if (app->upgrade == op->run)
                app->upgrade = NULL;
            app->upgrade_done = NULL;
            app->upgrade_done_ud = NULL;
            edc_upgrade_run_stop(op->run);
        }
        break;
    case EDC_APP_OP_PROJECT_DECISION:
    {
        char idtext[32];
        snprintf(idtext, sizeof idtext, "%lld", (long long)op->session_id);
        struct edc_session *s = app->scheduler && app->scheduler->sessions
                                    ? edc_session_manager_find(app->scheduler->sessions, idtext)
                                    : NULL;
        if (s)
        {
            /* Re-discover so the decision JSON covers the same key set that was offered. */
            struct edc_project_server_list *discovered = edc_mcp_project_discover(op->workdir);
            int count = 0;
            sds *parts = sdssplitlen(op->selected_keys ? op->selected_keys : "", 
                                     sdslen(op->selected_keys ? op->selected_keys : ""), ",", 1, &count);
            const char **selected = count > 0 ? calloc((size_t)count + 1, sizeof(*selected)) : NULL;
            if (selected)
            {
                int n = 0;
                for (int i = 0; i < count; i++)
                    if (sdslen(parts[i]))
                        selected[n++] = parts[i];
                selected[n] = NULL;
            }
            char json[512];
            edc_project_decision_json(discovered, selected, json, sizeof json);
            edc_session_set_project_mcp_decision(s, json);
            /* Persist the decision immediately: "only asked once" survives a restart. */
            edc_state_store_flush(s, app->scheduler);
            /* Connect only the servers the user ticked, identified by their tool/name keys. */
            if (app->mcp_registry)
                edc_mcp_registry_attach_project_keys(app->mcp_registry, op->workdir, selected);
            free(selected);
            if (parts)
            {
                for (int i = 0; i < count; i++)
                    sdsfree(parts[i]);
                free(parts);
            }
            edc_project_server_list_free(discovered);
            op->result = true;
        }
        else
            log_warn("project config: session %lld no longer exists; decision dropped",
                     (long long)op->session_id);
        break;
    }
    }
    op->run = NULL;
}

/* Ownership: the op (strings, mutex, cond, struct) is owned by app_defer_op's caller and
 * released by app_defer_op on both paths. The scheduler port only executes the business and
 * signals; it never frees the op. */
static void app_op_free(struct edc_app_op *op)
{
    sdsfree(op->tag);
    sdsfree(op->cacert);
    sdsfree(op->dir);
    sdsfree(op->script_url);
    sdsfree(op->workdir);
    sdsfree(op->selected_keys);
    uv_cond_destroy(&op->done);
    uv_mutex_destroy(&op->mu);
    free(op);
}

/* Scheduler port: runs on the runner thread. Executes the op, then wakes the waiting caller
 * under op->mu; the caller frees the op after it observes `finished`. */
static void app_scheduler_op(struct edc_scheduler *sched, void *data)
{
    (void)sched;
    struct edc_app_op *op = data;
    if (!op)
        return;
    app_op_execute(op->app, op);
    uv_mutex_lock(&op->mu);
    op->finished = true;
    uv_cond_signal(&op->done);
    uv_mutex_unlock(&op->mu);
}

/* Post |op| to the runner thread and wait for its result. On the runner thread, run inline
 * (posting + waiting would self-deadlock). Returns the START result; STOP ignores it. */
static bool app_defer_op(struct edc_app *app, struct edc_app_op *op)
{
    uv_mutex_init(&op->mu);
    uv_cond_init(&op->done);
    op->finished = false;
    op->result = false;

    if (edc_actor_runner_is_on_thread(app->runner))
    {
        app_op_execute(app, op); /* inline: no wait needed, port not involved */
    }
    else
    {
        edc_actor_send(edc_scheduler_get_actor(app->scheduler),
                       edc_actor_msg_new(BC_ACTOR_MSG_APP_OP, NULL, NULL, op, NULL));
        uv_mutex_lock(&op->mu);
        while (!op->finished)
            uv_cond_wait(&op->done, &op->mu);
        uv_mutex_unlock(&op->mu);
    }

    bool result = op->result;
    app_op_free(op);
    return result;
}

bool edc_app_apply_project_mcp_decision(struct edc_app *app, int64_t session_id, const char *workdir,
                                        const char *selected_keys)
{
    if (!app || !app->runner || !workdir || !workdir[0])
        return false;
    struct edc_app_op *op = calloc(1, sizeof(*op));
    if (!op)
        return false;
    op->kind = EDC_APP_OP_PROJECT_DECISION;
    op->app = app;
    op->session_id = session_id;
    op->workdir = sdsnew(workdir);
    op->selected_keys = sdsnew(selected_keys ? selected_keys : "");
    /* Marshalled onto the runner thread: writing the session and flushing the DB must not race
     * the scheduler. The caller (UI thread) waits, as update_start does. */
    return app_defer_op(app, op);
}

int64_t edc_app_test_active_session_id(const struct edc_app *app)
{
    if (!app || !app->scheduler || !app->scheduler->sessions)
        return 0;
    struct edc_session *s = edc_session_manager_get_active(app->scheduler->sessions);
    return s ? s->session_id : 0;
}

bool edc_app_test_session_project_mcp_decision(const struct edc_app *app, int64_t session_id, char *buf, size_t cap)
{
    if (!app || !app->scheduler || !app->scheduler->sessions || !buf || cap == 0)
        return false;
    char idtext[32];
    snprintf(idtext, sizeof idtext, "%lld", (long long)session_id);
    struct edc_session *s = edc_session_manager_find(app->scheduler->sessions, idtext);
    if (!s)
        return false;
    const char *d = edc_session_get_project_mcp_decision(s);
    snprintf(buf, cap, "%s", d ? d : "");
    return true;
}

/* Clears the slot BEFORE reporting: the observer may start another upgrade at once. */
static void app_upgrade_done(bool ok, const char *detail, void *ud)
{
    struct edc_app *app = ud;
    if (!app)
        return;
    edc_upgrade_done_observer cb = app->upgrade_done;
    void *cb_ud = app->upgrade_done_ud;
    app->upgrade_done = NULL;
    app->upgrade_done_ud = NULL;
    app->upgrade = NULL;
    if (cb)
        cb(ok, detail, cb_ud);
}

bool edc_app_update_start(struct edc_app *app, const char *tag, edc_upgrade_done_observer on_done, void *ud)
{
    if (!app || !app->runner || !tag || !tag[0] || !on_done)
        return false;
    if (app->upgrade)
        return false;
    if (!edc_app_update_can_self_upgrade(app))
        return false;

    sds exe = edc_platform_exe_path();
    sds home = edc_homedir();
    struct edc_app_op *op = exe ? calloc(1, sizeof(*op)) : NULL;
    if (!op)
    {
        sdsfree(exe);
        sdsfree(home);
        return false;
    }
    op->kind = EDC_APP_OP_START;
    op->app = app;
    op->dir = exe ? edc_path_dirname(exe) : NULL;
    op->cacert =
        app->config && app->config->workspace ? edc_path_join(app->config->workspace, "ssl", "cacert.pem", NULL) : NULL;
    /* Pinned to |tag|, never a moving branch: the installer and the archive it verifies
     * then come from the same release. */
    op->tag = sdsnew(tag);
    op->script_url = sdscatprintf(sdsempty(),
                                  "https://raw.githubusercontent.com/edgeclaw-chat/edgeclaw/%s/tools/%s", tag,
                                  edc_upgrade_installer_filename());
    op->on_done = on_done;
    op->ud = ud;

    const bool started = app_defer_op(app, op); /* takes ownership of |op| on both paths */
    sdsfree(exe);
    sdsfree(home);
    return started;
}

/* The child process is killed if still running, so |on_done| may or may not fire. */
void edc_app_update_cancel(struct edc_app *app)
{
    if (!app || !app->runner || !app->upgrade)
        return;
    struct edc_app_op *op = calloc(1, sizeof(*op));
    if (!op)
        return;
    op->kind = EDC_APP_OP_STOP;
    op->app = app;
    op->run = app->upgrade; /* handed to the runner thread; cleared there under the op */
    app_defer_op(app, op);  /* takes ownership of |op| on both paths */
}

void edc_app_update_manual_hint(const struct edc_app *app, char *buf, size_t cap)
{
    (void)app;
    if (!buf || cap == 0)
        return;
    sds hint = edc_upgrade_manual_hint(NULL);
    snprintf(buf, cap, "%s", hint ? hint : "see https://github.com/edgeclaw-chat/edgeclaw/releases");
    sdsfree(hint);
}

struct edc_config *edc_app_config(const struct edc_app *app)
{
    return app ? app->config : NULL;
}

edc_actor_t *edc_app_channel_actor(const struct edc_app *app)
{
    return app ? app->channel_actor : NULL;
}

struct edc_app *edc_app_new(bool setup, int sandbox_override, int memo_extract_override, int mcp_override)
{
    sds edc_home = edc_config_resolve_bc_home();

    if (!edc_init_env(edc_home, setup))
    {
        log_error("Failed to initialize environment");
        sdsfree(edc_home);
        return NULL;
    }

    if (!edc_secret_init(false, edc_home))
    {
        log_error("Failed to initialize secret module");
        sdsfree(edc_home);
        return NULL;
    }

    struct edc_app *app = g_new0(struct edc_app, 1);
    /* NULL on a missing/corrupt config.json, or when the stored API key cannot be read. */
    app->config = edc_config_load(edc_home);

    if (!app->config)
    {
        log_error("Failed to load configuration (%s); aborting startup", edc_home);
        free(app);
        sdsfree(edc_home);
        return NULL;
    }

    if (sandbox_override >= 0)
        app->config->enable_sandbox = (sandbox_override != 0);

    /* Per-run override for the automatic session-memo extraction (--memo-extract /
     * --no-memo-extract). -1 keeps whatever config.json said (default off); never persisted. */
    if (memo_extract_override >= 0)
        app->config->memo_extract = (memo_extract_override != 0);
    /* Per-run MCP override (--no-mcp). -1 keeps config.json's mcp.enabled. */
    if (mcp_override >= 0)
        app->config->mcp_enabled = (mcp_override != 0);

    /* "Forced on" cannot be honoured without a backend: say so, do not pretend. */
    if (app->config->enable_sandbox && !edc_platform_has_sandbox())
    {
        log_warn("sandbox: forced on, but this platform has no sandbox backend; running with it OFF");
        app->config->enable_sandbox = false;
    }
    if (app->config->enable_sandbox)
    {
        edc_sandbox_init(app->config);
    }

    app->channel_actor = edc_channel_actor_new();
    app->llm_actor = edc_llm_actor_new(app->config);

    app->scheduler = edc_scheduler_new(app->config);

    if (!edc_scheduler_open(app->scheduler))
    {
        log_error("failed to open the scheduler session store");
        edc_app_free(app);
        return NULL;
    }

    edc_channel_actor_bind_scheduler(app->channel_actor, app->scheduler);
    edc_commands_bind_scheduler(app->scheduler);
    edc_commands_set_project_config_offer(app_project_config_offer, app);
    /* Deferred app ops (upgrade start/stop) must run on the runner thread so their libuv
     * handles are created/closed on the loop's owning thread. Installed before start. */
    app->scheduler->app_op = app_scheduler_op;

    edc_channel_actor_set_observer(app->channel_actor, edc_scheduler_get_actor(app->scheduler));

    app->runner = edc_actor_runner_new();
    edc_file_utils_init(&app->runner->loop);
    edc_actor_runner_add(app->runner, edc_scheduler_get_actor(app->scheduler));
    /* Wiring: each provider installs its own ports; the root only builds the objects. */
    edc_scheduler_services_start(app->scheduler);
    edc_actor_runner_add(app->runner, app->channel_actor);
    edc_actor_runner_add(app->runner, app->llm_actor);

    app->toolbox = edc_toolbox_new(app->config, edc_scheduler_get_actor(app->scheduler), app->channel_actor);
    app->toolbox_actor = edc_toolbox_actor_new(app->toolbox);
    edc_actor_runner_add(app->runner, app->toolbox_actor);

    edc_toolbox_actor_bind_scheduler(app->toolbox_actor, app->scheduler);
    edc_llm_request_bind_scheduler(app->scheduler, app->llm_actor, app->toolbox ? app->toolbox->schemas : NULL,
                                   app->toolbox ? app->toolbox->memory_schemas : NULL);

    edc_context_set_tool_section_provider(app_tool_section, app->toolbox);
    edc_llm_request_bind_group_tools(app_group_tools, app->toolbox);

    /* MCP registry: builds transports + clients from ~/.edgeclaw/mcp.json and registers their
     * tools into the toolbox. Created before the runner starts; its async replies are delivered
     * on the runner loop. A disabled/missing config yields NULL and no MCP tools. */
    {
        sds cacert = app->config->workspace
                         ? edc_path_join(app->config->workspace, "ssl", "cacert.pem", NULL)
                         : NULL;
        app->mcp_registry = edc_mcp_registry_new(&app->runner->loop, app->config, app->toolbox,
                                                 app->scheduler, cacert);
        edc_mcp_registry_set_global(app->mcp_registry);
        sdsfree(cacert);
    }

    if (app->config->update_check)
    {
        const char *current = app_update_current_version();
        if (!edc_semver_is_valid(current))
        {
            log_info("update check: off for this build (version '%s' is not a release)", current);
        }
        else
        {
            sds cacert =
                app->config->workspace ? edc_path_join(app->config->workspace, "ssl", "cacert.pem", NULL) : NULL;
            sds url = app_update_url();
            app->update_service = edc_update_service_start(&app->runner->loop, cacert, url, current,
                                                           app->config->update_allow_pre, app_update_delay_ms(),
                                                           EDC_UPDATE_POLL_INTERVAL_MS, app_update_found, app);
            sdsfree(url);
            sdsfree(cacert);
        }
    }
    else
    {
        log_info("update check: disabled in config.json (update_check=false)");
    }

    /* The release check is armed BEFORE this call: its uv_async_t/uv_timer_t handles must be
     * created on the loop's owning thread, so starting the loop first races with it and
     * corrupts handle state (ASan saw use-after-free in uv__run_closing_handles). */
    edc_actor_runner_start(app->runner);

    sdsfree(edc_home);
    return app;
}

bool edc_app_set_llm_config(struct edc_app *app, const char *api_url, const char *model, const char *api_key)
{
    if (!app || !app->config)
        return false;

    if (!edc_config_update_llm(app->config->edc_home, api_url, model, api_key))
        return false;

    struct llm_api_conf *c = &app->config->llm_api_conf;
    if (api_url && api_url[0])
    {
        sdsfree(c->api_url);
        c->api_url = sdsnew(api_url);
    }
    if (model && model[0])
    {
        sdsfree(c->model);
        c->model = sdsnew(model);
    }
    if (api_key && api_key[0])
    {
        sdsfree(c->api_key);
        c->api_key = sdsnew(api_key);
    }

    struct edc_llm_api_conf_update *u = calloc(1, sizeof(*u));
    if (!u)
        return true;
    u->api_url = api_url ? sdsnew(api_url) : NULL;
    u->model = model ? sdsnew(model) : NULL;
    u->api_key = api_key ? sdsnew(api_key) : NULL;
    edc_actor_send(app->llm_actor, edc_actor_msg_new(BC_ACTOR_MSG_LLM_SET_CONFIG, NULL, NULL, u,
                                                     (edc_actor_data_free_fn)edc_llm_api_conf_update_free));
    return true;
}

bool edc_app_complete_setup(struct edc_app *app, const char *api_url, const char *model, const char *api_key,
                            int context_window)
{
    if (!app || !app->config)
        return false;

    if (!edc_app_set_llm_config(app, api_url, model, api_key))
        return false;

    if (context_window > 0 && edc_config_update_context_window(app->config->edc_home, context_window))
        app->config->context_window = context_window;

    edc_config_set_onboarded(app->config, true);
    return true;
}

bool edc_app_mark_onboarded(struct edc_app *app)
{
    if (!app || !app->config)
        return false;
    return edc_config_set_onboarded(app->config, true);
}

bool edc_app_test_endpoint(struct edc_app *app, const char *api_url, const char *api_key, int timeout_ms, char *out,
                           size_t cap)
{
    if (!app || !app->config)
        return false;
    sds cacert = app->config->workspace ? edc_path_join(app->config->workspace, "ssl", "cacert.pem", NULL) : NULL;
    sds url = edc_url_chat_completions(api_url);
    bool ok = edc_endpoint_probe(cacert, url ? url : api_url, api_key, timeout_ms, out, cap);
    sdsfree(url);
    sdsfree(cacert);
    return ok;
}

void edc_app_shutdown(struct edc_app *app)
{
    if (!app || app->shutdown_done)
        return;

    /* Free MCP before the runner loop stops: transports close uv_async handles whose close
     * callbacks need the loop alive, and tools must be unregistered before the toolbox dies. */
    if (app->mcp_registry)
    {
        edc_mcp_registry_free(app->mcp_registry);
        edc_mcp_registry_set_global(NULL);
        app->mcp_registry = NULL;
    }

    edc_actor_runner_free(app->runner);
    app->runner = NULL;

    /* No actor can call a provider any more. Drop every process-wide slot before the
     * objects behind it are freed, so a second app cannot see a dangling binding. */
    edc_llm_request_unbind();
    edc_context_set_tool_section_provider(NULL, NULL);
    edc_commands_set_project_config_offer(NULL, NULL);

    if (app->channel_actor)
    {
        edc_channel_actor_free(app->channel_actor);
        app->channel_actor = NULL;
    }
    if (app->toolbox_actor)
    {
        edc_toolbox_actor_free(app->toolbox_actor);
        app->toolbox_actor = NULL;
    }
    if (app->llm_actor)
    {
        edc_llm_actor_free(app->llm_actor);
        app->llm_actor = NULL;
    }

    if (app->scheduler)
        edc_scheduler_close(app->scheduler);

    app->shutdown_done = true;
}

/* Destroy = persist: edc_app_shutdown() runs first. */
void edc_app_free(struct edc_app *app)
{
    if (!app)
        return;

    edc_update_service_stop(app->update_service);
    app->update_service = NULL;

    edc_app_update_cancel(app);

    edc_app_shutdown(app);

    edc_scheduler_free(app->scheduler);

    if (app->config)
        edc_config_free(app->config);
    if (app->toolbox)
        edc_toolbox_free(app->toolbox);

    /* The SQLite connection is a process-wide singleton owned by the state store, so nothing
     * above closes it. Leaving it open at exit loses more than the memory: the four fds
     * (db, -wal, -shm, lock) stay open, the WAL is never checkpointed back into the one file
     * that `edgeclaw db` inspects, and `PRAGMA optimize` never runs. Close it last, once every
     * consumer is gone; the call is idempotent and a no-op if the store was never opened. */
    /* The SQLite connection is a process-wide singleton owned by the state store: close it
     * last, once every consumer is gone. Idempotent; a no-op if never opened. */
    edc_state_store_close();

    edc_secret_cleanup();
    free(app);
}
