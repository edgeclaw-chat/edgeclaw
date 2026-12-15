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

/* ── 分类：**纯 token 函数**（§2 的提交点）─────────────────────────────
 *
 * 只读 token 流：命中即定、不回退。**不读源字节** —— 如果某个判断在 token 里表达不出来，
 * 那是 token 模型缺东西（`fully_quoted` 曾把"以引号开头"和"是一个闭合引号区"揉在一起，
 * 于是"引号没闭合"两不沾，分类器只能回头读字节；现在它有自己的 token：`TK_BAD_QUOTED`）。
 *
 * 两个不同的问题，分别有各自的数据源（2026-10-22 拆开）：
 *   - **这词是引号串吗** → token 种类（`TK_STRING`），纯词法。
 *   - **引号在这里算语法吗** → `toks->mode`，词法器的开关。
 * 挤在一个 `fully_quoted` 里时，关闭开关就必须把 flag 关掉，于是"是引号串"也就丢了。 */
/* 流里有没有未闭合的引号块（任意位置，不只第一个 token）。
 *
 * 相邻引号区的判定要用到它：`+\"\"\"a \"b\"` 会被切成 空串 / `a ` / `b` / BAD_QUOTED，
 * 于是"两段引号紧挨着"（前两个）和"这句话没说完"（最后一个）同时成立。后者才是
 * 用户要修的那件事，所以它优先。 */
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
        return EDC_IN_MESSAGE; /* Ⓒ 空输入：调用方什么也不做 */

    const edc_tok *f = &toks->toks[0];
    if (f->kind == TK_SLASH_CMD)
        return EDC_IN_COMMAND; /* 命令层永不受开关影响 */
    if (f->kind == TK_SIGIL_LOCALSHELL)
        return EDC_IN_LOCALSHELL;

    /* 行首开了引号却没闭合：已提交到 shell 行，是语法错误，不是消息。 */
    if (f->kind == TK_BAD_QUOTED)
    {
        if (err)
            *err = edc_lex_unterminated_quote(f->value, f->begin + 1);
        return EDC_IN_MESSAGE;
    }

    /* 两个引号区紧挨着（"a""b" / "a"'b'）：一个操作数只能有一对引号，它们不合并。
     * 不在这里说的话，shell 行只会给出"第二段落进选项区"那种症状描述，而命令行那侧
     * 更糟：会静默变成两个 argv（见 edc_commands_parse_line 的同一条检查）。
     *
     * 放在**未闭合引号之后**：一个没闭合的引号块也会留下"第二个引号区"的痕迹
     * （+"""a "b"），但"这句话没说完"才是用户要修的那件事。 */
    if (toks->adjacent_quoted && !stream_has_bad_quote(toks))
    {
        if (err)
            *err = edc_lex_adjacent_quotes(toks->adjacent_at + 1);
        return EDC_IN_MESSAGE;
    }

    /* 行首就是一个引号串 ⇒ 这是一条 shell 行 —— 但**只在开关打开时**。TK_STRING 是
     * 词法事实（"这词是闭合引号区"），"引号算语法"是模式的事：开关关掉时引号只定边界，
     * `"a" | "b"` 是一条普通消息。所以两件事各问各的，不再挤在一个 flag 里。 */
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
        /* Ⓐ `+!cmd` / `+/task …`：两层语法不组合（token 的 value 里看得见）。 */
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
        return EDC_IN_MESSAGE; /* ① `+foo`（有内容、不是引号）→ 消息 */
    }
    return EDC_IN_MESSAGE;
}

/* `-g/--group <id>` names an EXISTING group. Resolve it into the ONE placement value
 * the spawn layer understands (target_group), while the AST walk still has the session.
 * The old AST executor did exactly this lookup (edc_shell_ast.c); the flex/bison
 * rewrite (ce5224b7) replaced it with a text copy into opts.group_id, which nobody
 * consumed -- the option parsed and did nothing. There are no two ways to say "which
 * group": the caller resolves the name to a pointer, edc_shell_spawn_task only sees
 * that pointer. A bad id is a refusal, never a silent fall-back to the group in front.
 *
 * The name may be a group id (its leader's task id) or ANY task id in that group
 * (edc_shell_resolve_named_group). One lookup shared with /task new and /prompt --group.
 *
 * Usability is decided by ONE predicate shared with /task new and /prompt --group
 * (edc_task_group_accepts_work / _unavailable_reason): system / orphaned / archived /
 * empty groups all refuse new work, with one wording source. */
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
        group = NULL; /* `+`：新组（首个任务会成为 leader） */

    struct edc_task *prev = NULL;
    edc_task_dep_type dep = TASK_DEP_BARRIER;

    for (struct edc_ast_pipeline *p = ast->pipelines; p; p = p->next)
    {
        /* pipeline 之间，算符决定边的"种类"（都只等、不注入）：
         *   `;`  -> BARRIER  源怎么结束都放行（shell 的 `;`）
         *   `&&` -> SEQUENCE 只有成功才继续，源失败/被停就级联取消后件、边保留
         *   `||` -> UNLESS   反过来：源成功就跳过（取消）后件，源失败/被停就放行 */
        switch (p->chain)
        {
        case EDC_CHAIN_AND: dep = TASK_DEP_SEQUENCE; break;
        case EDC_CHAIN_OR: dep = TASK_DEP_UNLESS; break;
        case EDC_CHAIN_SEMI:
        default: dep = TASK_DEP_BARRIER; break;
        }
        for (struct edc_ast_stage *s = p->stages; s; s = s->next)
        {
            /* 重定向：按 fd 收，同 fd 后写覆盖（shell 的 last-wins）。 */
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

            /* `{{…}}` 任务引用：**按 stage 顺序**收集（前一个 stage 的任务已存在）。
             * 词法器只在双引号区里标记，所以这里用 has_var_refs 就够了。收集器会同时
             * 校验引用、把任务 id 变成依赖边。 */
            sds *vdeps = NULL;
            int vn = 0;
            sds stage_text = s->msg.text;
            sds processed = NULL;
            bool collected = false; /* 真的收集到了引用（≠ 文本里有 `{{`） */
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
                    continue; /* 这一条 stage 不建任务，其余照旧 */
                }
                stage_text = processed;
                collected = vn > 0;
            }

            struct edc_cmd_task_opts opts;
            memset(&opts, 0, sizeof(opts));
            opts.input = processed ? processed : sdsdup(s->msg.text); /* processed 的所有权给 opts */
            opts.desc = edc_str_utf8_truncate(stage_text, EDC_TASK_DESC_MAX, true);
            /* pass 追加的消息（借用；AST 活到解释结束）。解释器不知道它们是什么。 */
            opts.parts = s->msg.parts;
            opts.nparts = s->msg.nparts;
            /* 链尾 `&` 作用整条链的每个 stage（⑨）。A fired scheduler job is always
             * background too, even if its message happened to parse as shell syntax. */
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
            /* Resolve the group BEFORE spawning: this stage's `-g/--group` overrides
             * the walk's group. Everything downstream sees only a target_group pointer. */
            sds group_err = NULL;
            struct edc_task_group *stage_group = group;
            if (s->group)
            {
                stage_group = shell_named_group(sm, sched, session, s->group, &group_err);
                /* The group is now target_group. The only remaining fact is a FOREGROUND
                 * policy: an explicitly named group leaves the front alone, but still
                 * queues there (background stays false unless the line ended with `&`). */
                opts.leave_foreground = true;
            }

            struct edc_task_group *out_group = NULL;
            sds spawn_err = NULL;
            /* 前一个任务和"怎么等它"是一个整体：没有前一个就没有这一类边（见 edc_prev_dep）。 */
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
                    /* `{{<id>}}` 是**唯一**形式，所以「有待展开的引用」就等于
                     * 「收集到了引用」。只按文本里有 `{{` 就置位会让 `{{LAST}}` /
                     * `{{ var }}` 这类纯文本永远触发一次空展开（它们不再被识别），
                     * 也等于对下游谎报"有替换待做"。 */
                    if (collected)
                        task->has_deferred_vars = 1;
                    edc_commands_announce_task(to, task);
                    if (out_group)
                        group = out_group; /* 后续 stage 进同一个组 */
                }
            }
            edc_cmd_task_opts_free(&opts);
            /* r_out / r_err were borrowed by spawn_task (it copies what it keeps). */
            if (r_out)
                sdsfree(r_out);
            if (r_err)
                sdsfree(r_err);

            prev = task ? task : prev;
            dep = TASK_DEP_JOIN; /* 同一 pipeline 内：JOIN（注入源输出） */
        }
    }
    return true;
}

/* 消息：整条载荷 -> 一个 task。载荷是 passes 定稿后的样子（synthetic 已挂好）。 */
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
