#include "edc_interp.h"
#include "edc_cmd_parse.h"
#include "edc_commands.h"
#include "edc_config.h"
#include "edc_scheduler.h"
#include "edc_session.h"
#include "edc_session_store.h"
#include "edc_session_manager.h"
#include "edc_shell.h"
#include "edc_string_utils.h"
#include "edc_task.h"
#include "edc_task_group.h"
#include "utlist_fix.h"

#include <cJSON.h>
#include <log.h>
#include <stdlib.h>
#include <string.h>

static bool stream_has_bad_quote(const edc_lex_out *toks)
{
    for (int i = 0; toks && i < toks->count; i++)
        if (toks->toks[i].kind == TK_BAD_QUOTED)
            return true;
    return false;
}

edc_in_kind edc_classify(const edc_lex_out *toks, sds *err)
{
    if (err)
        *err = NULL;
    if (!toks || toks->count == 0 || toks->toks[0].kind == TK_EOF)
        return EDC_IN_MESSAGE;

    const edc_tok *f = &toks->toks[0];
    if (f->kind == TK_SLASH_CMD)
        return EDC_IN_COMMAND; /* 命令层永不受开关影响 */
    if (f->kind == TK_SIGIL_LOCALSHELL)
        return EDC_IN_LOCALSHELL;

    if (f->kind == TK_BAD_QUOTED)
    {
        if (err)
            *err = edc_lex_unterminated_quote(f->value, f->begin + 1);
        return EDC_IN_MESSAGE;
    }

    if (toks->adjacent_quoted && !stream_has_bad_quote(toks))
    {
        if (err)
            *err = edc_lex_adjacent_quotes(toks->adjacent_at + 1);
        return EDC_IN_MESSAGE;
    }

    if (f->kind == TK_STRING && toks->mode == EDC_LEX_SHELL_ON)
        return EDC_IN_SHELL;

    if (f->kind == TK_SIGIL_NEWGROUP)
    {
        const edc_tok *n = (toks->count > 1) ? &toks->toks[1] : NULL;
        if (!n || n->kind == TK_EOF)
        {
            if (err)
                *err = sdsnew("`+` needs a quoted description, e.g. `+\"<text>\"`.");
            return EDC_IN_MESSAGE;
        }
        if (n->kind == TK_BAD_QUOTED)
        {
            if (err)
                *err = edc_lex_unterminated_quote(n->value, n->begin + 1);
            return EDC_IN_MESSAGE;
        }
        if (n->kind == TK_TEXT && n->value && (n->value[0] == '!' || n->value[0] == '/'))
        {
            if (err)
                *err = sdsnew("`+` is shell syntax and `/` / `!` are not -- a line is one or the other, "
                              "they do not combine.\n\nFor a task in a group of its own: "
                              "`/task new \"<description>\" --new-group`, `/prompt --new-group <name>` "
                              "or `/skill --new-group <name>`.");
            return EDC_IN_MESSAGE;
        }
        if (n->kind == TK_STRING && toks->mode == EDC_LEX_SHELL_ON)
            return EDC_IN_SHELL;
        return EDC_IN_MESSAGE;
    }
    return EDC_IN_MESSAGE;
}

static struct edc_task_group *shell_named_group(struct edc_session_manager *sm, struct edc_scheduler *sched,
                                                struct edc_session *session, const char *text, sds *err)
{
    *err = NULL;
    struct edc_task_group *g = edc_shell_resolve_named_group(sm, sched, session, text);
    if (!g)
    {
        *err = sdscatprintf(sdsempty(), "**No group** named `%s`.\n\nRun `/group list` to see them.", text);
        return NULL;
    }
    if (!edc_task_group_accepts_work(g))
    {
        *err = edc_task_group_unavailable_reason(g, "-g|--group");
        return NULL;
    }
    return g;
}

bool edc_interp_shell(struct edc_session_manager *sm, struct edc_scheduler *sched, struct edc_reply_to to,
                      struct edc_channel_message *message, const edc_ast *ast)
{
    struct edc_session *session = edc_session_store_resolve_session(sm, message->session_id);
    if (!session)
        return false;

    struct edc_task_group *group = session->foreground_group;
    if (!edc_task_group_accepts_work(group))
        group = NULL;
    if (ast->new_group)
        group = NULL;

    struct edc_task *prev = NULL;
    edc_task_dep_type dep = TASK_DEP_BARRIER;

    for (struct edc_ast_pipeline *p = ast->pipelines; p; p = p->next)
    {
        switch (p->chain)
        {
        case EDC_CHAIN_AND: dep = TASK_DEP_SEQUENCE; break;
        case EDC_CHAIN_OR: dep = TASK_DEP_UNLESS; break;
        case EDC_CHAIN_SEMI:
        default: dep = TASK_DEP_BARRIER; break;
        }
        for (struct edc_ast_stage *s = p->stages; s; s = s->next)
        {
            sds r_out = NULL, r_err = NULL;
            bool r_out_app = false, r_err_app = false;
            for (struct edc_ast_redir *r = s->redirs; r; r = r->next)
            {
                if (r->fd == 1)
                {
                    if (r_out)
                        sdsfree(r_out);
                    r_out = sdsdup(r->target);
                    r_out_app = r->append;
                }
                else if (r->fd == 2)
                {
                    if (r_err)
                        sdsfree(r_err);
                    r_err = sdsdup(r->target);
                    r_err_app = r->append;
                }
            }

            sds *vdeps = NULL;
            int vn = 0;
            sds stage_text = s->msg.text;
            sds processed = NULL;
            bool collected = false;
            if (s->has_var_refs)
            {
                sds verr = NULL;
                processed = edc_shell_collect_var_refs(sm, sched, s->msg.text, &vdeps, &vn, &verr);
                if (!processed)
                {
                    edc_commands_reply(to, verr ? verr : "bad task reference");
                    if (verr)
                        sdsfree(verr);
                    if (r_out)
                        sdsfree(r_out);
                    if (r_err)
                        sdsfree(r_err);
                    continue;
                }
                stage_text = processed;
                collected = vn > 0;
            }

            struct edc_cmd_task_opts opts;
            memset(&opts, 0, sizeof(opts));
            opts.input = processed ? processed : sdsdup(s->msg.text);
            opts.desc = edc_str_utf8_truncate(stage_text, EDC_TASK_DESC_MAX, true);
            opts.parts = s->msg.parts;
            opts.nparts = s->msg.nparts;
            opts.bg = ast->background || (message && message->scheduled_job);
            if (s->ndep > 0)
            {
                opts.dep_ids = malloc(sizeof(sds) * (size_t)s->ndep);
                for (int i = 0; i < s->ndep; i++)
                    opts.dep_ids[i] = sdsdup(s->deps[i]);
                opts.dep_count = s->ndep;
            }
            if (vn > 0)
            {
                const int base = opts.dep_count;
                opts.dep_ids = realloc(opts.dep_ids, sizeof(sds) * (size_t)(base + vn));
                for (int i = 0; i < vn; i++)
                    opts.dep_ids[base + i] = vdeps[i]; /* 所有权转移 */
                opts.dep_count = base + vn;
                free(vdeps);
                vdeps = NULL;
            }
            sds group_err = NULL;
            struct edc_task_group *stage_group = group;
            if (s->group)
            {
                stage_group = shell_named_group(sm, sched, session, s->group, &group_err);
                opts.leave_foreground = true;
            }

            struct edc_task_group *out_group = NULL;
            sds spawn_err = NULL;
            const struct edc_prev_dep link = {prev, dep};
            struct edc_task *task = NULL;
            if (group_err)
            {
                edc_commands_reply(to, group_err);
                sdsfree(group_err);
            }
            else
            {
                task = edc_shell_spawn_task(sm, sched, EDC_COMMANDS_CHANNEL, session, &opts, prev ? &link : NULL,
                                            stage_group, ast->new_group ? "+" : "task", &out_group, r_out,
                                            r_out_app, r_err, &spawn_err);
                if (spawn_err)
                {
                    edc_commands_reply(to, spawn_err);
                    sdsfree(spawn_err);
                }
                if (task)
                {
                    if (message)
                        edc_task_set_user_origin(task, message->mid, message->payload);
                    if (r_err_app)
                        task->redirect_stderr_append = true;
                    if (collected)
                        task->has_deferred_vars = 1;
                    edc_commands_announce_task(to, task);
                    if (out_group)
                        group = out_group;
                }
            }
            edc_cmd_task_opts_free(&opts);
            if (r_out)
                sdsfree(r_out);
            if (r_err)
                sdsfree(r_err);

            prev = task ? task : prev;
            dep = TASK_DEP_JOIN;
        }
    }
    return true;
}

static bool interp_message(struct edc_session_manager *sm, struct edc_scheduler *sched, struct edc_reply_to to,
                           struct edc_channel_message *message, const edc_ast *ast)
{
    return edc_shell_spawn_plain_task(sm, sched, to, message, &ast->message);
}

bool edc_interp(struct edc_session_manager *sm, struct edc_scheduler *sched, struct edc_reply_to to,
                struct edc_channel_message *message, const edc_ast *ast)
{
    if (!ast)
        return false;
    if (ast->kind == EDC_AST_MESSAGE)
        return interp_message(sm, sched, to, message, ast);
    return edc_interp_shell(sm, sched, to, message, ast);
}
