#include "edc_shell.h"
#include "edc_compat.h"
#include "edc_platform.h"
#include "edc_session_store.h"
#include "edc_actor.h"
#include "edc_channel_actor.h"
#include "edc_cmd_parse.h"
#include "edc_commands.h"
#include "edc_models.h"
#include "edc_scheduler.h"
#include "edc_session.h"
#include "edc_session_manager.h"
#include "edc_interp.h"
#include "edc_lex.h"
#include "edc_parse.h"
#include "edc_passes.h"
#include "edc_secret.h"
#include "edc_shell_env.h"
#include "edc_string_utils.h"
#include "edc_task.h"
#include "edc_task_group.h"
#include "utlist_fix.h"
#include <inttypes.h>
#include <errno.h>
#include <log.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static sds edc_shell_sandbox_paths_md(sds out, struct edc_config *conf)
{
    struct
    {
        const char *label;
        sds *paths;
    } sections[] = {
        {"read-write", conf->sandbox_rw_paths},
        {"read-only", conf->sandbox_ro_paths},
        {"denied (masked)", conf->sandbox_deny_paths},
    };

    for (size_t i = 0; i < sizeof(sections) / sizeof(sections[0]); i++)
    {
        out = sdscatprintf(out, "- **%s**\n", sections[i].label);
        bool any = false;
        for (int j = 0; sections[i].paths && sections[i].paths[j]; j++)
        {
            out = sdscatprintf(out, "  - `%s`\n", sections[i].paths[j]);
            any = true;
        }
        if (!any)
            out = sdscat(out, "  - _(none)_\n");
    }
    out = sdscat(out, "- **extra environment forwarded to subprocesses**\n");
    bool any_env = false;
    for (int j = 0; conf->sandbox_env_passthrough && conf->sandbox_env_passthrough[j]; j++)
    {
        out = sdscatprintf(out, "  - `%s`\n", conf->sandbox_env_passthrough[j]);
        any_env = true;
    }
    if (!any_env)
        out = sdscat(out, "  - _(none)_\n");
    return out;
}

static const char *edc_shell_provider_of_model(const char *model_id)
{
    if (!model_id)
        return NULL;
    size_t np = edc_models_provider_count();
    for (size_t i = 0; i < np; i++)
    {
        const char *pid = edc_models_provider_id(i);
        size_t nm = edc_models_model_count(pid);
        for (size_t j = 0; j < nm; j++)
        {
            const char *mid = edc_models_model_id_at(pid, j);
            if (mid && strcmp(mid, model_id) == 0)
                return pid;
        }
    }
    return NULL;
}

static sds edc_shell_append_provider_models(sds out, const char *pid, const char *current)
{
    size_t nm = edc_models_model_count(pid);
    for (size_t j = 0; j < nm; j++)
    {
        const char *mid = edc_models_model_id_at(pid, j);
        if (!mid || !edc_models_is_chat_model(mid))
            continue;
        struct edc_model_info f;
        edc_models_model_info(mid, &f);
        const char *mark = (current && strcmp(mid, current) == 0) ? " **(current)**" : "";
        if (f.name && f.name[0] && strcmp(f.name, mid) != 0)
            out = sdscatprintf(out, "- `%s` — %s%s · %" PRId64 " ctx\n", mid, f.name, mark, f.context);
        else
            out = sdscatprintf(out, "- `%s`%s · %" PRId64 " ctx\n", mid, mark, f.context);
    }
    return out;
}

sds edc_shell_whoami_text(struct edc_config *cfg, struct edc_session_manager *sm)
{
    struct edc_session *sess = edc_session_manager_get_active(sm);
    struct edc_task_group *fg = edc_scheduler_get_foreground(sess);
    struct edc_task *active = sess ? sess->active_task : NULL;
    sds out = sdscatprintf(sdsempty(),
                           "## Whoami\n\n"
                           "- **session**: `%s`\n"
                           "- **model**: `%s`\n",
                           sess ? edc_session_get_name(sess) : "none",
                           cfg->llm_api_conf.model ? cfg->llm_api_conf.model : "default");
    if (fg)
    {
        struct edc_task *leader = fg->leader;
        out = sdscatprintf(out, "- **foreground group**: `%s` · %d tasks\n", edc_id_str(fg->group_id),
                           fg->member_count);
        out = sdscatprintf(out, "  - **leader**: `%s`%s%s\n", leader ? edc_id_str(leader->task_id) : "?",
                           (leader && *leader->description) ? " — " : "",
                           (leader && *leader->description) ? leader->description : "");
        out = sdscatprintf(out, "  - **active**: `%s`%s%s\n", active ? edc_id_str(active->task_id) : "none",
                           (active && *active->description) ? " — " : "",
                           (active && *active->description) ? active->description : "");
    }
    else
    {
        out = sdscat(out, "- **foreground group**: _(none)_\n");
    }
    return out;
}

sds edc_shell_model_text(struct edc_config *cfg)
{
    const char *cur = cfg->llm_api_conf.model;
    const char *pid = edc_shell_provider_of_model(cur);
    sds out = sdscatprintf(sdsempty(), "**Model** — `%s`\n", cur ? cur : "default");
    if (pid)
    {
        out = sdscatprintf(out, "\n`%s` models:\n", pid);
        out = edc_shell_append_provider_models(out, pid, cur);
    }
    else
    {
        out = sdscat(out, "\n_(the current model is not in the catalog; `/model <id>` sets one)_\n");
    }
    out = sdscat(out, "\n`/model <id>` switches · `/model search <q>` searches all providers.");
    return out;
}

sds edc_shell_model_search_text(const char *query)
{
    const char *q = query ? query : "";
    sds out = sdscatprintf(sdsempty(), "**Model search** — `%s`\n", q);
    size_t np = edc_models_provider_count();
    size_t hits = 0;
    for (size_t i = 0; i < np; i++)
    {
        const char *pid = edc_models_provider_id(i);
        size_t nm = edc_models_model_count(pid);
        for (size_t j = 0; j < nm && hits < 40; j++)
        {
            const char *mid = edc_models_model_id_at(pid, j);
            if (!mid || !edc_models_is_chat_model(mid) || !edc_models_model_matches(mid, q))
                continue;
            struct edc_model_info f;
            edc_models_model_info(mid, &f);
            if (f.name && f.name[0] && strcmp(f.name, mid) != 0)
                out = sdscatprintf(out, "- `%s` — %s (%s) · %" PRId64 " ctx\n", mid, f.name, pid, f.context);
            else
                out = sdscatprintf(out, "- `%s` (%s) · %" PRId64 " ctx\n", mid, pid, f.context);
            hits++;
        }
    }
    if (hits == 0)
        out = sdscat(out, "_(no chat model matches)_");
    else if (hits >= 40)
        out = sdscat(out, "… (more; narrow the query)");
    return out;
}

sds edc_shell_sandbox_text(struct edc_config *conf)
{
    const char *state = conf->enable_sandbox ? "on"
                        : edc_platform_has_sandbox() ? "off"
                                                     : "off (not supported on this platform)";
    sds reply = sdscatprintf(sdsempty(), "## Sandbox `%s`\n\n", state);
    reply = edc_shell_sandbox_paths_md(reply, conf);
    reply = sdscat(reply, "\nManage: `/sandbox add-rw|add-ro <dir>` · `/sandbox add-deny <dir|file>` · "
                          "`/sandbox rm-rw|rm-ro|rm-deny <path>` · `/sandbox add-env|rm-env <NAME>`\n");
    return reply;
}

bool edc_shell_handle_builtin(struct edc_config *cfg, struct edc_session_manager *sm, struct edc_reply_to to,
                              const struct edc_ast_cmd *cmd)
{
    if (!cmd || !cmd->name)
        return false;

    if (strcmp(cmd->name, "whoami") == 0)
    {
        sds out = edc_shell_whoami_text(cfg, sm);
        edc_commands_reply(to, out);
        sdsfree(out);
        return true;
    }
    if (strcmp(cmd->name, "model") == 0)
    {
        sds argtext = sdsempty();
        for (int i = 0; i < cmd->argc; i++)
        {
            if (i > 0)
                argtext = sdscat(argtext, " ");
            argtext = sdscatsds(argtext, cmd->argv[i]);
        }
        const char *arg = argtext;

        if (*arg == '\0')
        {
            sds out = edc_shell_model_text(cfg);
            edc_commands_reply(to, out);
            sdsfree(out);
        }
        else if (strncmp(arg, "search ", 7) == 0)
        {
            const char *q = arg + 7;
            while (*q == ' ' || *q == '\t')
                q++;
            sds out = edc_shell_model_search_text(q);
            edc_commands_reply(to, out);
            sdsfree(out);
        }
        else
        {
            if (cfg->llm_api_conf.model)
                sdsfree(cfg->llm_api_conf.model);
            cfg->llm_api_conf.model = sdsdup(arg);
            struct edc_model_info f;
            if (edc_models_model_info(arg, &f) && f.context > 0)
            {
                cfg->context_window = (int)f.context;
                edc_config_update_context_window(cfg->edc_home, (int)f.context);
            }
            edc_config_update_llm(cfg->edc_home, NULL, arg, NULL);
            sds reply = sdscatprintf(sdsempty(), "**Model** — set to `%s`.", cfg->llm_api_conf.model);
            edc_commands_reply(to, reply);
            sdsfree(reply);
        }
        sdsfree(argtext);
        return true;
    }
    if (strcmp(cmd->name, "encrypt") == 0)
    {
        if (!cfg)
        {
            edc_commands_reply(to, "**Encrypt** — config not ready");
            return true;
        }

        sds msg = NULL;
        if (!edc_secret_enable_encryption(cfg->edc_home, &msg))
        {
            sds reply = sdscatprintf(sdsempty(), "**Encrypt** — %s",
                                     msg ? msg : "cannot enable encryption");
            edc_commands_reply(to, reply);
            sdsfree(reply);
            if (msg)
                sdsfree(msg);
            return true;
        }
        if (msg)
            sdsfree(msg);

        const char *key = cfg->llm_api_conf.api_key;
        bool rewrote = false;
        if (key && key[0])
            rewrote = edc_config_update_llm(cfg->edc_home, cfg->llm_api_conf.api_url, cfg->llm_api_conf.model, key);

        sds reply = sdsnew("**Encrypt** — encryption is ON; the passphrase is required at every launch.\n");
        if (!key || !key[0])
            reply = sdscat(reply, "\nNo API key is stored yet — `/connect` will store the next one encrypted.");
        else if (rewrote)
            reply = sdscat(reply, "\nThe stored API key is now encrypted in `config.json`.");
        else
            reply = sdscat(reply, "\n**The stored key could NOT be re-encrypted** (see the log); it is still in "
                                  "the clear — re-enter it with `/connect`.");
        edc_commands_reply(to, reply);
        sdsfree(reply);
        return true;
    }
    if (strcmp(cmd->name, "sandbox") == 0)
    {
        const char *verb = (cmd->argc > 0) ? cmd->argv[0] : "";
        const char *rest = (cmd->argc > 1) ? cmd->argv[1] : "";
        const int nargs = cmd->argc;

        struct edc_config *conf = cfg;

        if (*verb == '\0')
        {
            sds reply = edc_shell_sandbox_text(conf);
            edc_commands_reply(to, reply);
            sdsfree(reply);
        }
        else if (strcmp(verb, "on") == 0 || strcmp(verb, "off") == 0)
        {
            bool enable = strcmp(verb, "on") == 0;
            const bool supported = edc_platform_has_sandbox();
            bool saved = edc_config_set_sandbox_enabled(cfg, enable);
            const char *why = "";
            if (!saved)
                why = (enable && !supported) ? " (not supported on this platform)"
                                             : " (not persisted: config.json write failed)";
            sds reply = sdscatprintf(sdsempty(), "**Sandbox** `%s`%s", enable ? "on" : "off", why);
            edc_commands_reply(to, reply);
            sdsfree(reply);
            log_info("/sandbox: filesystem sandbox %s (persisted=%d)", enable ? "enabled" : "disabled", saved);
        }
        else if (strcmp(verb, "list") == 0)
        {
            sds reply = edc_shell_sandbox_paths_md(sdsempty(), conf);
            edc_commands_reply(to, reply);
            sdsfree(reply);
        }
        else if (strcmp(verb, "add-env") == 0 || strcmp(verb, "rm-env") == 0)
        {
            bool add = strcmp(verb, "add-env") == 0;
            if (nargs != 2)
            {
                edc_commands_reply(to, "Usage: /sandbox add-env|rm-env <ENV_NAME>");
            }
            else
            {
                sds msg = NULL;
                bool ok = edc_config_set_sandbox_env_passthrough(cfg, rest, add, &msg);
                if (ok)
                    edc_shell_env_set_extra((char **)cfg->sandbox_env_passthrough);
                sds reply = ok
                    ? sdscatprintf(sdsempty(), "**Sandbox** — %s env passthrough: `%s`",
                                   add ? "added" : "removed", rest)
                    : sdscatprintf(sdsempty(), "**Sandbox** — cannot %s env `%s`: %s", add ? "add" : "remove", rest,
                                   msg ? msg : "unknown error");
                edc_commands_reply(to, reply);
                sdsfree(reply);
                if (msg)
                    sdsfree(msg);
            }
        }
        else if (strcmp(verb, "add-rw") == 0 || strcmp(verb, "rm-rw") == 0 || strcmp(verb, "add-ro") == 0 ||
                 strcmp(verb, "rm-ro") == 0 || strcmp(verb, "add-deny") == 0 || strcmp(verb, "rm-deny") == 0)
        {
            edc_sandbox_path_kind kind = strstr(verb, "-rw")   ? EDC_SANDBOX_PATH_RW
                                         : strstr(verb, "-ro") ? EDC_SANDBOX_PATH_RO
                                                               : EDC_SANDBOX_PATH_DENY;
            const char *klabel = (kind == EDC_SANDBOX_PATH_RW) ? "rw" : (kind == EDC_SANDBOX_PATH_DENY) ? "deny" : "ro";
            bool add = (strncmp(verb, "add-", 4) == 0);
            if (nargs != 2)
            {
                edc_commands_reply(to, "Usage: /sandbox add-rw|add-ro <dir> | add-deny <dir|file> | "
                                       "rm-rw|rm-ro|rm-deny <dir|file> (quote a path that contains "
                                       "spaces)");
            }
            else
            {
                sds msg = NULL;
                bool ok = edc_config_set_sandbox_path(cfg, rest, kind, add, &msg);
                sds reply;
                if (ok)
                    reply = sdscatprintf(sdsempty(), "**Sandbox** — %s %s path: `%s`", add ? "added" : "removed",
                                         klabel, rest);
                else
                    reply = sdscatprintf(sdsempty(), "**Sandbox** — cannot %s `%s`: %s", add ? "add" : "remove", rest,
                                         msg ? msg : "unknown error");
                edc_commands_reply(to, reply);
                sdsfree(reply);
                if (msg)
                    sdsfree(msg);
            }
        }
        else
        {
            edc_commands_reply(to,
                               "Usage: /sandbox [on|off|list] | add-rw|add-ro|add-deny|rm-rw|rm-ro|rm-deny <dir> | "
                               "add-env|rm-env <NAME>");
        }

        return true;
    }
    if (strcmp(cmd->name, "shell") == 0)
    {
        const char *arg = (cmd->argc > 0) ? cmd->argv[0] : "";
        sds reply;
        if (*arg == '\0')
        {
            reply = sdscatprintf(sdsempty(),
                                 "## Shell-like syntax `%s`\n\n"
                                 "The sigils `+<desc>` (open a new group) and `!<cmd>` (run a local shell "
                                 "command), and the operators `|` `;` `&` `>` `>>` `2>` — no `<`\n"
                                 "(it is `@file`'s job now).\n\n"
                                 "On (the default), a line that begins with a quote or the `+` sigil is "
                                 "parsed; every other line is one task description, verbatim. Off, that "
                                 "is true of every line, the quoted and `+` forms included.\n\n"
                                 "Toggle: `/shell on|off` (persisted to config.json).\n",
                                 cfg->shell_syntax ? "on" : "off");
        }
        else if (strcmp(arg, "on") == 0 || strcmp(arg, "off") == 0)
        {
            bool enable = strcmp(arg, "on") == 0;
            bool saved = edc_config_set_shell_syntax(cfg, enable);
            reply = sdscatprintf(sdsempty(), "**Shell-like syntax** — `%s`%s", enable ? "on" : "off",
                                 saved ? "" : " (not persisted: config.json write failed)");
            log_info("/shell: shell-like syntax %s (persisted=%d)", enable ? "enabled" : "disabled", saved);
        }
        else
        {
            reply = sdsnew("Usage: `/shell [on|off]`");
        }
        edc_commands_reply(to, reply);
        sdsfree(reply);
        return true;
    }
    return false;
}

struct edc_task_group *edc_shell_resolve_named_group(struct edc_session_manager *sm, struct edc_scheduler *sched,
                                                     struct edc_session *session, const char *text)
{
    if (!session || !text || !*text)
        return NULL;
    const int64_t id = (int64_t)strtoll(text, NULL, 10);
    if (id <= 0)
        return NULL;

    struct edc_task_group *group = edc_session_find_group(session, id);
    if (group)
        return group;

    struct edc_session *owner = NULL;
    struct edc_task *task = edc_session_store_resolve_task(sm, sched, id, &owner);
    if (!task || !owner || !task->group)
        return NULL;
    return edc_session_find_group(owner, task->group_id);
}

struct edc_task *edc_shell_spawn_task(struct edc_session_manager *sm, struct edc_scheduler *sched,
                                      edc_channel_type channel_type, struct edc_session *session,
                                      struct edc_cmd_task_opts *opts,
                                      const struct edc_prev_dep *prev, struct edc_task_group *target_group,
                                      const char *reply_prefix, struct edc_task_group **out_group,
                                      sds redirect_stdout, bool redirect_append, sds redirect_stderr,
                                      sds *out_error)
{
    if (out_error)
        *out_error = NULL;

    if (!opts->input || sdslen(opts->input) == 0)
    {
        if (out_error)
            *out_error =
                sdsnew("A task needs an input — write `@<desc>` or `<desc>` (flags alone do not create a task).");
        return NULL;
    }

    struct edc_task **deps = NULL;
    if (opts->dep_count > 0)
    {
        deps = calloc((size_t)opts->dep_count, sizeof(*deps));
        for (int i = 0; i < opts->dep_count; i++)
        {
            deps[i] = edc_session_store_resolve_task(sm, sched, (int64_t)strtoll(opts->dep_ids[i], NULL, 10), NULL);
            if (!deps[i])
            {
                if (out_error)
                    *out_error = sdscatprintf(sdsempty(), "Task not found: `%s`", opts->dep_ids[i]);
                free(deps);
                return NULL;
            }
        }
    }

    struct edc_task_spec spec;
    memset(&spec, 0, sizeof(spec));
    spec.desc = (opts->desc && sdslen(opts->desc) > 0) ? opts->desc : "New task";
    spec.channel_type = channel_type;
    spec.input = opts->input;
    spec.parts = opts->parts;
    spec.nparts = opts->nparts;
    spec.deps = deps;
    spec.dep_count = (size_t)opts->dep_count;
    if (prev)
    {
        spec.prev = prev->task;
        spec.prev_type = prev->type;
    }
    spec.take_foreground = !opts->bg && !opts->leave_foreground;
    spec.background = opts->bg;
    if (target_group)
    {
        spec.place = EDC_TASK_PLACE_GROUP;
        spec.group_id = target_group->group_id;
    }
    else
    {
        spec.place = EDC_TASK_PLACE_NEW_GROUP;
    }

    struct edc_task *task = edc_scheduler_task_create(sched, session, &spec);
    free(deps);
    deps = NULL;
    if (!task)
        return NULL;

    if (redirect_stdout)
    {
        task->redirect_stdout = sdsdup(redirect_stdout);
        task->redirect_append = redirect_append;
    }
    if (redirect_stderr)
        task->redirect_stderr = sdsdup(redirect_stderr);

    struct edc_task_group *group = task->group;

    log_info("%s created task=%s group=%s%s%s%s%s", reply_prefix, edc_id_str(task->task_id),
             group ? edc_id_str(group->group_id) : "-", opts->bg ? " [bg]" : "", opts->dep_count > 0 ? " [chained]" : "",
             prev ? (prev->type == TASK_DEP_JOIN ? " [pipe]" : " [ordered]") : "",
             redirect_stdout ? (redirect_append ? " (>> redirect)" : " (> redirect)") : "");

    log_info("%s spawn: task=%s state=%s deps_total=%zu input='%s'", reply_prefix, edc_id_str(task->task_id),
             edc_task_state_str(task), task->deps_total, opts->input);

    if (out_group)
        *out_group = group;

    return task;
}

static bool edc_shell_all_digits(const char *s, size_t n)
{
    if (n == 0)
        return false;
    for (size_t i = 0; i < n; i++)
        if (s[i] < '0' || s[i] > '9')
            return false;
    return true;
}

sds edc_shell_collect_var_refs(struct edc_session_manager *sm, struct edc_scheduler *sched, const char *input,
                               sds **out_deps, int *out_dep_count,
                               sds *out_error)
{
    sds result = sdsempty();
    *out_deps = NULL;
    *out_dep_count = 0;
    *out_error = NULL;

    const char *p = input;

    while (*p)
    {
        if (p[0] != '{' || p[1] != '{')
        {
            result = sdscatlen(result, p, 1);
            p++;
            continue;
        }

        const char *close = strstr(p + 2, "}}");
        if (!close)
        {
            result = sdscatlen(result, "{{", 2);
            p += 2;
            continue;
        }
        const char *after = close + 2;
        sds body = sdsnewlen(p + 2, (size_t)(close - (p + 2)));

        if (edc_shell_all_digits(body, sdslen(body)))
        {
            struct edc_task *t = edc_session_store_resolve_task(sm, sched, (int64_t)strtoll(body, NULL, 10), NULL);
            if (!t)
            {
                *out_error = sdscatprintf(sdsempty(), "{{%s}}: task not found", body);
                sdsfree(body);
                sdsfree(result);
                return NULL;
            }
            (*out_dep_count)++;
            *out_deps = realloc(*out_deps, (size_t)*out_dep_count * sizeof(sds));
            (*out_deps)[*out_dep_count - 1] = sdsdup(body);
            result = sdscatprintf(result, "{{%s}}", body);
        }
        else
        {
            result = sdscatprintf(result, "{{%s}}", body);
        }
        sdsfree(body);
        p = after;
    }

    return result;
}

bool edc_shell_spawn_plain_task(struct edc_session_manager *sm, struct edc_scheduler *sched,
                                struct edc_reply_to to, struct edc_channel_message *message,
                                const struct edc_msg_payload *payload)
{
    struct edc_session *session = edc_session_store_resolve_session(sm, message->session_id);

    struct edc_task_group *group = session ? session->foreground_group : NULL;
    if (!edc_task_group_accepts_work(group))
        group = NULL;

    if (message && message->place_group_id > 0 && session)
    {
        struct edc_task_group *pinned = edc_session_find_group(session, message->place_group_id);
        if (edc_task_group_accepts_work(pinned))
        {
            group = pinned;
        }
        else
        {
            struct edc_session *active = edc_session_manager_get_active(sm);
            if (active)
            {
                session = active;
                group = active->foreground_group;
            }
            if (!edc_task_group_accepts_work(group))
                group = NULL;
        }
    }

    const char *text = (payload && payload->text) ? payload->text : "";

    struct edc_cmd_task_opts opts;
    memset(&opts, 0, sizeof(opts));
    opts.bg = (message && message->scheduled_job);
    opts.input = sdsnew(text);
    if (payload)
    {
        opts.parts = payload->parts;
        opts.nparts = payload->nparts;
    }
    opts.desc = edc_str_utf8_truncate(message->task_desc ? message->task_desc : text, EDC_TASK_DESC_MAX, true);

    struct edc_task_group *out_group = NULL;
    sds spawn_err = NULL;
    struct edc_task *task = edc_shell_spawn_task(sm, sched, EDC_COMMANDS_CHANNEL, session, &opts, NULL, group, "task",
                                                 &out_group, NULL, false, NULL, &spawn_err);
    if (spawn_err)
    {
        edc_commands_reply(to, spawn_err);
        sdsfree(spawn_err);
    }
    if (task)
    {
        if (message)
            edc_task_set_user_origin(task, message->mid, message->payload);
        edc_commands_announce_task(to, task);
    }

    edc_cmd_task_opts_free(&opts);
    return true;
}

static bool edc_run_passes_and_interp(struct edc_session_manager *sm, struct edc_scheduler *sched,
                                     struct edc_reply_to to, struct edc_channel_message *message, edc_ast *ast)
{
    struct edc_session *session = edc_session_store_resolve_session(sm, message->session_id);
    struct edc_pass_ctx ctx = {
        .conf = sched ? sched->config : NULL,
        .sm = sm,
        .sched = sched,
        .workdir = session ? edc_session_get_workdir(session) : NULL,
    };

    sds perr = NULL;
    const bool ok = edc_passes_run(&ctx, ast, &perr);
    if (!ok)
    {
        edc_commands_reply(to, perr ? perr : "input rejected");
        if (perr)
            sdsfree(perr);
        edc_ast_free(ast);
        return true; /* 已回话：这条输入处理完毕 */
    }

    const bool handled = edc_interp(sm, sched, to, message, ast);
    edc_ast_free(ast);
    return handled;
}

bool edc_shell_execute(struct edc_session_manager *sm, struct edc_scheduler *sched, struct edc_reply_to to,
                       struct edc_channel_message *message)
{
    if (!message || !message->content || sdslen(message->content) == 0)
        return false;

    const bool shell_on = sched && sched->config && sched->config->shell_syntax;

    edc_lex_out toks;
    if (!edc_lex(message->content, shell_on ? EDC_LEX_SHELL_ON : EDC_LEX_SHELL_OFF, &toks))
        return false;

    sds cerr = NULL;
    const edc_in_kind kind = edc_classify(&toks, &cerr);
    if (cerr)
    {
        edc_commands_reply(to, cerr);
        sdsfree(cerr);
        edc_lex_out_free(&toks);
        return true;
    }

    if (kind == EDC_IN_SHELL)
    {
        edc_ast ast;
        sds perr = NULL;
        const bool ok = edc_parse(&toks, &ast, &perr);
        edc_lex_out_free(&toks);
        if (!ok)
        {
            edc_commands_reply(to, perr ? perr : "syntax error");
            if (perr)
                sdsfree(perr);
            return true;
        }
        return edc_run_passes_and_interp(sm, sched, to, message, &ast);
    }

    if (toks.saw_disabled)
        edc_commands_reply(to, "Shell-like syntax is off (`/shell on`) — this line went to the model "
                               "as a message, not to the shell layer.");
    edc_lex_out_free(&toks);

    edc_ast ast;
    memset(&ast, 0, sizeof(ast));
    ast.kind = EDC_AST_MESSAGE;
    ast.message.text = sdsdup(message->content);
    return edc_run_passes_and_interp(sm, sched, to, message, &ast);
}
