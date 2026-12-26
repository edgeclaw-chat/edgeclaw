/* Pi-style BM25 discovery over deferred MCP tools.
 *
 * EdgeClaw used to put every deferred tool's 1000-byte description into the system
 * prompt's frozen <tools> section. With OpenAPI MCP servers that produced a 48KB
 * catalog (and, via a byte-wise truncation bug, invalid UTF-8 that broke requests
 * with HTTP 400). pi agent avoids this by listing only server namespaces with a
 * hard budget and loading deferred tools on demand with `tool_search`.
 *
 * This module implements the same discovery primitive: a small BM25 ranker over
 * tool names, descriptions and parameter signatures, with prefix/token boost so
 * an exact name or namespace query always finds its tools. */

#include "edc_tool_search.h"
#include "edc_error.h"
#include "edc_param_types.h"
#include "edc_task_group.h"
#include "edc_tool_params_json.h"
#include "edc_toolbox.h"
#include "edc_tools.h"
#include "edc_utf8.h"
#include "edc_list.h"

#include "log.h"
#include "sds.h"
#include "uthash.h"

#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define EDC_SEARCH_DEFAULT_LIMIT 8
#define EDC_SEARCH_K1 1.2
#define EDC_SEARCH_B 0.75

static bool is_word_char(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

/* Tokenize ASCII words (splitting camelCase and snake_case) and CJK bigrams so both
 * English descriptions and Chinese MCP descriptions are searchable. */
static char **tokenize(const char *text)
{
    char **tokens = NULL;
    int n = 0;
    if (!text)
        return NULL;

    /* ASCII words, splitting camelCase. */
    char word[128];
    size_t wl = 0;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++)
    {
        unsigned char c = *p;
        if (is_word_char(c))
        {
            bool boundary = wl > 0 && ((islower(word[wl - 1]) && isupper(c)) ||
                                      (isdigit((unsigned char)word[wl - 1]) && isupper(c)));
            if (boundary && wl < sizeof(word) - 1)
            {
                word[wl] = '\0';
                if (wl >= 2)
                {
                    char *t = malloc(wl + 1);
                    if (t)
                    {
                        for (size_t i = 0; i < wl; i++) t[i] = (char)tolower((unsigned char)word[i]);
                        t[wl] = '\0';
                        tokens = realloc(tokens, sizeof(*tokens) * (size_t)(n + 1));
                        if (tokens) tokens[n++] = t;
                        else { free(t); }
                    }
                }
                wl = 0;
            }
            if (wl < sizeof(word) - 1)
                word[wl++] = (char)(isupper(c) ? tolower(c) : c);
        }
        else
        {
            if (wl >= 2)
            {
                word[wl] = '\0';
                char *t = malloc(wl + 1);
                if (t)
                {
                    memcpy(t, word, wl + 1);
                    tokens = realloc(tokens, sizeof(*tokens) * (size_t)(n + 1));
                    if (tokens) tokens[n++] = t;
                    else { free(t); }
                }
            }
            wl = 0;
        }
    }
    if (wl >= 2)
    {
        word[wl] = '\0';
        char *t = malloc(wl + 1);
        if (t)
        {
            memcpy(t, word, wl + 1);
            tokens = realloc(tokens, sizeof(*tokens) * (size_t)(n + 1));
            if (tokens) tokens[n++] = t;
            else { free(t); }
        }
    }

    /* CJK bigrams on valid UTF-8 sequences (3 bytes for common CJK). */
    const unsigned char *u = (const unsigned char *)text;
    size_t len = strlen(text);
    char prev[5] = {0};
    for (size_t i = 0; i < len;)
    {
        size_t seq = edc_utf8_seq_len(u + i, len - i);
        if (seq == 0 || seq > 4)
        {
            i++;
            continue;
        }
        if (seq >= 3 && prev[0])
        {
            size_t pl = strlen(prev);
            char *t = malloc(pl + seq + 1);
            if (t)
            {
                memcpy(t, prev, pl);
                memcpy(t + pl, u + i, seq);
                t[pl + seq] = '\0';
                tokens = realloc(tokens, sizeof(*tokens) * (size_t)(n + 1));
                if (tokens) tokens[n++] = t;
                else { free(t); }
            }
        }
        memcpy(prev, u + i, seq);
        prev[seq] = '\0';
        i += seq;
    }

    tokens = realloc(tokens, sizeof(*tokens) * (size_t)(n + 1));
    if (tokens) tokens[n] = NULL;
    return tokens;
}

static void free_tokens(char **tokens)
{
    if (!tokens)
        return;
    for (int i = 0; tokens[i]; i++)
        free(tokens[i]);
    free(tokens);
}

static double idf(int df, int n_docs)
{
    return log(1.0 + (double)(n_docs - df + 0.5) / (double)(df + 0.5));
}

/* Portable case-insensitive substring test: strcasestr is a GNU/BSD extension
 * missing from MSVC and musl libc. Names in this catalog are ASCII. */
static bool name_contains_ci(const char *haystack, const char *needle)
{
    size_t n = strlen(needle);
    if (n == 0)
        return true;
    for (const char *p = haystack; *p; p++)
    {
        size_t i = 0;
        while (i < n && (unsigned char)tolower((unsigned char)p[i]) ==
                            (unsigned char)tolower((unsigned char)needle[i]))
            i++;
        if (i == n)
            return true;
    }
    return false;
}

struct search_doc
{
    const struct edc_tool *tool;
    sds text;
    char **tokens;
    int len;
    double score;
};

static int cmp_doc(const void *a, const void *b)
{
    const struct search_doc *da = a, *db = b;
    if (da->score > db->score) return -1;
    if (da->score < db->score) return 1;
    return strcmp(da->tool->name, db->tool->name);
}

sds edc_tool_search_query(struct edc_toolbox *tb, const char *query, size_t limit)
{
    if (limit == 0 || limit > 64)
        limit = EDC_SEARCH_DEFAULT_LIMIT;
    sds out = sdsempty();
    if (!tb || !query || !*query)
        return out;

    char **qtokens = tokenize(query);
    if (!qtokens || !qtokens[0])
    {
        free_tokens(qtokens);
        return out;
    }
    int nq = 0;
    while (qtokens[nq]) nq++;

    struct search_doc *docs = NULL;
    int n = 0;
    struct edc_tool *tool, *tmp;
    HASH_ITER(hh, tb->tools, tool, tmp)
    {
        if (!tool->searchable)
            continue;
        docs = realloc(docs, sizeof(*docs) * (size_t)(n + 1));
        if (!docs)
            break;
        struct search_doc *d = &docs[n++];
        d->tool = tool;
        sds text = sdsdup(tool->name);
        text = sdscat(text, " ");
        if (tool->snippet && sdslen(tool->snippet) > 0)
        {
            text = sdscatsds(text, tool->snippet);
            text = sdscat(text, " ");
        }
        text = sdscatsds(text, tool->desc);
        if (tool->snippet && sdslen(tool->snippet) > 0)
        {
            text = sdscat(text, " ");
            text = sdscatsds(text, tool->snippet);
        }
        d->text = text;
        d->tokens = tokenize(text);
        d->len = 0;
        if (d->tokens)
            while (d->tokens[d->len]) d->len++;
        d->score = 0.0;
    }
    if (n == 0)
    {
        free_tokens(qtokens);
        return out;
    }

    double avg_len = 0;
    for (int i = 0; i < n; i++) avg_len += (double)docs[i].len;
    avg_len = avg_len > 0 ? avg_len / (double)n : 1.0;

    for (int qi = 0; qi < nq; qi++)
    {
        int df = 0;
        for (int di = 0; di < n; di++)
        {
            for (int ti = 0; ti < docs[di].len; ti++)
                if (strcmp(docs[di].tokens[ti], qtokens[qi]) == 0) { df++; break; }
        }
        if (df == 0)
            continue;
        double weight = idf(df, n);
        for (int di = 0; di < n; di++)
        {
            int tf = 0;
            for (int ti = 0; ti < docs[di].len; ti++)
                if (strcmp(docs[di].tokens[ti], qtokens[qi]) == 0) tf++;
            if (!tf)
                continue;
            double dl = (double)docs[di].len;
            double denom = (double)tf + EDC_SEARCH_K1 * (1.0 - EDC_SEARCH_B + EDC_SEARCH_B * dl / avg_len);
            docs[di].score += weight * ((double)tf * (EDC_SEARCH_K1 + 1.0)) / denom;
        }
    }
    /* Boost exact name and namespace/prefix matches so an explicit tool lookup wins. */
    for (int di = 0; di < n; di++)
    {
        const char *name = docs[di].tool->name;
        if (name_contains_ci(name, query))
            docs[di].score += 10.0;
        if (strncmp(name, query, strlen(query)) == 0)
            docs[di].score += 5.0;
    }

    qsort(docs, (size_t)n, sizeof(*docs), cmp_doc);
    size_t shown = 0;
    for (int i = 0; i < n && shown < limit; i++)
    {
        if (docs[i].score <= 0.0)
            break;
        if (shown)
            out = sdscat(out, ", ");
        out = sdscat(out, docs[i].tool->name);
        shown++;
    }
    for (int i = 0; i < n; i++)
    {
        sdsfree(docs[i].text);
        free_tokens(docs[i].tokens);
    }
    free(docs);
    free_tokens(qtokens);
    return out;
}

static void tool_search_exec(struct edc_toolbox_call_ctx *ctx, struct edc_tool *tool, cJSON *args,
                             void (*callback)(struct edc_toolbox_call_ctx *, sds, EdcError *))
{
    (void)tool;
    const char *query = cJSON_GetStringValue(cJSON_GetObjectItem(args, "query"));
    if (!query || !*query)
    {
        callback(ctx, NULL, edc_error_new(EDC_ERR_INVAL, "tool_search needs a query"));
        return;
    }
    const cJSON *lim = cJSON_GetObjectItem(args, "limit");
    size_t limit = EDC_SEARCH_DEFAULT_LIMIT;
    if (cJSON_IsNumber(lim) && lim->valuedouble >= 1 && lim->valuedouble <= 64)
        limit = (size_t)lim->valuedouble;

    sds names = edc_tool_search_query(ctx->tb, query, limit);
    sds result = sdscatprintf(sdsempty(), "Matching deferred tools for '%s': %s", query,
                              sdslen(names) > 0 ? names : "(none). Use the exact tool name to call one.");
    sdsfree(names);
    callback(ctx, result, NULL);
}

void edc_tools_tool_search_register(struct edc_toolbox *tb)
{
    static const char *const params =
        "{\"type\":\"object\","
        "\"properties\":{"
        "\"query\":{\"type\":\"string\",\"description\":\"Search query for deferred tools\"},"
        "\"limit\":{\"type\":\"integer\",\"description\":\"Maximum tools to return (default 8)\",\"minimum\":1,\"maximum\":64}"
        "},\"required\":[\"query\"]}";
    struct edc_tool *tool = edc_tool_new_json(
        "tool_search",
        "Search for deferred MCP tools by name or description (BM25) and return their exact names. "
        "Use this to discover MCP tools whose descriptions are not listed in the system prompt; "
        "then call the tool by its full name with its arguments.",
        params, tool_search_exec);
    edc_tool_set_snippet(tool, "Search deferred MCP tools by name or description");
    edc_tool_set_scope(tool, EDC_TOOL_SCOPE_NORMAL);
    edc_toolbox_register(tb, tool);
}
