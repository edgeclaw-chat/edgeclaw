#include "edc_group_fold.h"
#include "cJSON.h"
#include "edc_compat.h"
#include "edc_config.h"
#include "edc_context.h"
#include "edc_datetime_utils.h"
#include "edc_fold_files.h"
#include "edc_init_env.h"
#include "edc_scheduler.h"
#include "edc_session.h"
#include "edc_session_memory.h"
#include "edc_session_manager.h"
#include "edc_state_store.h"
#include "edc_task.h"
#include "edc_task_group.h"
#include "edc_token_estimate.h"
#include "edc_turn.h"
#include "log.h"
#include "utlist_fix.h"
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

static const char *kFoldSystemPrompt =
    "You are a context summarization assistant. Read the transcript and produce (or update) a structured "
    "summary of it. Do NOT continue the conversation, do NOT answer anything in it, and do NOT call tools. "
    "Output ONLY the summary.";

const char *edc_group_fold_system_prompt(void)
{
    return kFoldSystemPrompt;
}

static const char *kInitialSummaryInstruction =
    "Summarize the transcript above as markdown with exactly these sections:\n"
    "\n"
    "## Goal\n"
    "[what the user wants to achieve; multiple items allowed]\n"
    "\n"
    "## Constraints & Preferences\n"
    "- [constraints / preferences / requirements the user stated]\n"
    "- [(none) if none]\n"
    "\n"
    "## Progress\n"
    "### Done\n"
    "- [x] [completed work]\n"
    "\n"
    "### In Progress\n"
    "- [ ] [current work]\n"
    "\n"
    "### Blocked\n"
    "- [what blocks progress, if anything]\n"
    "\n"
    "## Key Decisions\n"
    "- **[decision]**: [brief reason]\n"
    "\n"
    "## Next Steps\n"
    "1. [ordered next steps]\n"
    "\n"
    "## Critical Context\n"
    "- [data / examples / references needed to continue]\n"
    "- [(none) if none]\n"
    "\n"
    "Keep every section concise. Preserve exact file paths, function names and error messages.";

static const char *kSplitTurnInstruction =
    "\n\nThe transcript also ends in the middle of a turn that continues afterwards (a split turn). "
    "After the sections above, add a `---` separator and then:\n"
    "\n"
    "**Turn Context (split turn):**\n"
    "- Original Request: [what that turn was asked to do]\n"
    "- Early Progress: [what it did before the summary cut in]\n"
    "- Context for Suffix: [what the continuation needs to know]";

static const char *kUpdateSummaryInstruction =
    "Update the previous summary with the transcript above. Keep every piece of information that is still "
    "true, merge in what is new, move finished items from \"In Progress\" to \"Done\", refresh \"Next Steps\" "
    "and \"Critical Context\", and keep the same sections. Preserve exact file paths, function names and error "
    "messages. Output the complete updated summary, not a diff.";

bool edc_group_fold_in_flight(struct edc_task_group *group)
{
    if (!group || !group->session)
        return false;
    struct edc_task_group *sys = edc_session_find_system_group(group->session);
    if (!sys)
        return false;

    struct edc_task *t;
    LL_FOREACH2(sys->members, t, group_next)
    {
        if (edc_task_is_memory_sink(t) && t->sink_group == group && !edc_task_is_completed(t) &&
            !edc_task_is_cancelled(t) && !edc_task_has_failed(t))
            return true;
    }
    return false;
}

/* Attach the FOLD_HOLD barrier to |task| while a round is in flight or held. */
int edc_group_fold_hold_task(struct edc_task *task)
{
    if (!task || !task->group || !task->group->session)
        return 0;
    if (edc_task_is_memory_sink(task))
        return 0;

    struct edc_task_group *sys = edc_session_find_system_group(task->group->session);
    if (!sys)
        return 0;

    int added = 0;
    struct edc_task *t;
    LL_FOREACH2(sys->members, t, group_next)
    {
        if (t == task || edc_task_is_finished(t))
            continue;
        if (!edc_task_is_memory_sink(t) || t->sink_group != task->group)
            continue;
        edc_task_dep_type type =
            (t->sink == EDC_SINK_GROUP_MEMORY) ? TASK_DEP_FOLD_HOLD : TASK_DEP_BARRIER;
        if (edc_task_add_dependency(task, t, type))
            added++;
    }
    return added;
}

bool edc_group_fold_is_volume_failure(int task_fail)
{
    return task_fail == EDC_FAIL_NONE || task_fail == EDC_FAIL_TRANSPORT ||
           task_fail == EDC_FAIL_CONTEXT_OVERFLOW;
}

/* Halve this group's corpus budget after a failed round. Called from the *_note_failure hooks,
 * never from build_prompt: a retry of a byte-identical corpus fails identically forever. */
void edc_group_fold_note_failure(struct edc_task_group *group)
{
    if (!group)
        return;
    group->fold_held = true;
    if (group->fold_failures < EDC_FOLD_MAX_FAILURES)
        group->fold_failures++;
    edc_group_fold_shrink_corpus(group);
    if (group->fold_failures >= EDC_FOLD_MAX_FAILURES)
        log_error("L1 fold: group %s failed %d times in a row — automatic retries stop here; the fold "
                  "barrier stays held until /group fold %s or a new task joins the group",
                  edc_id_str(group->group_id), group->fold_failures, edc_id_str(group->group_id));
    else
        log_info("L1 fold: group %s fold failure %d/%d; retrying with a smaller corpus",
                 edc_id_str(group->group_id), group->fold_failures, EDC_FOLD_MAX_FAILURES);
}

void edc_group_fold_note_progress(struct edc_task_group *group)
{
    if (!group)
        return;
    group->fold_held = false;
    if (group->fold_failures > 0)
    {
        log_info("L1 fold: group %s failure streak cleared (was %d)", edc_id_str(group->group_id),
                 group->fold_failures);
        group->fold_failures = 0;
    }
    group->fold_corpus_budget = 0;
}

/* The token axis is the ONLY axis. A <= 0 window here means a broken config: refuse to fold rather
 * than guess (edc_init_env normally repairs it). Archived groups are refused too -- no automatic
 * background work on retired history. */
bool edc_group_fold_due(struct edc_task_group *group, const struct edc_config *conf)
{
    if (!group || edc_task_group_count_foldable(group) == 0)
        return false;
    if (edc_task_group_is_archived(group))
        return false;

    if (group->fold_held || group->fold_failures >= EDC_FOLD_MAX_FAILURES)
        return false;

    int window = conf ? conf->context_window : 0;
    if (window <= 0)
        return false;
    int64_t ctx = edc_context_group_ctx_tokens(group, NULL);
    return ctx > (int64_t)window - EDC_FOLD_RESERVE_TOKENS;
}

/* Scans every session, so a background session folds too, not only when switched back to. Starts at
 * most one fold; |*out_session| (optional) names the session whose group was folded. */
bool edc_group_fold_try(struct edc_scheduler *sched, struct edc_session_manager *sessions, struct edc_config *conf,
                        struct edc_session **out_session)
{
    if (out_session)
        *out_session = NULL;
    if (!sched || !sessions)
        return false;

    struct edc_session_manager *sm = sessions;
    for (int si = 0; si < sm->session_count; si++)
    {
        struct edc_session *sess = sm->sessions[si];
        if (!sess)
            continue;
        if (edc_scheduler_has_pending_system_task(sess))
            continue;

        struct edc_task_group *g;
        DL_FOREACH(sess->groups, g)
        {
            size_t foldable = edc_task_group_count_foldable(g);
            size_t unfolded = edc_task_group_unfolded_msg_count(g);

            if (edc_group_fold_due(g, conf))
            {
                log_info("L1 fold trigger: group %s foldable=%zu unfolded=%zu (window=%d)", edc_id_str(g->group_id),
                         foldable, unfolded, conf ? conf->context_window : 0);
                if (edc_group_fold_start(sched, sess, g, NULL))
                {
                    if (out_session)
                        *out_session = sess;
                    return true;
                }
            }
            /* No per-tick trace here. The scheduler runs this check on every event, so a group
             * that sits below the fold threshold logged the same two numbers a couple of times
             * a second: 178,243 lines in one day of real use, 91% of the whole log. The
             * decision is already reported where it matters -- "L1 fold trigger" above when a
             * fold actually starts, and the fold/failure lines below when one runs. */
        }
    }
    return false;
}

struct fold_piece
{
    struct edc_task *task;
    struct edc_turn *turn;
    size_t turn_index;
    size_t msg_index;
    cJSON *msg;
    int64_t tokens;
};

static void push_pieces(struct fold_piece **ps, size_t *cnt, size_t *cap, struct edc_task *t, struct edc_turn *turn,
                        size_t turn_index)
{
    size_t len = (size_t)turn->msg_count;
    size_t from = (turn->folded_prefix > 0) ? (size_t)turn->folded_prefix : 0;
    if (from > len)
        from = len;
    for (size_t mi = from; mi < len; mi++)
    {
        cJSON *msg = edc_turn_msg_at(turn, (int)mi);
        if (!msg)
            continue;
        if (*cnt == *cap)
        {
            *cap = *cap ? *cap * 2 : 64;
            *ps = realloc(*ps, *cap * sizeof(**ps));
        }
        struct fold_piece *fp = &(*ps)[(*cnt)++];
        fp->task = t;
        fp->turn = turn;
        fp->turn_index = turn_index;
        fp->msg_index = mi;
        fp->msg = msg;
        fp->tokens = edc_token_estimate_msg(msg);
    }
}

static void free_pieces(struct fold_piece *ps, size_t cnt)
{
    if (!ps)
        return;
    for (size_t i = 0; i < cnt; i++)
        if (ps[i].msg)
            cJSON_Delete(ps[i].msg);
    free(ps);
}

static bool piece_is_tool_result(const struct fold_piece *fp)
{
    cJSON *m = fp->msg;
    cJSON *role = cJSON_GetObjectItem(m, "role");
    return role && cJSON_IsString(role) && strcmp(role->valuestring, "tool") == 0;
}

static size_t collect_pieces(struct edc_task *const *members, size_t n, struct fold_piece **out)
{
    struct fold_piece *ps = NULL;
    size_t cnt = 0, cap = 0;
    for (size_t i = 0; i < n; i++)
    {
        struct edc_task *t = members[i];
        for (size_t qi = t->turns.head; qi < t->turns.tail; qi++)
            push_pieces(&ps, &cnt, &cap, t, t->turns.data[qi], qi);

        if (t->life == EDC_LIFE_ALIVE && t->active_turn)
            push_pieces(&ps, &cnt, &cap, t, t->active_turn, EDC_FOLD_CUT_ACTIVE_TURN);
    }
    *out = ps;
    return cnt;
}

static void collect_tool_call_file(cJSON *call, struct edc_fold_files *files)
{
    cJSON *fn = cJSON_GetObjectItem(call, "function");
    cJSON *name = fn ? cJSON_GetObjectItem(fn, "name") : NULL;
    cJSON *args = fn ? cJSON_GetObjectItem(fn, "arguments") : NULL;
    if (!files || !name || !cJSON_IsString(name) || !args)
        return;

    const bool is_read = (strcmp(name->valuestring, "read_file") == 0);
    const bool is_write =
        (strcmp(name->valuestring, "write_file") == 0) || (strcmp(name->valuestring, "edit_file") == 0);
    if (!is_read && !is_write)
        return;

    cJSON *parsed = cJSON_IsString(args) ? cJSON_Parse(args->valuestring) : args;
    cJSON *path = parsed ? cJSON_GetObjectItem(parsed, "path") : NULL;
    if (path && cJSON_IsString(path))
    {
        if (is_read)
            edc_fold_files_add_read(files, path->valuestring);
        else
            edc_fold_files_add_modified(files, path->valuestring);
    }
    if (parsed != args)
        cJSON_Delete(parsed);
}

static void collect_message_files(cJSON *msg, struct edc_fold_files *files)
{
    cJSON *calls = cJSON_GetObjectItem(msg, "tool_calls");
    if (!cJSON_IsArray(calls))
        return;
    cJSON *call = NULL;
    cJSON_ArrayForEach(call, calls) collect_tool_call_file(call, files);
}

static sds list_to_text(char *const *list, size_t n)
{
    if (!list || n == 0)
        return NULL;
    sds out = sdsempty();
    for (size_t i = 0; i < n; i++)
        out = sdscatprintf(out, "%s\n", list[i]);
    return out;
}

int edc_group_fold_tracked_files(const struct edc_task_group *group, sds *out_reads, sds *out_writes)
{
    const struct edc_fold_files *files = group ? group->fold_files : NULL;
    if (out_reads)
        *out_reads = files ? list_to_text(files->read, files->read_n) : NULL;
    if (out_writes)
        *out_writes = files ? list_to_text(files->modified, files->modified_n) : NULL;
    return (int)edc_fold_files_count(files);
}

/* Prompt and cut are computed together, from ONE pass, so the corpus sent and the prefix applied
 * can never disagree. Selection walks the unfolded messages newest-first, keeping the newest
 * KEEP_RECENT as detail; the cut lands on a message boundary. A group under that budget folds the
 * oldest half instead, or a small group could never fold. The corpus is then capped, moving the cut
 * back until what is sent can be compressed in one call. */
static sds fold_build_prompt(struct edc_task_group *group, const char *focus, struct edc_fold_cut *out_cut,
                             struct edc_fold_scope *out_scope, struct edc_fold_files **out_files)
{
    if (out_cut)
    {
        out_cut->task_id = 0;
        out_cut->turn = 0;
        out_cut->prefix = 0;
    }
    if (out_scope)
    {
        out_scope->task_ids = NULL;
        out_scope->count = 0;
    }
    if (!group)
        return NULL;

    size_t n = 0;
    struct edc_task **members = edc_task_group_content_order(group, &n);
    struct fold_piece *ps = NULL;
    size_t cnt = collect_pieces(members, n, &ps);
    if (cnt == 0)
    {
        log_debug("L1 fold: group %s has nothing unfolded to fold", edc_id_str(group->group_id));
        free(members);
        free_pieces(ps, cnt);
        return NULL;
    }

    int64_t total = 0;
    for (size_t i = 0; i < cnt; i++)
        total += ps[i].tokens;

    size_t keep = 0;
    if (total <= EDC_FOLD_KEEP_RECENT_TOKENS)
    {
        keep = cnt / 2;
        log_info("L1 fold: group %s is under keep_recent (%" PRId64 " <= %d tokens) — folding the oldest half (%zu of %zu msgs)",
                 edc_id_str(group->group_id), total, EDC_FOLD_KEEP_RECENT_TOKENS, cnt - keep, cnt);
    }
    else
    {
        int64_t acc = 0;
        size_t k = 0;
        for (size_t i = cnt; i > 0; i--)
        {
            acc += ps[i - 1].tokens;
            k++;
            if (acc >= EDC_FOLD_KEEP_RECENT_TOKENS)
                break;
        }
        keep = (k < cnt) ? k : cnt - 1;
    }
    size_t cut_at = cnt - keep;

    const int64_t corpus_cap = edc_group_fold_corpus_cap(group);
    int64_t corpus = 0;
    for (size_t i = 0; i < cut_at; i++)
        corpus += ps[i].tokens;
    while (cut_at > 1 && corpus > corpus_cap)
    {
        cut_at--;
        corpus -= ps[cut_at].tokens;
    }

    while (cut_at > 0 && cut_at < cnt && piece_is_tool_result(&ps[cut_at]))
        cut_at--;

    if (cut_at == 0)
    {
        free(members);
        free_pieces(ps, cnt);
        return NULL;
    }

    const struct fold_piece *cut_piece = &ps[cut_at < cnt ? cut_at : cnt - 1];
    uint32_t cut_prefix =
        (cut_at < cnt) ? (uint32_t)cut_piece->msg_index : (uint32_t)cut_piece->msg_index + 1;
    if (out_cut)
    {
        out_cut->task_id = cut_piece->task->task_id;
        out_cut->turn = (uint32_t)cut_piece->turn_index;
        out_cut->prefix = cut_prefix;
    }
    log_info("L1 fold: group %s fold %zu/%zu msgs (%" PRId64 " corpus tokens, cap %" PRId64
             "; keep_recent ~%d), cut at task %s turn %zu msg %u",
             edc_id_str(group->group_id), cut_at, cnt, corpus, corpus_cap, EDC_FOLD_KEEP_RECENT_TOKENS,
             edc_id_str(cut_piece->task->task_id), cut_piece->turn_index, cut_prefix);

    sds prev_memory = (group->memory_tokens > 0 && group->session)
                          ? edc_state_store_group_memory_load(group->session->session_id, group->group_id,
                                                              NULL, NULL, NULL)
                          : NULL;
    bool has_memory = (prev_memory && sdslen(prev_memory) > 0);
    sds prompt = sdsempty();
    prompt = sdscat(prompt, "<group-transcript>\n");

    struct edc_task *cur = NULL;
    for (size_t i = 0; i < cut_at; i++)
    {
        struct edc_task *tk = ps[i].task;
        if (tk != cur)
        {
            cur = tk;
            if (out_scope)
            {
                int64_t *grown = realloc(out_scope->task_ids, (out_scope->count + 1) * sizeof(*grown));
                if (grown)
                {
                    out_scope->task_ids = grown;
                    out_scope->task_ids[out_scope->count++] = tk->task_id;
                }
            }
            prompt = sdscatprintf(prompt, "\n### [task %s] %s\n", edc_id_str(tk->task_id), tk->description ? tk->description : "");
        }
        cJSON *m = ps[i].msg;
        if (out_files)
            collect_message_files(m, *out_files);
        if (cJSON_GetStringValue(cJSON_GetObjectItem(m, "role")))
        {
            sds line = edc_turn_render_message(m);
            prompt = sdscatprintf(prompt, "%s\n", line);
            sdsfree(line);
        }
    }

    for (size_t i = 0; i < n; i++)
    {
        struct edc_task *tk = members[i];
        if (tk == cut_piece->task)
            continue;
        bool in_corpus = false;
        for (size_t j = 0; j < cut_at && !in_corpus; j++)
            if (ps[j].task == tk)
                in_corpus = true;
        if (in_corpus && tk->output)
            prompt = sdscatprintf(prompt, "output: %s\n", tk->output);
    }

    prompt = sdscat(prompt, "</group-transcript>\n\n");
    if (has_memory)
    {
        prompt = sdscat(prompt, "<previous-summary>\n");
        prompt = sdscatsds(prompt, prev_memory);
        prompt = sdscat(prompt, "\n</previous-summary>\n\n");
    }
    if (prev_memory)
        sdsfree(prev_memory);
    bool split_turn = false;
    if (cut_at < cnt && cut_prefix > 0)
        split_turn = true;
    if (cut_at > 0 && ps[cut_at - 1].turn_index == EDC_FOLD_CUT_ACTIVE_TURN)
        split_turn = true;
    if (split_turn)
        log_info("L1 fold: group %s split turn at the cut (turn context section)", edc_id_str(group->group_id));

    prompt = sdscat(prompt, has_memory ? kUpdateSummaryInstruction : kInitialSummaryInstruction);
    if (split_turn)
        prompt = sdscat(prompt, kSplitTurnInstruction);
    if (focus && *focus)
    {
        prompt = sdscat(prompt, "\n\nAdditional focus: ");
        prompt = sdscat(prompt, focus);
    }
    prompt = sdscat(prompt, "\n");

    free(members);
    free_pieces(ps, cnt);
    return prompt;
}

sds edc_group_fold_build_prompt(struct edc_task_group *group, const char *focus, struct edc_fold_cut *out_cut)
{
    return fold_build_prompt(group, focus, out_cut, NULL, NULL);
}

int64_t edc_group_fold_corpus_cap(const struct edc_task_group *group)
{
    if (!group || group->fold_corpus_budget <= 0)
        return EDC_FOLD_MAX_CORPUS_TOKENS;
    int64_t cap = group->fold_corpus_budget;
    if (cap < EDC_FOLD_MIN_CORPUS_TOKENS)
        cap = EDC_FOLD_MIN_CORPUS_TOKENS;
    if (cap > EDC_FOLD_MAX_CORPUS_TOKENS)
        cap = EDC_FOLD_MAX_CORPUS_TOKENS;
    return cap;
}

void edc_group_fold_shrink_corpus(struct edc_task_group *group)
{
    if (!group)
        return;
    int64_t cur = group->fold_corpus_budget > 0 ? group->fold_corpus_budget : EDC_FOLD_MAX_CORPUS_TOKENS;
    cur /= 2;
    if (cur < EDC_FOLD_MIN_CORPUS_TOKENS)
        cur = EDC_FOLD_MIN_CORPUS_TOKENS;
    group->fold_corpus_budget = cur;
    log_info("L1 fold: group %s corpus budget cut to %" PRId64 " tokens after a failure",
             edc_id_str(group->group_id), cur);
}

void edc_fold_scope_free(struct edc_fold_scope *scope)
{
    if (!scope)
        return;
    free(scope->task_ids);
    scope->task_ids = NULL;
    scope->count = 0;
}

sds edc_group_fold_scope_desc(const char *kind, int64_t session_id, int64_t group_id, const int64_t *covered,
                              size_t covered_n, int64_t cut_task, uint32_t cut_turn, uint32_t cut_prefix)
{
    enum
    {
        kShowMax = 3
    };
    size_t shown = covered_n < kShowMax ? covered_n : (size_t)kShowMax;

    sds out = sdscatprintf(sdsempty(), "%s (session %" PRId64 ", group %" PRId64 ", tasks ",
                           kind ? kind : "memory task", session_id, group_id);
    if (shown == 0)
        out = sdscat(out, "(none)");
    for (size_t i = 0; i < shown; i++)
    {
        if (i)
            out = sdscat(out, ",");
        out = sdscat(out, edc_id_str(covered[i]));
    }
    if (covered_n > shown)
        out = sdscatprintf(out, " +%zu more", covered_n - shown);
    out = sdscat(out, "; cut ");
    out = sdscat(out, edc_id_str(cut_task));
    out = sdscatprintf(out, "/t%u/m%u)", cut_turn, cut_prefix);
    return out;
}

static int fold_rebind_held_edges(struct edc_session *session, struct edc_task_group *group,
                                  struct edc_task *fresh)
{
    struct edc_task_group *sys = edc_session_find_system_group(session);
    if (!sys)
        return 0;
    int rebound = 0;
    struct edc_task *t;
    LL_FOREACH2(sys->members, t, group_next)
    {
        if (t == fresh || t->sink != EDC_SINK_GROUP_MEMORY || t->sink_group != group)
            continue;
        if (!edc_task_is_finished(t))
            continue;
        rebound += edc_task_rebind_fold_holds(t, fresh);
    }
    return rebound;
}

struct edc_task *edc_group_fold_start(struct edc_scheduler *sched, struct edc_session *session,
                                      struct edc_task_group *group, const char *focus)
{
    if (!sched || !session || !group)
        return NULL;

    if (edc_scheduler_has_pending_system_task(session))
        return NULL;

    struct edc_fold_cut cut;
    memset(&cut, 0, sizeof(cut));
    struct edc_fold_scope scope;
    memset(&scope, 0, sizeof(scope));
    struct edc_fold_files *files = edc_fold_files_new();
    sds prompt = fold_build_prompt(group, focus, &cut, &scope, &files);
    if (!prompt)
    {
        edc_fold_scope_free(&scope);
        edc_fold_files_free(files);
        return NULL;
    }

    sds desc = edc_group_fold_scope_desc("fold group memory", session->session_id, group->group_id, scope.task_ids,
                                         scope.count, cut.task_id, cut.turn, cut.prefix);
    struct edc_task *task = edc_scheduler_spawn_system_task(sched, session, desc);
    sdsfree(desc);
    if (!task)
    {
        sdsfree(prompt);
        edc_fold_scope_free(&scope);
        edc_fold_files_free(files);
        return NULL;
    }
    task->fold_files = files;
    task->sink_group = group;
    task->fold_cut_task_id = cut.task_id;
    task->fold_cut_turn = cut.turn;
    task->fold_cut_prefix = cut.prefix;

    log_info("L1 fold start: group %s task=%s prompt=%zu bytes, cut=task %s turn %u msg %u", edc_id_str(group->group_id),
             edc_id_str(task->task_id), sdslen(prompt), edc_id_str(task->fold_cut_task_id),
             task->fold_cut_turn, task->fold_cut_prefix);

    if (!edc_scheduler_attach_input(sched, task, prompt))
    {
        log_error("L1 fold: could not attach the fold prompt for group %s — no fold this round", edc_id_str(group->group_id));
        edc_task_mark_failed(task);
        sdsfree(prompt);
        edc_fold_scope_free(&scope);
        return NULL;
    }

    int rebound = fold_rebind_held_edges(session, group, task);
    if (rebound > 0)
        log_info("L1 fold: group %s retry rebound %d held task(s) from the failed round",
                 edc_id_str(group->group_id), rebound);

    struct edc_task *m;
    LL_FOREACH2(group->members, m, group_next)
    {
        if (edc_task_is_completed(m) || edc_task_is_cancelled(m) || edc_task_has_failed(m))
            continue;
        edc_task_add_dependency(m, task, TASK_DEP_FOLD_HOLD);
    }

    edc_session_memory_start(sched, session, group, task, &scope);
    edc_fold_scope_free(&scope);

    log_info("L1 fold: prompt attached to system task %s (it will be dispatched by the scheduler)",
             edc_id_str(task->task_id));

    sdsfree(prompt);
    return task;
}

static void fold_turn_whole(struct edc_turn *turn, size_t *turns, size_t *msgs)
{
    size_t len = (size_t)turn->msg_count;
    size_t cur = (turn->folded_prefix > 0) ? (size_t)turn->folded_prefix : 0;
    if (cur >= len)
        return;
    *msgs += len - cur;
    (*turns)++;
    turn->folded_prefix = (int)len;
    if (turn->memo_prefix < turn->folded_prefix)
        turn->memo_prefix = turn->folded_prefix;
}

static void fold_turn_prefix(struct edc_turn *turn, uint32_t prefix, size_t *turns, size_t *msgs)
{
    size_t len = (size_t)turn->msg_count;
    size_t cur = (turn->folded_prefix > 0) ? (size_t)turn->folded_prefix : 0;
    if ((size_t)prefix <= cur || (size_t)prefix > len)
        return;
    *msgs += (size_t)prefix - cur;
    (*turns)++;
    turn->folded_prefix = (int)prefix;
    if (turn->memo_prefix < turn->folded_prefix)
        turn->memo_prefix = turn->folded_prefix;
}

static uint64_t group_memory_covers_to(struct edc_task_group *group)
{
    uint64_t best = group->memory_covers_to;
    size_t n = 0;
    struct edc_task **members = edc_task_group_content_order(group, &n);
    for (size_t i = 0; i < n; i++)
    {
        struct edc_task *t = members[i];
        for (size_t qi = t->turns.head; qi < t->turns.tail; qi++)
        {
            struct edc_turn *turn = t->turns.data[qi];
            size_t len = (size_t)turn->msg_count;
            size_t upto = (turn->folded_prefix > 0) ? (size_t)turn->folded_prefix : 0;
            if (upto > len)
                upto = len;
            for (size_t mi = 0; mi < upto; mi++)
            {
                cJSON *m = edc_turn_msg_at(turn, (int)mi);
                if (!m)
                    continue;
                const char *ts = cJSON_GetStringValue(cJSON_GetObjectItem(m, "ts"));
                time_t v;
                if (ts && edc_datetime_parse(ts, &v) && (uint64_t)v > best)
                    best = (uint64_t)v;
                cJSON_Delete(m);
            }
        }
    }
    free(members);
    return best;
}

static void fold_save_memory_body(struct edc_task_group *group, sds body)
{
    if (!group)
        return;
    group->memory_tokens = edc_token_estimate_text(body);
    if (group->session)
        edc_state_store_group_memory_save(group->session->session_id, group->group_id, body,
                                          group->memory_created_at, group->memory_updated_at,
                                          group->memory_covers_to);
}

/* Landing: the only place the memory, the watermark and the folded prefix advance together. A
 * truncated summary is refused here, so half a summary never replaces a whole one -- the old memory
 * survives and the task fails. */
bool edc_group_fold_deliver_memory(struct edc_task *task, const char *content)
{
    struct edc_task_group *group = task ? task->sink_group : NULL;
    if (!group || !content || !*content)
    {
        log_error("L1 fold: task %s produced no memory (target=%s, content=%s) — group memory unchanged",
                  edc_id_str(task ? task->task_id : 0), group ? "yes" : "none",
                  (content && *content) ? "non-empty" : "empty");
        edc_group_fold_note_failure(group);
        /* The round is over even though it failed: never leave its FOLD_HOLD edges hanging.
         * A retry (if one is still allowed) re-attaches fresh holds to the live members. */
        edc_group_fold_release_holds(task);
        return false;
    }

    if (task->fold_files)
    {
        if (!group->fold_files)
            group->fold_files = edc_fold_files_new();
        edc_fold_files_merge(group->fold_files, task->fold_files);
        edc_fold_files_free(task->fold_files);
        task->fold_files = NULL;
    }
    sds body = edc_fold_files_body(content);
    uint64_t now = (uint64_t)edc_datetime_now();
    if (group->memory_created_at == 0)
        group->memory_created_at = now;
    group->memory_updated_at = now;

    if (!task->fold_cut_task_id)
    {
        log_error("L1 fold: task %s carries no cut (older format) — group %s memory updated but no prefix applied",
                  edc_id_str(task->task_id), edc_id_str(group->group_id));
        edc_task_group_rebuild_history(group);
        group->fold_epoch++;
        edc_group_fold_note_failure(group);
        fold_save_memory_body(group, body);
        sdsfree(body);
        edc_group_fold_release_holds(task);
        return true;
    }

    size_t n = 0;
    struct edc_task **members = edc_task_group_content_order(group, &n);
    struct edc_task *cut_member = NULL;
    for (size_t i = 0; i < n && !cut_member; i++)
    {
        if (task->fold_cut_task_id > 0 && members[i]->task_id == task->fold_cut_task_id)
            cut_member = members[i];
    }
    struct edc_turn *cut_turn = NULL;
    if (cut_member)
    {
        if ((uint32_t)task->fold_cut_turn == EDC_FOLD_CUT_ACTIVE_TURN)
            cut_turn = cut_member->active_turn
                           ? cut_member->active_turn
                           : (cut_member->turns.tail > cut_member->turns.head
                                  ? cut_member->turns.data[cut_member->turns.tail - 1]
                                  : NULL);
        else if ((size_t)task->fold_cut_turn >= cut_member->turns.head &&
                 (size_t)task->fold_cut_turn < cut_member->turns.tail)
            cut_turn = cut_member->turns.data[(size_t)task->fold_cut_turn];
    }
    if (!cut_member || !cut_turn)
    {
        log_error("L1 fold: cut (task=%s turn=%u) does not resolve in group %s — memory updated, nothing folded",
                  edc_id_str(task->fold_cut_task_id), task->fold_cut_turn, edc_id_str(group->group_id));
        free(members);
        edc_task_group_rebuild_history(group);
        group->fold_epoch++;
        edc_group_fold_note_failure(group);
        fold_save_memory_body(group, body);
        sdsfree(body);
        edc_group_fold_release_holds(task);
        return true;
    }

    size_t folded_turns = 0, folded_msgs = 0;
    for (size_t i = 0; i < n; i++)
    {
        struct edc_task *t = members[i];
        bool stop_after = false;
        for (size_t qi = t->turns.head; qi < t->turns.tail; qi++)
        {
            struct edc_turn *turn = t->turns.data[qi];
            if (turn == cut_turn)
            {
                fold_turn_prefix(turn, task->fold_cut_prefix, &folded_turns, &folded_msgs);
                stop_after = true;
                break;
            }
            fold_turn_whole(turn, &folded_turns, &folded_msgs);
        }
        if (!stop_after && t->active_turn && t->active_turn != cut_turn && t->life == EDC_LIFE_ALIVE)
            fold_turn_whole(t->active_turn, &folded_turns, &folded_msgs);
        if (!stop_after && cut_turn && cut_turn == t->active_turn)
        {
            fold_turn_prefix(cut_turn, task->fold_cut_prefix, &folded_turns, &folded_msgs);
        }
        if (t == cut_member)
            break;
    }
    free(members);
    edc_task_group_rebuild_history(group);
    group->fold_epoch++;
    group->memory_covers_to = group_memory_covers_to(group);
    fold_save_memory_body(group, body);
    sdsfree(body);
    edc_group_fold_note_progress(group);
    edc_group_fold_release_holds(task);
    log_info("L1 fold done: group %s folded %zu turns (%zu msgs), cut at task %s turn %u msg %u", edc_id_str(group->group_id),
             folded_turns, folded_msgs, edc_id_str(task->fold_cut_task_id), task->fold_cut_turn, task->fold_cut_prefix);
    return true;
}
