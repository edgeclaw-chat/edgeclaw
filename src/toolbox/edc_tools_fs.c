#include "edc_compat.h"
#include "edc_error.h"
#include "edc_file_utils.h"
#include "edc_platform.h"
#include "edc_sandbox.h"
#include "edc_scheduler.h"
#include "edc_syntax_lang.h"
#include "edc_string_utils.h"
#include "edc_toolbox.h"
#include "edc_utf8.h"
#include "edc_tools.h"
#include "sds.h"
#include "utarray.h"
#include <edc_param_types.h>
#include <inttypes.h> /* PRId64 */
#include <string.h>
#include "edc_list.h"

static UT_icd ut_size_t_icd = {sizeof(size_t), NULL, NULL, NULL};
static UT_icd ut_int64_icd = {sizeof(int64_t), NULL, NULL, NULL};
static UT_icd ut_uint_icd = {sizeof(unsigned int), NULL, NULL, NULL};

struct fs_job
{
    uv_work_t req;
    struct edc_toolbox_call_ctx *ctx;
    void (*callback)(struct edc_toolbox_call_ctx *, sds, EdcError *);
    sds (*io)(struct fs_job *, EdcError **);
    sds safe_path;
    sds arg_path;
    sds header;
    const char *highlight_lang;
    bool highlight_result;
    sds content;
    sds old_text;                            /* edit_file */
    sds new_text;
    int64_t offset;
    int64_t limit;
    bool replace_all;
    int64_t occurrence;
    int64_t line_hint;
    int64_t expected_replacements;
    sds result;
    sds diff;
    EdcError *error;
};

static void edc_fs_work_cb(uv_work_t *req)
{
    struct fs_job *job = (struct fs_job *)req->data;
    job->result = job->io(job, &job->error);
}

static void edc_fs_after_cb(uv_work_t *req, int status)
{
    (void)status;
    struct fs_job *job = (struct fs_job *)req->data;

    if (job->header)
    {
        const char *content = NULL;
        const char *lang = NULL;
        sds diff_tag = NULL;
        if (job->diff)
        {
            content = job->diff;
            diff_tag = job->highlight_lang ? sdscatprintf(sdsempty(), "diff:%s", job->highlight_lang)
                                           : sdsnew("diff");
            lang = diff_tag;
        }
        else if (job->result)
        {
            content = job->result;
            lang = job->highlight_result ? job->highlight_lang : NULL;
        }
        if (content && lang)
            edc_toolbox_emit_tool_message_code(job->ctx, job->header, content, lang);
        else if (content)
            edc_toolbox_emit_tool_message_plain(job->ctx, job->header, content);
        if (diff_tag)
            sdsfree(diff_tag);
    }
    job->callback(job->ctx, job->result, job->error);

    if (job->safe_path)
        sdsfree(job->safe_path);
    if (job->arg_path)
        sdsfree(job->arg_path);
    if (job->header)
        sdsfree(job->header);
    if (job->content)
        sdsfree(job->content);
    if (job->old_text)
        sdsfree(job->old_text);
    if (job->new_text)
        sdsfree(job->new_text);
    if (job->diff)
        sdsfree(job->diff);
    free(job);
}

static struct fs_job *edc_fs_job_new(struct edc_toolbox_call_ctx *ctx,
                                     void (*callback)(struct edc_toolbox_call_ctx *, sds, EdcError *),
                                     sds (*io)(struct fs_job *, EdcError **), const char *tool_name,
                                     const char *arg_path, sds safe_path)
{
    struct fs_job *job = calloc(1, sizeof(*job));
    job->req.data = job;
    job->ctx = ctx;
    job->callback = callback;
    job->io = io;
    job->safe_path = safe_path;
    job->arg_path = sdsnew(arg_path ? arg_path : "");
    job->highlight_lang = edc_syntax_lang_for_path(arg_path);
    if (tool_name)
        job->header = sdscatprintf(sdsempty(), "%s %s", tool_name, arg_path ? arg_path : "");
    return job;
}

static void edc_fs_kick_path_tool(struct edc_toolbox_call_ctx *ctx, cJSON *args, const char *tool_name, bool write,
                                  void (*callback)(struct edc_toolbox_call_ctx *, sds, EdcError *),
                                  sds (*io)(struct fs_job *, EdcError **),
                                  void (*fill)(struct fs_job *, cJSON *))
{
    const char *path = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, "path"));
    EdcError *error = NULL;
    sds safe = edc_sandbox_verify_path_at(ctx->tb->conf, edc_scheduler_task_workdir(ctx->task),
                                          path, write, &error);
    if (!safe)
    {
        callback(ctx, NULL, error);
        return;
    }
    struct fs_job *job = edc_fs_job_new(ctx, callback, io, tool_name, path, safe);
    if (fill)
        fill(job, args);
    uv_queue_work(ctx->tb->scheduler->loop, &job->req, edc_fs_work_cb, edc_fs_after_cb);
}

struct edc_list_dir_ctx
{
    sds result;
};

static void edc_tool_list_dir_cb(const char *name, int type, void *userdata)
{
    struct edc_list_dir_ctx *lctx = (struct edc_list_dir_ctx *)userdata;
    const char *prefix = (type == UV_DIRENT_DIR) ? "[DIR]  " : "[FILE] ";
    lctx->result = sdscatprintf(lctx->result, "%s%s\n", prefix, name);
}

sds edc_fs_strip_bom_for_tool(sds content, bool bom_is_metadata, bool *had_bom)
{
    if (had_bom)
        *had_bom = false;
    if (!content || !bom_is_metadata)
        return content;
    if (sdslen(content) < 3 || memcmp(content, "\xEF\xBB\xBF", 3) != 0)
        return content;

    if (had_bom)
        *had_bom = true;
    return edc_str_strip_utf8_bom(content);
}

#define EDC_READ_MAX_LINES ((int64_t)2000)
#define EDC_READ_MAX_BYTES ((size_t)64 * 1024)

static int64_t count_lines(const char *p, size_t len)
{
    if (len == 0)
        return 0;
    int64_t n = 0;
    const char *q = p;
    const char *end = p + len;
    while ((q = memchr(q, '\n', (size_t)(end - q))) != NULL)
    {
        n++;
        q++;
    }
    return (p[len - 1] == '\n') ? n : n + 1;
}

static sds edc_fs_format_file_window(const char *body, size_t body_len, int64_t offset, int64_t taken,
                                     int64_t total, bool line_cut, bool whole, bool has_more)
{
    sds out = sdsempty();
    if (!whole)
    {
        if (total >= 0)
            out = sdscatprintf(out, "[lines %" PRId64 "-%" PRId64 " of %" PRId64 "%s]\n", offset,
                               offset + taken - 1, total, line_cut ? ", cut at 64 KiB" : "");
        else
            out = sdscatprintf(out, "[lines %" PRId64 "-%" PRId64 "%s]\n", offset, offset + taken - 1,
                               line_cut ? ", cut at 64 KiB" : "");
    }
    out = sdscatlen(out, body, body_len);

    if (line_cut)
        out = sdscat(out, "\n[that line is longer than 64 KiB and was cut]\n");
    else if (!whole && has_more)
        out = sdscatprintf(out, "\n[more lines follow: pass offset=%" PRId64 " to continue]\n", offset + taken);
    return out;
}

sds edc_fs_read_file_window(const char *p, size_t len, int64_t offset, int64_t limit_in)
{
    const int64_t total = count_lines(p, len);
    const int64_t limit = (limit_in > 0) ? limit_in : EDC_READ_MAX_LINES;
    if (offset < 1)
        offset = 1;

    if (total == 0 || offset > total)
        return sdscatprintf(sdsempty(), "[no line %" PRId64 ": the file has %" PRId64 " line(s)]\n", offset, total);

    size_t pos = 0, start = 0, stop = 0;
    int64_t lineno = 0, taken = 0;
    while (pos < len)
    {
        size_t nl = pos;
        while (nl < len && p[nl] != '\n')
            nl++;
        const size_t line_end = (nl < len) ? nl + 1 : nl;
        lineno++;

        if (lineno < offset)
        {
            pos = line_end;
            continue;
        }
        if (taken >= limit)
            break;
        if (taken == 0)
            start = pos;
        else if ((line_end - start) > EDC_READ_MAX_BYTES)
            break;
        stop = line_end;
        taken++;
        pos = line_end;
    }

    size_t body_len = stop - start;
    const bool line_cut = body_len > EDC_READ_MAX_BYTES;
    if (line_cut)
        body_len = EDC_READ_MAX_BYTES;

    const bool whole = (offset == 1) && (taken == total) && (stop == len) && !line_cut;
    const bool has_more = (offset + taken - 1) < total;
    return edc_fs_format_file_window(p + start, body_len, offset, taken, total, line_cut, whole, has_more);
}

static sds edc_tool_read_file_io(struct fs_job *job, EdcError **error)
{
    const int64_t offset = job->offset > 0 ? job->offset : 1;
    const int64_t limit = job->limit > 0 ? job->limit : EDC_READ_MAX_LINES;

    int64_t taken = 0;
    int64_t total = 0;
    bool line_cut = false;
    bool at_eof = false;
    sds body = edc_file_read_line_window(job->safe_path, offset, limit, EDC_READ_MAX_BYTES, &taken, &total,
                                         &line_cut, false, &at_eof, error);
    if (!body)
        return NULL;

    if (taken == 0 || total == 0)
    {
        sds msg = sdscatprintf(sdsempty(), "[no line %" PRId64 ": the file has %" PRId64 " line(s)]\n",
                               offset, total);
        sdsfree(body);
        return msg;
    }

    if (offset == 1)
        body = edc_fs_strip_bom_for_tool(body, edc_platform_bom_is_metadata(), NULL);

    const bool whole = (offset == 1) && (total >= 0) && (taken == total) && !line_cut;
    const bool has_more = (total >= 0) ? (offset + taken - 1) < total : true;
    (void)at_eof;
    sds out = edc_fs_format_file_window(body, sdslen(body), offset, taken, total, line_cut, whole, has_more);
    sdsfree(body);
    return out;
}

static sds edc_tool_write_file_io(struct fs_job *job, EdcError **error)
{
    sds parent = edc_path_dirname(job->safe_path);
    if (!edc_dir_create_with_parents(parent, 0755, error))
    {
        sdsfree(parent);
        return NULL;
    }
    sdsfree(parent);

    if (!edc_file_write(job->safe_path, job->content, -1, error))
        return NULL;

    sds result = sdsnew("");
    result = sdscatprintf(result, "Successfully wrote to file %s", job->arg_path);
    return result;
}

static sds edc_tool_list_dir_io(struct fs_job *job, EdcError **error)
{
    EdcError *gerror = NULL;
    struct edc_list_dir_ctx lctx = {.result = sdsnew("")};
    bool ok = edc_dir_foreach(job->safe_path, edc_tool_list_dir_cb, &lctx, &gerror);
    if (!ok)
    {
        sdsfree(lctx.result);
        edc_error_set(error, EDC_ERR_FAILED, "%s", gerror->message);
        edc_error_free(gerror);
        return NULL;
    }
    return lctx.result;
}

static void read_file_fill(struct fs_job *job, cJSON *args)
{
    job->highlight_result = true;
    cJSON *j = cJSON_GetObjectItemCaseSensitive(args, "offset");
    if (j && cJSON_IsNumber(j) && j->valuedouble > 0)
        job->offset = (int64_t)j->valuedouble;
    j = cJSON_GetObjectItemCaseSensitive(args, "limit");
    if (j && cJSON_IsNumber(j) && j->valuedouble > 0)
        job->limit = (int64_t)j->valuedouble;
}

static void edc_tool_exec_read_file_async(struct edc_toolbox_call_ctx *ctx, struct edc_tool *tool, cJSON *args,
                                          void (*callback)(struct edc_toolbox_call_ctx *, sds, EdcError *))
{
    (void)tool;
    edc_fs_kick_path_tool(ctx, args, "read_file", false, callback, edc_tool_read_file_io, read_file_fill);
}

static void edc_tool_create_read_file(struct edc_toolbox *tb)
{
    const char *name = "read_file";
    const char *desc = "Read the contents of a file at the given path.";
    struct edc_tool_param *params = NULL;
    EDC_LL_APPEND(struct edc_tool_param, params, edc_tool_param_new("path", edc_param_str_type("The file path to read", NULL), true));
    EDC_LL_APPEND(struct edc_tool_param, params, edc_tool_param_new("offset", edc_param_int_type("1-based line to start from (default 1)", 1, G_MAXINT64), false));
    EDC_LL_APPEND(struct edc_tool_param, params, edc_tool_param_new("limit", edc_param_int_type("How many lines to read (default 2000)", 1, 100000), false));
    struct edc_tool *tool = edc_tool_new(name, desc, params, edc_tool_exec_read_file_async);
    edc_tool_set_snippet(tool, "Read a file (whole or a line range); preferred over cat/head/tail");
    edc_tool_set_guidelines(tool, "A read returns at most 2000 lines or 64 KiB regardless of the file's "
                                  "size; when a file is longer the first line says which lines you got, and "
                                  "offset fetches the rest.");
    edc_tool_set_keep_full_output(tool, true);
    edc_toolbox_register(tb, tool);
}

static void edc_tool_exec_write_file_async(struct edc_toolbox_call_ctx *ctx, struct edc_tool *tool, cJSON *args,
                                           void (*callback)(struct edc_toolbox_call_ctx *, sds, EdcError *))
{
    (void)tool;
    const char *path = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, "path"));
    const char *content = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, "content"));
    EdcError *error = NULL;
    sds safe = edc_sandbox_verify_path_at(ctx->tb->conf, edc_scheduler_task_workdir(ctx->task),
                                          path, true, &error);
    if (!safe)
    {
        callback(ctx, NULL, error);
        return;
    }
    struct fs_job *job = edc_fs_job_new(ctx, callback, edc_tool_write_file_io, "write_file", path, safe);
    job->content = content ? sdsnew(content) : NULL;
    uv_queue_work(ctx->tb->scheduler->loop, &job->req, edc_fs_work_cb, edc_fs_after_cb);
}

static void edc_tool_create_write_file(struct edc_toolbox *tb)
{
    const char *name = "write_file";
    const char *desc = "Write the contents of a file at the given path.";

    struct edc_tool_param *params = NULL;
    EDC_LL_APPEND(struct edc_tool_param, params, edc_tool_param_new("path", edc_param_str_type("The file path to write", NULL), true));
    EDC_LL_APPEND(struct edc_tool_param, params, edc_tool_param_new("content", edc_param_str_type("The content to write", NULL), true));

    struct edc_tool *tool = edc_tool_new(name, desc, params, edc_tool_exec_write_file_async);
    edc_tool_set_snippet(tool, "Write a file; preferred over a shell heredoc (nothing to escape)");
    edc_tool_set_guidelines(tool, "The content is written as given, with no shell quoting or heredoc delimiter to "
                                  "escape, and missing parent directories are created.");
    edc_toolbox_register(tb, tool);
}

static void edc_tool_exec_list_dir_async(struct edc_toolbox_call_ctx *ctx, struct edc_tool *tool, cJSON *args,
                                         void (*callback)(struct edc_toolbox_call_ctx *, sds, EdcError *))
{
    (void)tool;
    edc_fs_kick_path_tool(ctx, args, "list_dir", false, callback, edc_tool_list_dir_io, NULL);
}

static void edc_tool_create_list_dir(struct edc_toolbox *tb)
{
    const char *name = "list_dir";
    const char *desc = "List the contents of a directory at the given path.";

    struct edc_tool_param *params = NULL;
    EDC_LL_APPEND(struct edc_tool_param, params, edc_tool_param_new("path", edc_param_str_type("The directory path to list", NULL), true));
    struct edc_tool *tool = edc_tool_new(name, desc, params, edc_tool_exec_list_dir_async);
    edc_tool_set_snippet(tool, "List one directory level; preferred over ls");
    edc_tool_set_guidelines(tool, "One level only -- it does not recurse; use find to match names across a tree. "
                                  "Entries come out one per line, tagged [DIR]/[FILE], with no ls styling to read "
                                  "around.");
    edc_toolbox_register(tb, tool);
}

static sds edc_edit_file_try_create(const char *path, sds safe_path, const char *old_text, const char *new_text,
                                    EdcError **error)
{
    if (!edc_file_exists(safe_path))
    {
        if (old_text && old_text[0] == '\0')
        {
            sds parent = edc_path_dirname(safe_path);
            edc_dir_create_with_parents(parent, 0755, NULL);
            sdsfree(parent);
            if (!edc_file_write(safe_path, new_text, -1, error))
            {
                return NULL;
            }
            sds msg = sdscatprintf(sdsempty(), "Successfully created %s", path);
            return msg;
        }
        edc_error_set(error, EDC_ERR_EXEC, "Error: File not found: %s", path);
        return NULL;
    }

    if (old_text && old_text[0] == '\0')
    {
#define EDC_CREATE_PROBE_BYTES ((size_t)64 * 1024)
        EdcError *gerror = NULL;
        sds head = edc_file_read_range(safe_path, 0, EDC_CREATE_PROBE_BYTES, &gerror);
        if (!head)
        {
            if (gerror)
            {
                edc_error_set(error, EDC_ERR_FAILED, "%s", gerror->message);
                edc_error_free(gerror);
            }
            return NULL;
        }
        const bool full_probe = (sdslen(head) == EDC_CREATE_PROBE_BYTES);
        sdstrim(head, " \t\r\n");
        if (head[0] != '\0')
        {
            sdsfree(head);
            edc_error_set(error, EDC_ERR_EXEC, "Error: Cannot create file — %s already exists and is not empty.", path);
            return NULL;
        }
        sdsfree(head);
        if (full_probe)
        {
            edc_error_set(error, EDC_ERR_EXEC,
                          "Error: '%s' starts with nothing but whitespace but is larger than %zu bytes, so its "
                          "remaining content cannot be checked without reading it all; use write_file to "
                          "replace it outright.",
                          path, EDC_CREATE_PROBE_BYTES);
            return NULL;
        }
        if (!edc_file_write(safe_path, new_text, -1, error))
        {
            return NULL;
        }
        sds msg = sdscatprintf(sdsempty(), "Successfully edited %s", path);
        return msg;
    }

    return NULL;
}

static int edit_file_eol_of(const char *text, size_t len)
{
    for (size_t i = 0; i < len; i++)
        if (text[i] == '\n')
            return (i > 0 && text[i - 1] == '\r') ? 2 : 1;
    return 0;
}

static sds edit_file_respell_eol(const char *text, int eol)
{
    const char *nl = (eol == 2) ? "\r\n" : "\n";
    const size_t nl_len = (eol == 2) ? 2u : 1u;
    sds out = sdsempty();
    size_t run = 0;
    for (size_t i = 0; text[i];)
    {
        size_t skip = 0;
        if (text[i] == '\r' && text[i + 1] == '\n')
            skip = 2;
        else if (text[i] == '\n')
            skip = 1;
        if (skip == 0)
        {
            i++;
            continue;
        }
        out = sdscatlen(out, text + run, i - run);
        out = sdscatlen(out, nl, nl_len);
        i += skip;
        run = i;
    }
    out = sdscat(out, text + run);
    if (strcmp(out, text) == 0)
    {
        sdsfree(out);
        return NULL;
    }
    return out;
}

static void edc_edit_file_format_match_list(const char *path, const struct edc_file_match *m, size_t count,
                                            size_t old_len, unsigned int max_preview, sds *out)
{
    const unsigned int preview = (unsigned int)(count < max_preview ? count : max_preview);
    for (unsigned int i = 0; i < preview; i++)
    {
        const uint64_t at = m[i].offset;
        const uint64_t ctx_start = at > 25 ? at - 25 : 0;
        const uint64_t ctx_end = at + old_len + 25;
        EdcError *e = NULL;
        sds raw = edc_file_read_range(path, ctx_start, (size_t)(ctx_end - ctx_start), &e);
        if (!raw)
        {
            if (e)
                edc_error_free(e);
            continue;
        }

        sds ctx = sdsempty();
        for (size_t ci = 0; ci < sdslen(raw); ci++)
        {
            const char c = raw[ci];
            if (c == '\n')
                ctx = sdscat(ctx, "\\n");
            else if (c == '\t')
                ctx = sdscat(ctx, "\\t");
            else
                ctx = sdscatprintf(ctx, "%c", c);
        }
        *out = sdscatprintf(*out, "\n  [%u] line %" PRId64 ": \"%s\"", i + 1, m[i].line, ctx);
        sdsfree(ctx);
        sdsfree(raw);
    }
    if (count > max_preview)
        *out = sdscatprintf(*out, "\n  ... and %zu more matches", count - max_preview);
}

static bool edc_edit_file_select_by_line_hint(const char *path, const struct edc_file_match *m, size_t count,
                                              size_t old_len, int64_t line_hint, int64_t *out_index,
                                              EdcError **error)
{
    int64_t best_dist = G_MAXINT64;
    int64_t best_idx = 0;
    bool ambiguous = false;

    for (size_t i = 0; i < count; i++)
    {
        const int64_t ln = m[i].line;
        const int64_t dist = ln > line_hint ? ln - line_hint : line_hint - ln;
        if (dist < best_dist)
        {
            best_dist = dist;
            best_idx = (int64_t)i;
            ambiguous = false;
        }
        else if (dist == best_dist)
            ambiguous = true;
    }

    if (ambiguous)
    {
        sds msg = sdsempty();
        edc_edit_file_format_match_list(path, m, count, old_len, 5, &msg);
        edc_error_set(error, EDC_ERR_EXEC,
                      "Error: line_hint %" PRId64 " is ambiguous; old_text appears %zu times.%s", line_hint,
                      count, msg);
        sdsfree(msg);
        return false;
    }

    *out_index = best_idx;
    return true;
}

static bool edc_edit_file_select_matches(const char *path, const struct edc_file_match *m, size_t count,
                                         size_t old_len, bool replace_all, int64_t occurrence, int64_t line_hint,
                                         size_t **selected, size_t *out_n, EdcError **error)
{
    *selected = NULL;
    *out_n = 0;

    if ((replace_all ? 1 : 0) + (occurrence > 0 ? 1 : 0) + (line_hint > 0 ? 1 : 0) > 1)
    {
        edc_error_set(error, EDC_ERR_EXEC, "Error: occurrence, line_hint, and replace_all are mutually exclusive.");
        return false;
    }

    if (count == 0)
    {
        edc_error_set(error, EDC_ERR_EXEC, "Error: internal error — no matches to select from.");
        return false;
    }

    size_t wanted = 1;
    if (replace_all)
        wanted = count;
    else if (occurrence > 0 && (uint64_t)occurrence > count)
    {
        edc_error_set(error, EDC_ERR_EXEC,
                      "Error: occurrence %" PRId64 " out of range; old_text appears %zu times.", occurrence, count);
        return false;
    }

    size_t *picked = (size_t *)malloc(wanted * sizeof(*picked));
    if (!picked)
    {
        edc_error_set(error, EDC_ERR_FAILED, "out of memory selecting matches");
        return false;
    }

    if (replace_all)
    {
        for (size_t i = 0; i < count; i++)
            picked[i] = i;
    }
    else if (occurrence > 0)
        picked[0] = (size_t)(occurrence - 1);
    else if (line_hint > 0)
    {
        int64_t idx = 0;
        if (!edc_edit_file_select_by_line_hint(path, m, count, old_len, line_hint, &idx, error))
        {
            free(picked);
            return false;
        }
        picked[0] = (size_t)idx;
    }
    else
    {
        if (count > 1)
        {
            sds msg = sdsempty();
            edc_edit_file_format_match_list(path, m, count, old_len, 5, &msg);
            edc_error_set(error, EDC_ERR_EXEC,
                          "Warning: old_text appears %zu times. "
                          "Provide more context, set occurrence, or set replace_all=true.%s",
                          count, msg);
            sdsfree(msg);
            free(picked);
            return false;
        }
        picked[0] = 0;
    }

    *selected = picked;
    *out_n = wanted;
    return true;
}

struct diff_line { const char *p; size_t n; };

static size_t split_diff_lines(const char *text, size_t len, struct diff_line **out)
{
    size_t cap = 8, n = 0;
    struct diff_line *arr = malloc(cap * sizeof(*arr));
    size_t start = 0;
    for (size_t i = 0; i < len; ++i)
    {
        if (text[i] != '\n') continue;
        if (n == cap) { cap *= 2; arr = realloc(arr, cap * sizeof(*arr)); }
        arr[n].p = text + start;
        arr[n].n = i - start;
        n++;
        start = i + 1;
    }
    if (start < len)
    {
        if (n == cap) { cap *= 2; arr = realloc(arr, cap * sizeof(*arr)); }
        arr[n].p = text + start;
        arr[n].n = len - start;
        n++;
    }
    *out = arr;
    return n;
}

static bool same_line(const struct diff_line *a, const struct diff_line *b)
{
    return a->n == b->n && memcmp(a->p, b->p, a->n) == 0;
}

sds edc_fs_unified_diff(const char *path, const char *old_text, const char *new_text,
                        int64_t first_line)
{
    size_t ol = strlen(old_text), nl = strlen(new_text);
    struct diff_line *old_lines = NULL, *new_lines = NULL;
    size_t on = split_diff_lines(old_text, ol, &old_lines);
    size_t nn = split_diff_lines(new_text, nl, &new_lines);

    size_t *dp = calloc((on + 1) * (nn + 1), sizeof(*dp));
    if (!dp) { free(old_lines); free(new_lines); return NULL; }
    for (size_t i = on; i-- > 0;)
        for (size_t j = nn; j-- > 0;)
            dp[i * (nn + 1) + j] = same_line(&old_lines[i], &new_lines[j])
                                       ? 1 + dp[(i + 1) * (nn + 1) + (j + 1)]
                                       : (dp[(i + 1) * (nn + 1) + j] > dp[i * (nn + 1) + (j + 1)]
                                              ? dp[(i + 1) * (nn + 1) + j]
                                              : dp[i * (nn + 1) + (j + 1)]);

    size_t ocount = 0, ncount = 0, i = 0, j = 0;
    while (i < on || j < nn)
    {
        if (i < on && j < nn && same_line(&old_lines[i], &new_lines[j])) { ocount++; ncount++; i++; j++; }
        else if (i < on && (j == nn || dp[(i + 1) * (nn + 1) + j] >= dp[i * (nn + 1) + (j + 1)])) { ocount++; i++; }
        else { ncount++; j++; }
    }
    if (first_line < 1) first_line = 1;
    sds out = sdscatprintf(sdsempty(), "--- a/%s\n+++ b/%s\n@@ -%" PRId64 ",%zu +%" PRId64 ",%zu @@\n",
                           path ? path : "(file)", path ? path : "(file)",
                           first_line, ocount, first_line, ncount);

    i = 0; j = 0;
    while (i < on || j < nn)
    {
        if (i < on && j < nn && same_line(&old_lines[i], &new_lines[j]))
        { out = sdscatprintf(out, " %.*s\n", (int)old_lines[i].n, old_lines[i].p); i++; j++; }
        else if (i < on && (j == nn || dp[(i + 1) * (nn + 1) + j] >= dp[i * (nn + 1) + (j + 1)]))
        { out = sdscatprintf(out, "-%.*s\n", (int)old_lines[i].n, old_lines[i].p); i++; }
        else
        { out = sdscatprintf(out, "+%.*s\n", (int)new_lines[j].n, new_lines[j].p); j++; }
    }

    free(dp); free(old_lines); free(new_lines);
    return out;
}

static sds edc_tool_edit_file_io(struct fs_job *job, EdcError **error)
{
    const char *path = job->arg_path;
    const char *old_text = job->old_text;
    const char *new_text = job->new_text;
    const bool replace_all = job->replace_all;
    const int64_t occurrence = job->occurrence;
    const int64_t line_hint = job->line_hint;
    const int64_t expected_replacements = job->expected_replacements;

    sds created = edc_edit_file_try_create(path, job->safe_path, old_text, new_text, error);
    if (created || *error)
    {
        return created;
    }

    bool valid_utf8 = true;
    if (!edc_file_is_utf8(job->safe_path, &valid_utf8, error))
        return NULL;
    if (!valid_utf8)
    {
        edc_error_set(error, EDC_ERR_INVAL,
                      "Error: '%s' is not valid UTF-8, so editing it as text would corrupt the bytes that "
                      "the replacement does not touch. Convert it to UTF-8 first, or change it with a tool "
                      "that preserves its encoding.",
                      path ? path : "(file)");
        return NULL;
    }

#define EDC_EDIT_MAX_MATCHES ((size_t)1000000)

    struct edc_file_match *matches = NULL;
    size_t count = 0;
    sds old_text_eol = NULL;
    sds new_text_eol = NULL;
    size_t *selected = NULL;
    size_t selected_n = 0;
    sds result = NULL;

    size_t old_len = strlen(old_text);
    if (!edc_file_scan_matches(job->safe_path, old_text, old_len, EDC_EDIT_MAX_MATCHES, &matches, &count, error))
        goto cleanup;

    if (count == 0)
    {
        sds head = edc_file_read_range(job->safe_path, 0, 4096, NULL);
        const int file_eol = head ? edit_file_eol_of(head, sdslen(head)) : 0;
        if (head)
            sdsfree(head);
        sds again = file_eol ? edit_file_respell_eol(old_text, file_eol) : NULL;
        if (again)
        {
            free(matches);
            matches = NULL;
            count = 0;
            old_text_eol = again;
            old_text = old_text_eol;
            old_len = sdslen(old_text_eol);
            if (!edc_file_scan_matches(job->safe_path, old_text, old_len, EDC_EDIT_MAX_MATCHES, &matches, &count,
                                       error))
                goto cleanup;
            if (count > 0)
            {
                new_text_eol = edit_file_respell_eol(new_text, file_eol);
                if (new_text_eol)
                    new_text = new_text_eol;
            }
        }
    }

    if (count == 0)
    {
        edc_error_set(error, EDC_ERR_EXEC, "Error: old_text not found in %s", path);
        goto cleanup;
    }

    if (!edc_edit_file_select_matches(path, matches, count, old_len, replace_all, occurrence, line_hint, &selected,
                                      &selected_n, error))
        goto cleanup;

    if (expected_replacements > 0 && selected_n != (size_t)expected_replacements)
    {
        edc_error_set(error, EDC_ERR_EXEC,
                      "Error: expected %" PRId64 " replacements but would make %zu.", expected_replacements,
                      selected_n);
        goto cleanup;
    }

    const size_t new_len = strlen(new_text);
    struct edc_file_span *spans = (struct edc_file_span *)malloc(selected_n * sizeof(*spans));
    if (!spans)
    {
        edc_error_set(error, EDC_ERR_FAILED, "out of memory planning the edit");
        goto cleanup;
    }
    for (size_t i = 0; i < selected_n; i++)
    {
        const struct edc_file_match *m = &matches[selected[i]];
        spans[i].offset = m->offset;
        spans[i].len = old_len;
        if (new_len == 0)
        {
            EdcError *peek_err = NULL;
            sds after = edc_file_read_range(job->safe_path, m->offset + old_len, 1, &peek_err);
            if (after)
            {
                if (sdslen(after) == 1 && after[0] == '\n')
                    spans[i].len = old_len + 1;
                sdsfree(after);
            }
            if (peek_err)
                edc_error_free(peek_err);
        }
    }

    bool wrote = edc_file_replace_spans_atomic(job->safe_path, spans, selected_n, new_text, new_len, 0, error);
    free(spans);

    if (wrote)
    {
        job->diff = edc_fs_unified_diff(path, old_text, new_text, matches[selected[0]].line);
        result = sdscatprintf(sdsempty(), "Successfully edited %s", path);
    }

 cleanup:
    free(matches);
    free(selected);
    if (old_text_eol)
        sdsfree(old_text_eol);
    if (new_text_eol)
        sdsfree(new_text_eol);
    return result;
}

static void edc_tool_exec_edit_file_async(struct edc_toolbox_call_ctx *ctx, struct edc_tool *tool, cJSON *args,
                                          void (*callback)(struct edc_toolbox_call_ctx *, sds, EdcError *))
{
    const char *path = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, "path"));
    const char *old_text = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, "old_text"));
    const char *new_text = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(args, "new_text"));
    EdcError *error = NULL;
    if (!path || !old_text || !new_text)
    {
        edc_error_set(&error, EDC_ERR_EXEC, "Error: missing required parameter 'path', 'old_text', or 'new_text'.");
        callback(ctx, NULL, error);
        return;
    }

    bool replace_all = cJSON_IsTrue(cJSON_GetObjectItem(args, "replace_all"));

    cJSON *j;
    int64_t occurrence = 0;
    j = cJSON_GetObjectItem(args, "occurrence");
    if (j && cJSON_IsNumber(j))
        occurrence = (int64_t)j->valuedouble;

    int64_t line_hint = 0;
    j = cJSON_GetObjectItem(args, "line_hint");
    if (j && cJSON_IsNumber(j))
        line_hint = (int64_t)j->valuedouble;

    int64_t expected_replacements = 0;
    j = cJSON_GetObjectItem(args, "expected_replacements");
    if (j && cJSON_IsNumber(j))
        expected_replacements = (int64_t)j->valuedouble;

    if (occurrence < 0 || line_hint < 0 || expected_replacements < 0)
    {
        edc_error_set(&error, EDC_ERR_EXEC,
                      "Error: occurrence, line_hint, and expected_replacements must be non-negative.");
        callback(ctx, NULL, error);
        return;
    }

    sds safe = edc_sandbox_verify_path_at(ctx->tb->conf, edc_scheduler_task_workdir(ctx->task),
                                          path, true, &error);
    if (!safe)
    {
        callback(ctx, NULL, error);
        return;
    }

    struct fs_job *job = edc_fs_job_new(ctx, callback, edc_tool_edit_file_io, "edit_file", path, safe);
    job->old_text = sdsnew(old_text);
    job->new_text = sdsnew(new_text);
    job->replace_all = replace_all;
    job->occurrence = occurrence;
    job->line_hint = line_hint;
    job->expected_replacements = expected_replacements;
    uv_queue_work(ctx->tb->scheduler->loop, &job->req, edc_fs_work_cb, edc_fs_after_cb);
}

static void edc_tool_create_edit_file(struct edc_toolbox *tb)
{
    const char *name = "edit_file";
    const char *desc =
        "Perform a small, exact replacement in one file by replacing old_text with new_text. Use this for narrow text "
        "substitutions with old_text copied from read_file; for a change spanning several files, call it once per "
        "file rather than rewriting whole files. If old_text matches multiple times, provide more context or set "
        "occurrence, line_hint, replace_all, and expected_replacements. Shows closest-match diagnostics on failure.";

    struct edc_tool_param *path = edc_tool_param_new("path", edc_param_str_type("The file path to edit", NULL), true);
    struct edc_tool_param *old_text =
        edc_tool_param_new("old_text", edc_param_str_type("The text to find and replace", NULL), true);
    struct edc_tool_param *new_text =
        edc_tool_param_new("new_text", edc_param_str_type("The text to replace with", NULL), true);
    struct edc_tool_param *replace_all =
        edc_tool_param_new("replace_all", edc_param_bool_type("Replace all occurrences (default false)"), false);

    struct edc_tool_param *occurrence = edc_tool_param_new(
        "occurrence",
        edc_param_int_type("Optional 1-based occurrence to replace when old_text appears multiple times.", 1,
                           G_MAXINT64),
        false);

    struct edc_tool_param *line_hint = edc_tool_param_new(
        "line_hint", edc_param_int_type("Optional 1-based line hint used to choose the nearest match.", 1, G_MAXINT64),
        false);

    struct edc_tool_param *expected_replacements = edc_tool_param_new(
        "expected_replacements",
        edc_param_int_type("Optional guard for the number of replacements that must be made.", 1, G_MAXINT64), false);

    struct edc_tool_param *params[] = {
        path, old_text, new_text, replace_all, occurrence, line_hint, expected_replacements, NULL};
    struct edc_tool *tool = edc_tool_new_v(name, desc, params, edc_tool_exec_edit_file_async);
    edc_tool_set_snippet(tool, "Replace an exact snippet in a file; preferred over sed -i (disambiguate when "
                             "it repeats)");
    edc_tool_set_guidelines(tool, "Read the file first: old_text must match it byte for byte.");
    edc_toolbox_register(tb, tool);
}

void edc_tools_fs_register(struct edc_toolbox *tb)
{
    edc_tool_create_read_file(tb);
    edc_tool_create_write_file(tb);
    edc_tool_create_edit_file(tb);
    edc_tool_create_list_dir(tb);
}
