#include "edc_toolset.h"
#include "edc_toolbox.h"
#include "edc_task_group.h"
#include "edc_utf8.h"
#include "log.h"

#include <stdlib.h>
#include <string.h>

/* Pi agent caps its indirect-tool sections at 4KB so the cached system prefix
 * stays small even when an OpenAPI MCP server exposes hundreds of tools. Names
 * are always listed; descriptions shrink to fit and the rest are discovered via
 * `tool_search`. */
#define EDC_TOOL_SECTION_MAX_BYTES 4096

static const char *entry_name(cJSON *entry)
{
    if (!entry)
        return NULL;
    cJSON *fn = cJSON_GetObjectItem(entry, "function");
    if (fn)
    {
        cJSON *name = cJSON_GetObjectItem(fn, "name");
        if (name && cJSON_IsString(name))
            return name->valuestring;
    }
    cJSON *name = cJSON_GetObjectItem(entry, "name");
    if (name && cJSON_IsString(name))
        return name->valuestring;
    return NULL;
}

static int cmp_entries(const void *a, const void *b)
{
    const char *na = entry_name(*(cJSON *const *)a);
    const char *nb = entry_name(*(cJSON *const *)b);
    if (!na)
        return nb ? -1 : 0;
    if (!nb)
        return 1;
    return strcmp(na, nb);
}

static cJSON *sorted_copy(cJSON *arr)
{
    cJSON *out = cJSON_CreateArray();
    int n = arr ? cJSON_GetArraySize(arr) : 0;
    if (n == 0)
        return out;

    cJSON **items = (cJSON **)malloc(sizeof(*items) * (size_t)n);
    if (!items)
        return out;
    for (int i = 0; i < n; i++)
        items[i] = cJSON_GetArrayItem(arr, i);
    qsort(items, (size_t)n, sizeof(*items), cmp_entries);
    for (int i = 0; i < n; i++)
    {
        cJSON *dup = cJSON_Duplicate(items[i], 1);
        if (dup)
            cJSON_AddItemToArray(out, dup);
    }
    free(items);
    return out;
}

static int find_index(cJSON *arr, const char *name)
{
    if (!arr || !name)
        return -1;
    for (int i = 0; i < cJSON_GetArraySize(arr); i++)
    {
        const char *have = entry_name(cJSON_GetArrayItem(arr, i));
        if (have && strcmp(have, name) == 0)
            return i;
    }
    return -1;
}

cJSON *edc_toolset_initial(struct edc_toolbox *tb, uint32_t scope)
{
    cJSON *unsorted = cJSON_CreateArray();
    if (tb)
    {
        struct edc_tool *tool, *tmp;
        HASH_ITER(hh, tb->tools, tool, tmp)
        {
            if (tool->exposure != EDC_TOOL_EXPOSURE_DIRECT)
                continue;
            if ((tool->scope & scope) == 0)
                continue;
            cJSON *entry = edc_tool_to_schema(tool);
            if (entry)
                cJSON_AddItemToArray(unsorted, entry);
        }
    }
    cJSON *sorted = sorted_copy(unsorted);
    cJSON_Delete(unsorted);
    return sorted;
}

cJSON *edc_toolset_replay(cJSON *initial, cJSON *history, bool *has_non_additive)
{
    cJSON *cur = initial ? cJSON_Duplicate(initial, 1) : cJSON_CreateArray();
    bool non_additive = false;

    int n = history ? cJSON_GetArraySize(history) : 0;
    for (int i = 0; i < n; i++)
    {
        cJSON *msg = cJSON_GetArrayItem(history, i);
        cJSON *role = cJSON_GetObjectItem(msg, "role");
        if (!role || !cJSON_IsString(role) || strcmp(role->valuestring, "system") != 0)
            continue;

        cJSON *removed = cJSON_GetObjectItem(msg, "tools_removed");
        if (cJSON_IsArray(removed))
        {
            if (cJSON_GetArraySize(removed) > 0)
                non_additive = true;
            cJSON *entry = NULL;
            cJSON_ArrayForEach(entry, removed)
            {
                int at = find_index(cur, entry_name(entry));
                if (at >= 0)
                    cJSON_DeleteItemFromArray(cur, at);
            }
        }

        cJSON *added = cJSON_GetObjectItem(msg, "tools_added");
        if (cJSON_IsArray(added))
        {
            cJSON *entry = NULL;
            cJSON_ArrayForEach(entry, added)
            {
                const char *name = entry_name(entry);
                if (!name)
                    continue;
                int at = find_index(cur, name);
                if (at >= 0)
                {
                    non_additive = true;
                    cJSON *dup = cJSON_Duplicate(entry, 1);
                    if (dup)
                        cJSON_ReplaceItemInArray(cur, at, dup);
                }
                else
                {
                    cJSON *dup = cJSON_Duplicate(entry, 1);
                    if (dup)
                        cJSON_AddItemToArray(cur, dup);
                }
            }
        }
    }

    cJSON *sorted = sorted_copy(cur);
    cJSON_Delete(cur);
    if (has_non_additive)
        *has_non_additive = non_additive;
    return sorted;
}

static void drop_non_direct(struct edc_toolbox *tb, cJSON *set)
{
    if (!tb || !set)
        return;
    for (int i = cJSON_GetArraySize(set) - 1; i >= 0; i--)
    {
        const char *name = entry_name(cJSON_GetArrayItem(set, i));
        if (!name)
            continue;
        struct edc_tool *tool = NULL;
        HASH_FIND_STR(tb->tools, name, tool);
        if (tool && tool->exposure != EDC_TOOL_EXPOSURE_DIRECT)
            cJSON_DeleteItemFromArray(set, i);
    }
}

cJSON *edc_toolset_resolve(struct edc_toolbox *tb, cJSON *history, uint32_t scope)
{
    cJSON *initial = edc_toolset_initial(tb, scope);
    bool non_additive = false;
    cJSON *current = edc_toolset_replay(initial, history, &non_additive);
    cJSON_Delete(initial);

    drop_non_direct(tb, current);
    if (non_additive)
        log_debug("toolset: the transcript's deltas are non-additive (removal/redefinition)");
    return current;
}

bool edc_toolset_note_change(struct edc_toolbox *tb, struct edc_task_group *group, cJSON *added_schemas,
                             const char **removed_names, size_t n_removed, const char *reason)
{
    if (!tb || !group)
        return false;
    const int n_added = added_schemas ? cJSON_GetArraySize(added_schemas) : 0;
    if (n_added == 0 && n_removed == 0)
        return false;

    const char *why = reason && *reason ? reason : "unspecified";

    sds text = sdscatprintf(sdsempty(), "Tool set changed (%s).", why);
    if (n_added > 0)
    {
        text = sdscat(text, "\nAdded:");
        for (int i = 0; i < n_added; i++)
        {
            const char *name = entry_name(cJSON_GetArrayItem(added_schemas, i));
            text = sdscatprintf(text, "%s %s", i ? "," : "", name ? name : "?");
        }
        text = sdscat(text, ". Their definitions may not be in this request; call them by name.");
    }
    if (n_removed > 0)
    {
        text = sdscat(text, "\nRemoved:");
        for (size_t i = 0; i < n_removed; i++)
            text = sdscatprintf(text, "%s %s", i ? "," : "", removed_names[i] ? removed_names[i] : "?");
        text = sdscat(text, ". They are no longer callable.");
    }

    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "role", "system");
    cJSON_AddStringToObject(msg, "content", text);
    cJSON_AddStringToObject(msg, "toolset_reason", why);
    if (n_added > 0)
        cJSON_AddItemToObject(msg, "tools_added", cJSON_Duplicate(added_schemas, 1));
    if (n_removed > 0)
    {
        cJSON *removed = cJSON_AddArrayToObject(msg, "tools_removed");
        for (size_t i = 0; i < n_removed; i++)
        {
            cJSON *entry = cJSON_CreateObject();
            cJSON_AddStringToObject(entry, "name", removed_names[i] ? removed_names[i] : "");
            cJSON_AddItemToArray(removed, entry);
        }
    }
    sdsfree(text);

    char *before = group->tools_decl ? cJSON_PrintUnformatted(group->tools_decl) : NULL;
    edc_task_group_history_add_owned(group, msg);
    cJSON_Delete(group->tools_decl);
    {
        cJSON *hist = edc_task_group_history_msgs(group, 0, -1);
        group->tools_decl = edc_toolset_resolve(tb, hist, EDC_TOOL_SCOPE_NORMAL);
        if (hist)
            cJSON_Delete(hist);
    }
    char *after = group->tools_decl ? cJSON_PrintUnformatted(group->tools_decl) : NULL;

    sds section = edc_toolset_render_prompt(tb, EDC_TOOL_SCOPE_NORMAL, group->tools_decl);
    if (section && sdslen(section) > 0)
    {
        sds content = sdsnew(cJSON_GetStringValue(cJSON_GetObjectItem(msg, "content")));
        content = sdscat(content,
                         "\nThe tool section in the system prompt above is out of date. This is the current "
                         "one and it supersedes it:");
        content = sdscatsds(content, section);
        cJSON_ReplaceItemInObject(msg, "content", cJSON_CreateString(content));
        sdsfree(content);
    }
    if (section)
        sdsfree(section);

    if (!group->tool_deltas)
        group->tool_deltas = cJSON_CreateArray();
    cJSON_AddItemToArray(group->tool_deltas, cJSON_Duplicate(msg, 1));

    const bool changed = (before == NULL) != (after == NULL) ||
                         (before && after && strcmp(before, after) != 0);
    if (changed)
        group->toolset_epoch++;
    log_info("toolset: group %s reason=%s +%d -%zu epoch=%u cache=%s", edc_id_str(group->group_id),
             why, n_added, n_removed, group->toolset_epoch, changed ? "reset" : "kept");
    if (before)
        cJSON_free(before);
    if (after)
        cJSON_free(after);
    return true;
}

static int cmp_tools_by_name(const void *a, const void *b)
{
    const struct edc_tool *ta = *(const struct edc_tool *const *)a;
    const struct edc_tool *tb_ = *(const struct edc_tool *const *)b;
    return strcmp(ta->name, tb_->name);
}

static bool decl_has(cJSON *decl, const char *name)
{
    if (!decl || !name)
        return false;
    for (int i = 0; i < cJSON_GetArraySize(decl); i++)
    {
        const char *have = entry_name(cJSON_GetArrayItem(decl, i));
        if (have && strcmp(have, name) == 0)
            return true;
    }
    return false;
}

static struct edc_tool *tool_by_name(struct edc_toolbox *tb, const char *name)
{
    struct edc_tool *tool = NULL;
    if (tb && name)
        HASH_FIND_STR(tb->tools, name, tool);
    return tool;
}

static void append_rules(sds *out, struct edc_toolbox *tb, cJSON *decl)
{
    const bool exec = decl_has(decl, "exec_shell");
    const bool grep = decl_has(decl, "grep");
    const bool find = decl_has(decl, "find");

    sds rules = sdsempty();
    if (exec && !grep && !find)
        rules = sdscat(rules,
                       "- Use exec_shell for searching and listing: this session has no grep/find tool.\n");
    if (grep && find)
        rules = sdscat(rules, "- Prefer grep/find over exec_shell when searching file contents.\n");
    if (exec && decl_has(decl, "read_file"))
        rules = sdscat(rules, "- Read files with read_file, not `cat`/`head`/`tail`/`sed` in exec_shell: it is "
                              "bounded, pages with offset, and a read stays visible in the transcript.\n");
    if (exec && decl_has(decl, "edit_file"))
        rules = sdscat(rules, "- Change a file with edit_file, not `sed -i`: exact, shown as a diff, and refused "
                              "rather than guessed when old_text is ambiguous.\n");
    if (exec && decl_has(decl, "write_file"))
        rules = sdscat(rules, "- Create or replace a whole file with write_file, not a heredoc or a shell "
                              "redirect: there is no quoting or delimiter to get wrong.\n");
    if (decl_has(decl, "read_file") && decl_has(decl, "edit_file"))
        rules = sdscat(rules,
                       "- Read a file before editing it: edit_file's old_text must match the file byte for byte.\n");

    for (int i = 0; decl && i < cJSON_GetArraySize(decl); i++)
    {
        const char *name = entry_name(cJSON_GetArrayItem(decl, i));
        struct edc_tool *tool = tool_by_name(tb, name);
        if (!tool || !tool->guidelines || sdslen(tool->guidelines) == 0)
            continue;
        int lines = 0;
        char **parts = sdssplitlen(tool->guidelines, (ssize_t)sdslen(tool->guidelines), "\n", 1, &lines);
        for (int li = 0; parts && li < lines; li++)
        {
            sds line = sdstrim(sdsnew(parts[li]), " \t");
            if (sdslen(line) > 0)
                rules = sdscatprintf(rules, "- %s: %s\n", name, line);
            sdsfree(line);
        }
        if (parts)
            sdsfreesplitres(parts, lines);
    }

    if (sdslen(rules) > 0)
        *out = sdscatprintf(*out, "\nRules:\n%s", rules);
    sdsfree(rules);
}

/* Append a snippet, truncated on a UTF-8 character boundary to fit `max_bytes`. */
static void append_bounded_snippet(sds *out, const char *snippet, size_t max_bytes)
{
    if (!snippet || !*snippet || max_bytes < 4)
        return;
    size_t len = strlen(snippet);
    size_t used = 0;
    while (used < len)
    {
        size_t seq = edc_utf8_seq_len((const unsigned char *)snippet + used, len - used);
        if (seq == 0)
            seq = 1;
        if (used + seq > max_bytes)
            break;
        used += seq;
    }
    if (used == 0)
        return;
    *out = sdscat(*out, " (");
    *out = sdscatlen(*out, snippet, used);
    *out = sdscat(*out, "…)");
}

sds edc_toolset_render_prompt(struct edc_toolbox *tb, uint32_t scope, cJSON *decl)
{
    cJSON *own = NULL;
    if (!decl)
    {
        own = edc_toolset_initial(tb, scope);
        decl = own;
    }

    struct edc_tool **by_name = NULL;
    size_t n_by_name = 0;
    if (tb)
    {
        size_t total = (size_t)HASH_COUNT(tb->tools);
        if (total > 0)
            by_name = (struct edc_tool **)malloc(sizeof(*by_name) * total);
        if (by_name)
        {
            struct edc_tool *tool, *tmp;
            HASH_ITER(hh, tb->tools, tool, tmp)
            {
                if (tool->exposure != EDC_TOOL_EXPOSURE_DEFERRED)
                    continue;
                if ((tool->scope & scope) == 0)
                    continue;
                if (decl_has(decl, tool->name))
                    continue;
                by_name[n_by_name++] = tool;
            }
            if (n_by_name > 1)
                qsort(by_name, n_by_name, sizeof(*by_name), cmp_tools_by_name);
        }
    }

    const int n = cJSON_GetArraySize(decl);
    if (n == 0 && n_by_name == 0)
    {
        free(by_name);
        cJSON_Delete(own);
        return sdsempty();
    }

    sds out = sdsnew("\n<tools>\n## Tools\n\n");
    for (int i = 0; i < n; i++)
    {
        const char *name = entry_name(cJSON_GetArrayItem(decl, i));
        struct edc_tool *tool = tool_by_name(tb, name);
        if (tool && tool->snippet && sdslen(tool->snippet) > 0)
            out = sdscatprintf(out, "- %s: %s\n", name, tool->snippet);
        else
            out = sdscatprintf(out, "- %s\n", name ? name : "?");
    }
    append_rules(&out, tb, decl);

    if (n_by_name > 0)
    {
        /* Pi-style deferred discovery: a static intro (unchanged as MCP servers connect,
         * protecting the cached prefix), all tool names first, and descriptions only while
         * the 4KB section budget lasts. tool_search covers everything omitted. */
        out = sdscat(out, "\nDeferred MCP tools (call tool_search to discover descriptions, "
                          "then invoke by exact name):\n");
        size_t head_len = sdslen(out);
        size_t names_len = 0;
        for (size_t i = 0; i < n_by_name; i++)
            names_len += strlen(by_name[i]->name) + 3; /* "- " + "\n" */
        size_t remaining = (head_len + names_len + 128 <= EDC_TOOL_SECTION_MAX_BYTES)
                               ? EDC_TOOL_SECTION_MAX_BYTES - head_len - names_len - 128
                               : 0;
        size_t desc_count = 0;
        for (size_t i = 0; i < n_by_name; i++)
            if (by_name[i]->snippet && sdslen(by_name[i]->snippet) > 0) desc_count++;
        size_t per_desc = desc_count > 0 ? remaining / desc_count : 0;
        if (per_desc > 120)
            per_desc = 120;

        for (size_t i = 0; i < n_by_name; i++)
        {
            out = sdscatprintf(out, "- %s", by_name[i]->name);
            if (per_desc >= 10 && by_name[i]->snippet && sdslen(by_name[i]->snippet) > 0)
                append_bounded_snippet(&out, by_name[i]->snippet, per_desc - 2);
            out = sdscat(out, "\n");
        }
        if (per_desc < 10)
            out = sdscat(out, "Use tool_search to find tools by name or description.\n");
    }

    out = sdscat(out, "</tools>\n");
    free(by_name);
    cJSON_Delete(own);
    return out;
}
