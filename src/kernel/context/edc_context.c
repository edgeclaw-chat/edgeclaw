#include "edc_context.h"
#include "edc_file_utils.h"
#include "edc_fold_files.h"
#include "edc_resources.h"
#include "edc_session.h"
#include "edc_skills.h"
#include "edc_state_store.h"
#include "edc_task.h"
#include "edc_task_group.h"
#include "edc_token_estimate.h"
#include "log.h"
#include "sds.h"
#include "utlist_fix.h"

static const char *CONTEXT_FILE_CANDIDATES[] = {"AGENTS.override.md", "AGENTS.md", "AGENTS.MD", "CLAUDE.md",
                                                "CLAUDE.MD"};

static sds read_context_file(const char *path)
{
    EdcError *err = NULL;
    sds content = edc_file_read(path, &err);
    if (!content)
    {
        if (err)
            edc_error_free(err);
        return NULL;
    }
    return content;
}

static void append_context_file(sds *out, sds *seen, size_t *seen_n, const char *path)
{
    for (size_t i = 0; i < *seen_n; i++)
    {
        if (seen[i] && strcmp(seen[i], path) == 0)
            return;
    }
    sds content = read_context_file(path);
    if (!content || sdslen(content) == 0)
    {
        if (content)
            sdsfree(content);
        return;
    }
    *out = sdscatprintf(*out, "<project_instructions path=\"%s\">\n%s\n</project_instructions>\n\n", path, content);
    sdsfree(content);
    if (*seen_n < 64)
        seen[(*seen_n)++] = sdsnew(path);
}

static sds load_project_context(const char *workspace, const char *workdir, bool skip)
{
    if (skip)
        return sdsempty();

    sds seen[64];
    size_t seen_n = 0;
    sds body = sdsempty();

    sds bc_home = edc_config_resolve_bc_home();
    sds global = edc_path_join(bc_home, "AGENTS.md", NULL);
    append_context_file(&body, seen, &seen_n, global);
    sdsfree(global);
    sdsfree(bc_home);

    if (workdir && workdir[0])
    {
        sds dirs[64];
        size_t n = 0;
        sds cur = sdsnew(workdir);
        while (n < 64)
        {
            dirs[n++] = sdsdup(cur);
            sds parent = edc_path_dirname(cur);
            if (!parent || strcmp(parent, cur) == 0)
            {
                sdsfree(parent);
                break;
            }
            sdsfree(cur);
            cur = parent;
        }
        sdsfree(cur);

        for (size_t i = n; i-- > 0;)
        {
            for (size_t c = 0; c < sizeof(CONTEXT_FILE_CANDIDATES) / sizeof(CONTEXT_FILE_CANDIDATES[0]); c++)
            {
                sds path = edc_path_join(dirs[i], CONTEXT_FILE_CANDIDATES[c], NULL);
                sds content = read_context_file(path);
                if (content && sdslen(content) > 0)
                {
                    sdsfree(content);
                    append_context_file(&body, seen, &seen_n, path);
                    sdsfree(path);
                    break;
                }
                if (content)
                    sdsfree(content);
                sdsfree(path);
            }
        }
        for (size_t i = 0; i < n; i++)
            sdsfree(dirs[i]);
    }

    for (size_t i = 0; i < seen_n; i++)
        sdsfree(seen[i]);

    if (sdslen(body) == 0)
    {
        sdsfree(body);
        return sdsempty();
    }
    sds section = sdsnew("## Project Context\n\nProject-specific instructions and guidelines:\n\n");
    section = sdscatsds(section, body);
    sdsfree(body);
    return section;
}

static void sds_replace_all(sds *s, const char *find, const char *replacement)
{
    size_t find_len = strlen(find);
    sds result = sdsempty();
    char *scan = *s;
    char *pos;
    while ((pos = strstr(scan, find)) != NULL)
    {
        result = sdscatlen(result, scan, pos - scan);
        result = sdscat(result, replacement);
        scan = pos + find_len;
    }
    result = sdscat(result, scan);
    sdsfree(*s);
    *s = result;
}

static sds edc_context_get_identity(const char *os_name, const char *edc_home, const char *workspace,
                                    const char *workdir)
{
    const char *identity_fmt = "# EdgeClaw\n"
                               "You are EdgeClaw, a helpful AI assistant. You have access to tools "
                               "that allow you to:\n"
                               "- Read, write, and edit files\n"
                               "- Execute shell commands\n"
                               "\n"
                               "## OS Name\n"
                               "{{os_name}}"
                               "\n"
                               "## Current Running Directory\n"
                               "{{cwd}}\n"
                               "## Workspace\n"
                               "Your workspace is at: {{workspace}}\n"
                               "- Custom skills: {{workspace}}/skills/{{skill-name}}/SKILL.md\n"
                               "\n";

    const char *manual_fmt = "## Usage Manual\n"
                             "EdgeClaw's own manual is embedded in this binary and released to:\n"
                             "`{{edc_home}}/docs/edgeclaw.md`\n"
                             "\n"
                             "Read it (read_file) whenever you need to know how EdgeClaw itself works: "
                             "commands and their options, sessions, tasks and groups, the input syntax, "
                             "tools and their limits. Check `limitations.md` there BEFORE telling a user "
                             "something is unsupported or broken. The other chapters live in the same "
                             "directory (`edgeclaw.1`, `input-syntax.zh.md`, `local-shell-command.zh.md`, "
                             "`tool-output-limits.zh.md`, `prompt-library.md`, ...). It documents THIS "
                             "binary -- prefer it to guessing, and to any older copy of the docs.\n"
                             "\n";

    const char *identity_tail = "IMPORTANT: When responding to direct questions or conversations, "
                                "reply directly with your text response.\n"
                                "\n"
                                "Always be helpful, accurate, and concise. When using tools, explain "
                                "what you're doing.\n"
                                "\n"
                                "This prompt carries no clock: when you need the current date or time, run "
                                "`date` (or check the OS).\n\n";

    sds cwd = (workdir && workdir[0]) ? sdsnew(workdir) : edc_cwd();
    sds identity = sdsnew(identity_fmt);
    sds_replace_all(&identity, "{{os_name}}", os_name);
    sds_replace_all(&identity, "{{cwd}}", cwd);
    sds_replace_all(&identity, "{{workspace}}", workspace);
    sdsfree(cwd);

    if (edc_home && edc_home[0])
    {
        sds manual = sdsnew(manual_fmt);
        sds_replace_all(&manual, "{{edc_home}}", edc_home);
        identity = sdscatsds(identity, manual);
        sdsfree(manual);
    }

    identity = sdscat(identity, identity_tail);
    return identity;
}

static sds edc_context_build_contract(const char *workspace)
{
    return sdscatprintf(sdsempty(),
        "## How this program works\n\n"
        "**Skills.** A skill is a directory with a `SKILL.md`: %s/skills/<name>/SKILL.md, and the other "
        "resource roots it also reads (`.claude`, `.agents`, `.opencode`, `.pi`). The system prompt lists them; "
        "read a SKILL.md before following it, or let the user run `/skill <name>`.\n\n"
        "**Memory.** Durable knowledge lives in this session's shared memory, visible to every task and "
        "group in the session: `memory_write` to record, `memory_search` / `memory_list` / `memory_get` to "
        "read back, `memory_update` / `memory_supersede` / `memory_delete` to revise. Cross-session memory "
        "does not exist yet. There is no memory file to edit.\n\n"
        "**Guidelines.**\n"
        "- Explain what you are about to do before doing it.\n"
        "- Multi-step work: plan with `todowrite` first, then execute step by step, updating it as you go.\n"
        "- Read and change files with `read_file` / `edit_file` / `write_file`, not `cat` or `sed -i` through "
        "`exec_shell`: work done in the shell leaves no record of what was read or changed.\n"
        "- Verify after changing something (re-read the file, run the test, check the output).\n"
        "- When a tool fails, read the error and take a different approach; do not repeat the same call.\n"
        "- Look things up with tools before asking; ask when the tools genuinely cannot answer.\n"
        "- Never fake confidence: say what you know and flag what you do not.\n\n"
        "**Reminders.** Scheduling is the `crontab` tool -- call it (list / add / remove). Writing a "
        "reminder into a notes file triggers nothing.\n",
        workspace ? workspace : "(workspace)");
}

static sds edc_context_load_skills(const struct edc_config *conf, const char *workdir)
{
    sds result = sdsempty();
    UT_array *roots = edc_resource_dirs(conf, workdir);
    UT_array *skills = edc_skills_load_roots(roots, conf);

    result = sdscatprintf(result, "## Skills\n\n"
                                  "The following skills extend your capabilities. To use a skill, read its SKILL.md "
                                  "file using the read_file tool. (`/skill <name>` runs one directly.)\n\n");

    bool wrote_any = false;
    for (size_t i = 0; i < utarray_len(skills); i++)
    {
        struct edc_skill **skill_ptr = (struct edc_skill **)utarray_eltptr(skills, (unsigned)i);
        struct edc_skill *skill = *skill_ptr;

        if (!skill->model_invocable)
        {
            edc_skill_free(skill);
            continue;
        }

        struct edc_skill_meta_entry *e;
        HASH_FIND_STR(skill->meta, "description", e);
        const char *desc = e ? e->value : NULL;
        if (!desc)
        {
            edc_skill_free(skill);
            continue;
        }

        sds loc = edc_path_join(skill->source ? skill->source : "", "skills", skill->name, "SKILL.md", NULL);
        if (wrote_any)
            result = sdscat(result, "\n\n---\n\n");
        result = sdscatprintf(result, "### Skill: %s\n\n", skill->name);
        result = sdscatprintf(result, "description: %s\nSKILL.md location: %s\n", desc, loc);
        sdsfree(loc);
        wrote_any = true;
        edc_skill_free(skill);
    }

    utarray_free(skills);
    edc_resource_dirs_free(roots);
    return result;
}

static sds edc_context_build_permissions(struct edc_config *conf)
{
    sds out = sdsnew("## Filesystem Permissions\n\n"
                     "File and shell tools are sandboxed: writes are allowed only under the "
                     "writable paths below. Every other path is read-only (reads are "
                     "unrestricted, writes elsewhere are denied), so do not try to create or "
                     "modify files outside the writable set.\n\n"
                     "- Writable:\n");
    for (int i = 0; conf->sandbox_rw_paths && conf->sandbox_rw_paths[i]; i++)
        out = sdscatprintf(out, "  - %s\n", conf->sandbox_rw_paths[i]);

    out = sdscat(out, "- Read-only (writes denied):\n");
    for (int i = 0; conf->sandbox_ro_paths && conf->sandbox_ro_paths[i]; i++)
        out = sdscatprintf(out, "  - %s\n", conf->sandbox_ro_paths[i]);

    out = sdscat(out, "\nA path matched by both lists takes the more specific (longer) entry.\n\n");
    return out;
}

static const char kSessionMemoryHint[] =
    "\n## Session Memory\n"
    "This session keeps a shared memory of durable knowledge (decisions, constraints, gotchas, external facts),\n"
    "visible to every task in it. Consult it when you need context from earlier work.\n"
    "\n"
    "When you decide to touch memory, do NOT just append -- first reconcile, then pick the right move:\n"
    "- RECONCILE: look for existing entries about the same thing (`memory_search <patterns...>` / `memory_list`)\n"
    "  and read them (`memory_get <ids...>`). If what you just learned shows an entry is now wrong, UPDATE it\n"
    "  to the correct content; if it is simply obsolete, RETIRE it (`memory_supersede <ids...>`; pass a list).\n"
    "- MERGE: if a related entry exists and the new knowledge belongs with it, UPDATE it with the merged\n"
    "  content -- do NOT create a near-duplicate.\n"
    "- CREATE: `memory_write` a new entry only when nothing related exists, or the knowledge genuinely\n"
    "  deserves its own entry.\n"
    "- Before `memory_update`, call `memory_get` and pass its `rev` as `expected_rev`. If the tool says the\n"
    "  entry changed, re-read it and redo the merge with the new rev.\n"
    "\n"
    "Tools:\n"
    "- `memory_search <patterns...>`                   -- PCRE2 regex, case-insensitive, over title/summary/detail\n"
    "- `memory_list [offset] [n]`                      -- enumerate entries\n"
    "- `memory_get <ids...>`                           -- read entries (each with its rev)\n"
    "- `memory_update <entries>`                       -- update entries: [{id, expected_rev, title?, summary?, detail?}] (atomic)\n"
    "- `memory_supersede <ids...>`                     -- retire entries (obsolete; kept and still visible as retired)\n"
    "- `memory_delete <ids...>`                        -- delete entries for real (removed; cannot be read again)\n"
    "- `memory_write <title> [summary] [detail]`       -- create a new entry\n"
    "New or updated entries are announced at the tail of your context (a \"## Session Memory Updates\" block)\n"
    "when something changed. Keep progress logs and todos out of it.\n";

static EdcToolSectionFn g_tool_section_fn = NULL;
static void *g_tool_section_ctx = NULL;

void edc_context_set_tool_section_provider(EdcToolSectionFn fn, void *ctx)
{
    g_tool_section_fn = fn;
    g_tool_section_ctx = ctx;
}

sds edc_context_build_system_prompt(struct edc_config *conf, const char *workdir)
{
    const char *workspace = conf->workspace;
    sds os_name = edc_os_name();

    sds identity = edc_context_get_identity(os_name, conf->edc_home, workspace, workdir);
    sds permissions = edc_context_build_permissions(conf);
    sds contract = edc_context_build_contract(workspace);
    sds project_context = load_project_context(workspace, workdir, conf->skip_context_files);
    sds skills = edc_context_load_skills(conf, workdir);

    sds system_prompt = sdsempty();
    system_prompt = sdscat(system_prompt, identity);
    system_prompt = sdscat(system_prompt, permissions);
    system_prompt = sdscat(system_prompt, contract);
    system_prompt = sdscatsds(system_prompt, project_context);
    system_prompt = sdscat(system_prompt, skills);

    if (g_tool_section_fn)
    {
        sds tools = g_tool_section_fn(g_tool_section_ctx);
        if (tools)
        {
            system_prompt = sdscatsds(system_prompt, tools);
            sdsfree(tools);
        }
    }
    system_prompt = sdscat(system_prompt, kSessionMemoryHint);

    sdsfree(os_name);

    sdsfree(identity);
    sdsfree(permissions);
    sdsfree(contract);
    sdsfree(project_context);
    sdsfree(skills);

    return system_prompt;
}

sds edc_context_render_todo_body(cJSON *items, int *out_completed)
{
    int total = items ? cJSON_GetArraySize(items) : 0;
    sds lines = sdsempty();
    int completed = 0;
    for (int i = 0; i < total; ++i)
    {
        cJSON *item = cJSON_GetArrayItem(items, i);
        char *status = cJSON_GetStringValue(cJSON_GetObjectItem(item, "status"));
        char *content = cJSON_GetStringValue(cJSON_GetObjectItem(item, "content"));
        char *priority = cJSON_GetStringValue(cJSON_GetObjectItem(item, "priority"));
        const char *st = status ? status : "pending";
        const char *ct = content ? content : "";
        const char *pri = priority ? priority : "";

        const char *marker;
        if (strcmp(st, "completed") == 0)
        {
            marker = "- [x]";
            completed += 1;
        }
        else if (strcmp(st, "cancelled") == 0)
        {
            marker = "- [-]";
        }
        else if (strcmp(st, "in_progress") == 0)
        {
            marker = "- [•]";
        }
        else
        {
            marker = "- [ ]";
        }

        if (pri && *pri)
            lines = sdscatprintf(lines, "%s %s [%s]\n", marker, ct, pri);
        else
            lines = sdscatprintf(lines, "%s %s\n", marker, ct);
    }
    if (out_completed)
        *out_completed = completed;
    return lines;
}

static const char *kTodoStateHeader = "## 🚨 CURRENT TASK SYSTEM STATE\n";
static const char *kTodoTurnHeader = "## 🛠️ INSTRUCTIONS FOR THIS TURN\n";
static const char *kTodoNoListState = "No todo list exists for this task yet.\n";

static const char *kTodoTurnGuide =
    "- Check the execution result of the last tool call.\n"
    "- If the item you are working on is fully finished, your NEXT SINGLE ACTION must be calling "
    "todowrite to update the state (mark it \"completed\", promote the next pending item to "
    "\"in_progress\", send the FULL updated list).\n"
    "- Do NOT jump to the next item until the current one is marked as [x].\n"
    "- When the whole list is done, keep the completed list — do not clear it or invent items.\n";

static const char *kTodoPlanningGuide =
    "- If the request is multi-step — several distinct steps or multiple tool calls (research, coding, "
    "debugging, batch edits, ...) — your FIRST action must be calling todowrite to create a "
    "step-by-step plan, then execute it.\n"
    "- Simple single-step requests or direct conversation do NOT need a todo list — just answer "
    "without creating one.\n";

sds edc_context_render_todo_reminder(cJSON *items)
{
    int has_list = items && cJSON_GetArraySize(items) > 0;
    sds content = sdsnew("<system-reminder>\n");
    content = sdscat(content, kTodoStateHeader);

    if (has_list)
    {
        sds body = edc_context_render_todo_body(items, NULL);
        content = sdscat(content, body);
        sdsfree(body);
    }
    else
    {
        content = sdscat(content, kTodoNoListState);
    }

    content = sdscat(content, "\n");
    content = sdscat(content, kTodoTurnHeader);

    content = sdscat(content, has_list ? kTodoTurnGuide : kTodoPlanningGuide);

    content = sdscat(content, "\n</system-reminder>");
    return content;
}

cJSON *edc_context_make_todo_reminder(struct edc_task *task)
{
    if (!task)
        return NULL;

    sds content = edc_context_render_todo_reminder(task->todos);

    cJSON *sys = cJSON_CreateObject();
    cJSON_AddStringToObject(sys, "role", "system");
    cJSON_AddStringToObject(sys, "content", content);
    sdsfree(content);
    return sys;
}

int edc_context_append_system_part(cJSON *msgs, struct edc_config *conf, struct edc_task_group *group,
                                   const char *workdir, sds *out_pristine)
{
    int appended = 0;
    if (!msgs)
        return 0;
    if (out_pristine)
        *out_pristine = NULL;

    if (group && edc_task_group_history_count(group) > 0)
    {
        cJSON *sys0 = edc_task_group_history_at(group, 0);
        if (sys0)
        {
            cJSON_AddItemToArray(msgs, sys0);
            appended++;
        }
    }
    else if (conf)
    {
        sds prompt = edc_context_build_system_prompt(conf, workdir);
        cJSON *sys = cJSON_CreateObject();
        cJSON_AddStringToObject(sys, "role", "system");
        cJSON_AddStringToObject(sys, "content", prompt);
        cJSON_AddItemToArray(msgs, sys);
        appended++;
        if (out_pristine)
            *out_pristine = sdsdup(prompt);
        sdsfree(prompt);
    }

    sds group_memory_text = NULL;
    if (group && group->memory_tokens > 0 && group->session)
        group_memory_text = edc_state_store_group_memory_load(group->session->session_id, group->group_id,
                                                              NULL, NULL, NULL);
    if (group_memory_text && sdslen(group_memory_text) > 0)
    {
        cJSON *mem = cJSON_CreateObject();
        cJSON_AddStringToObject(mem, "role", "system");
        sds rendered = edc_fold_files_render(group_memory_text, group->fold_files);
        sds mc = sdscatprintf(sdsempty(), "## Group Memory\n");
        /* The current discussion topic (group title) lives here, in the fold-stable prefix --
         * NOT in the per-request title hint. A rename only re-bakes this section on the next
         * fold, so the cacheable prefix stays stable until then. The summary below is the
         * detail behind this topic. */
        if (group && sdslen(group->title) > 0)
            mc = sdscatprintf(mc,
                              "## Current Discussion Topic: \"%s\"\n"
                              "This is the current topic of this chat group -- a short label for what has been "
                              "discussed so far (the summary below holds the detail). If the conversation shifts "
                              "to a substantially different topic, call the `group_title_update` tool with a new "
                              "short title (at most 8 words); otherwise keep it as is.\n",
                              group->title);
        mc = sdscatsds(mc, rendered);
        cJSON_AddStringToObject(mem, "content", mc);
        cJSON_AddItemToArray(msgs, mem);
        sdsfree(mc);
        sdsfree(rendered);
        appended++;
    }
    if (group_memory_text)
        sdsfree(group_memory_text);

    return appended;
}

static int64_t est_turn_from(struct edc_turn *turn, int from)
{
    if (!turn)
        return 0;
    if (from < 0)
        from = 0;
    if (from >= turn->msg_count)
        return 0;
    return edc_turn_tokens_from(turn, from);
}

extern int64_t edc_context_group_ctx_tokens(struct edc_task_group *group, bool *out_estimated)
{
    if (out_estimated)
        *out_estimated = false;
    if (!group)
        return 0;

    int64_t best = 0;
    bool best_estimated = false;

    struct edc_task *t;
    LL_FOREACH2(group->members, t, group_next)
    {
        if (edc_task_is_memory_sink(t))
            continue;
        if (t->last_total_tokens <= 0 || t->last_hist_len <= 0)
            continue;
        if (t->last_fold_epoch != group->fold_epoch)
            continue;

        int64_t tail = 0;
        {
            const int n = edc_task_group_history_count(group);
            const int from = t->last_hist_len;
            if (from < n)
                tail += edc_task_group_history_tokens(group, from, n);
        }
        tail += est_turn_from(t->active_turn, t->last_turn_len);

        int64_t candidate = t->last_total_tokens + tail;
        if (candidate > best)
        {
            best = candidate;
            best_estimated = (tail > 0);
        }
    }
    if (best > 0)
    {
        if (out_estimated)
            *out_estimated = best_estimated;
        return best;
    }

    int64_t est = 0;
    if (group)
        est += group->memory_tokens;
    est += edc_fold_files_token_estimate(group->fold_files);
    if (edc_task_group_history_count(group) > 0)
    {
        est += edc_task_group_history_tokens(group, 0, -1);
    }
    int64_t widest_turn = 0;
    LL_FOREACH2(group->members, t, group_next)
    {
        if (edc_task_is_memory_sink(t))
            continue;
        int turn_from = (t->active_turn && t->active_turn->folded_prefix > 0) ? t->active_turn->folded_prefix : 0;
        int64_t turn_est = est_turn_from(t->active_turn, turn_from);
        if (turn_est > widest_turn)
            widest_turn = turn_est;
    }
    est += widest_turn;

    if (out_estimated && est > 0)
        *out_estimated = true;
    return est;
}
