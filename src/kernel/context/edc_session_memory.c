#include "edc_session_memory.h"

#include "edc_config.h"
#include "edc_datetime_utils.h"
#include "edc_group_fold.h"
#include "edc_regex.h"
#include "edc_scheduler.h"
#include "edc_session.h"
#include "edc_session_manager.h"
#include "edc_state_store.h"

#include "edc_task.h"
#include "edc_task_group.h"
#include "edc_token_estimate.h"
#include "edc_turn.h"

#include "edc_compat.h"
#include "log.h"
#include "utlist_fix.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

const char *edc_memo_event_kind_name(enum edc_memo_event_kind kind)
{
    switch (kind)
    {
    case EDC_MEMO_CREATED:
        return "created";
    case EDC_MEMO_UPDATED:
        return "updated";
    case EDC_MEMO_SUPERSEDED:
        return "superseded";
    case EDC_MEMO_DELETED:
        return "deleted";
    }
    return "created";
}

enum edc_memo_event_kind edc_memo_event_classify_kind(const char *name)
{
    if (!name)
        return EDC_MEMO_CREATED;
    if (strcmp(name, "updated") == 0)
        return EDC_MEMO_UPDATED;
    if (strcmp(name, "superseded") == 0)
        return EDC_MEMO_SUPERSEDED;
    if (strcmp(name, "deleted") == 0)
        return EDC_MEMO_DELETED;
    return EDC_MEMO_CREATED;
}

struct edc_session_memory *edc_session_memory_new(void)
{
    return g_new0(struct edc_session_memory, 1);
}

static void memo_event_free(struct edc_memo_event *e)
{
    free(e->entry_id);
    free(e->title);
    free(e->summary);
}

static void memo_entry_free(struct edc_memo_entry *e)
{
    free(e->id);
    free(e->title);
    free(e->summary);
    free(e->sources);
    free(e->proposed_by);
}

void edc_session_memory_free(struct edc_session_memory *m)
{
    if (!m)
        return;
    for (size_t i = 0; i < m->event_count; i++)
        memo_event_free(&m->events[i]);
    free(m->events);
    for (size_t i = 0; i < m->entry_count; i++)
        memo_entry_free(&m->entries[i]);
    free(m->entries);
    free(m);
}

static void *grow_array(void *data, size_t *cap, size_t elem_size, size_t need)
{
    if (need <= *cap)
        return data;
    size_t next = (*cap == 0) ? 8 : (*cap * 2);
    while (next < need)
        next *= 2;
    void *grown = realloc(data, next * elem_size);
    if (!grown)
        return NULL;
    *cap = next;
    return grown;
}

static char *dup_or_null(const char *s)
{
    return s ? strdup(s) : NULL;
}

static void memo_trim_if_due(struct edc_session_memory *m);

static struct edc_memo_event *append_event(struct edc_session_memory *m, uint64_t seq, uint64_t ts, const char *entry_id,
                                           enum edc_memo_event_kind kind, const char *title, const char *summary)
{
    if (!m || !entry_id || seq == 0)
        return NULL;
    void *grown = grow_array(m->events, &m->event_cap, sizeof(*m->events), m->event_count + 1);
    if (!grown)
        return NULL;
    m->events = grown;

    struct edc_memo_event *e = &m->events[m->event_count];
    memset(e, 0, sizeof(*e));
    e->seq = seq;
    e->ts = ts;
    e->entry_id = dup_or_null(entry_id);
    e->kind = kind;
    e->title = dup_or_null(title);
    e->summary = dup_or_null(summary);
    m->event_count++;
    return e;
}

/* The load path must reproduce what was saved EXACTLY (the seq that orders the notice, the
 * timestamps, the created_seq/updated_seq "rev"); restoring through the mutators would stamp
 * "now" and renumber the log on every restart. These live here, not in the store, because this
 * module owns the shape. */
struct edc_memo_event *edc_session_memory_restore_event(struct edc_session_memory *m, uint64_t seq, uint64_t ts,
                                                       const char *entry_id, const char *kind_name,
                                                       const char *title, const char *summary, uint32_t changed)
{
    struct edc_memo_event *e =
        append_event(m, seq, ts, entry_id, edc_memo_event_classify_kind(kind_name), title, summary);
    if (e)
        e->changed = changed;
    return e;
}

struct edc_memo_entry *edc_session_memory_restore_entry(struct edc_session_memory *m, const char *id,
                                                       const char *title, const char *summary,
                                                       const char *sources, const char *proposed_by,
                                                       uint64_t created_seq, uint64_t updated_seq,
                                                       uint64_t created_at, uint64_t updated_at,
                                                       uint64_t get_count, uint64_t search_count, bool superseded)
{
    if (!m || !id)
        return NULL;
    void *grown = grow_array(m->entries, &m->entry_cap, sizeof(*m->entries), m->entry_count + 1);
    if (!grown)
        return NULL;
    m->entries = grown;

    struct edc_memo_entry *e = &m->entries[m->entry_count++];
    memset(e, 0, sizeof(*e));
    e->id = dup_or_null(id);
    e->title = dup_or_null(title);
    e->summary = dup_or_null(summary);
    e->sources = dup_or_null(sources);
    e->proposed_by = dup_or_null(proposed_by);
    e->created_seq = created_seq;
    e->updated_seq = updated_seq;
    e->created_at = created_at;
    e->updated_at = updated_at;
    e->get_count = get_count;
    e->search_count = search_count;
    e->superseded = superseded;
    return e;
}

/* The two usage counters are written only by reads, never by the curator/extract writers, so
 * extract/curation can be tuned with data. */
bool edc_session_memory_note_get(struct edc_session_memory *m, const char *id)
{
    if (!m || !id || !*id)
        return false;
    struct edc_memo_entry *e = edc_session_memory_entry(m, id);
    if (!e || e->get_count == UINT64_MAX)
        return false;
    e->get_count++;
    return true;
}

bool edc_session_memory_note_search(struct edc_session_memory *m, const char *id)
{
    if (!m || !id || !*id)
        return false;
    struct edc_memo_entry *e = edc_session_memory_entry(m, id);
    if (!e || e->search_count == UINT64_MAX)
        return false;
    e->search_count++;
    return true;
}

uint64_t edc_session_memory_add_event(struct edc_session_memory *m, const char *entry_id,
                                      enum edc_memo_event_kind kind, const char *title, const char *summary)
{
    if (!m)
        return 0;
    uint64_t seq = m->next_seq + 1;
    if (!append_event(m, seq, (uint64_t)edc_datetime_now(), entry_id, kind, title, summary))
        return 0;
    m->next_seq = seq;
    return seq;
}

struct edc_memo_entry *edc_session_memory_entry(struct edc_session_memory *m, const char *id)
{
    if (!m || !id)
        return NULL;
    for (size_t i = 0; i < m->entry_count; i++)
    {
        if (m->entries[i].id && strcmp(m->entries[i].id, id) == 0)
            return &m->entries[i];
    }
    return NULL;
}

struct edc_memo_entry *edc_session_memory_upsert_entry(struct edc_session_memory *m, const char *id,
                                                       const char *title, const char *summary, const char *detail,
                                                       const char *sources)
{
    if (!m || !id)
        return NULL;

    struct edc_memo_entry *e = edc_session_memory_entry(m, id);
    if (!e)
    {
        void *grown = grow_array(m->entries, &m->entry_cap, sizeof(*m->entries), m->entry_count + 1);
        if (!grown)
            return NULL;
        m->entries = grown;
        e = &m->entries[m->entry_count];
        memset(e, 0, sizeof(*e));
        m->entry_count++;
        e->id = dup_or_null(id);
    }

    free(e->title);
    free(e->summary);
    free(e->sources);
    e->title = dup_or_null(title);
    e->summary = dup_or_null(summary);
    e->sources = dup_or_null(sources);
    if (detail && m->session_id > 0 && e->id)
        edc_state_store_memo_detail_save(m->session_id, e->id, detail);
    return e;
}

static int entry_id_num(const char *id)
{
    if (!id || id[0] != 'm')
        return 0;
    return atoi(id + 1);
}

static sds index_line_for(const struct edc_memo_entry *e)
{
    sds line = sdscatprintf(sdsempty(), "- [%s]%s %s", e->id ? e->id : "?",
                            (e->superseded ? " (retired)" : ""), e->title ? e->title : "(untitled)");
    if (e->summary && e->summary[0])
        line = sdscatprintf(line, " — %s", e->summary);
    sds when = edc_datetime_format_min((time_t)(e->updated_at ? e->updated_at : e->created_at));
    line = sdscatprintf(line, " (%s)", when);
    sdsfree(when);
    return line;
}

static sds catalogue_line_for(const struct edc_memo_entry *e)
{
    return sdscatprintf(sdsempty(), "- [%s]%s %s", e->id ? e->id : "?",
                        (e->superseded ? " (retired)" : ""), e->title ? e->title : "(untitled)");
}

static int memo_entry_cmp_id(const void *pa, const void *pb)
{
    const struct edc_memo_entry *a = *(const struct edc_memo_entry *const *)pa;
    const struct edc_memo_entry *b = *(const struct edc_memo_entry *const *)pb;
    const uint64_t na = entry_id_num(a->id), nb = entry_id_num(b->id);
    if (na < nb)
        return -1;
    return na > nb ? 1 : 0;
}

/* The OTHER channel, deliberately a different format from the notice: the catalogue answers "what
 * exists" once per task, the notice "what changed" per change. Sharing one renderer was the
 * original mistake -- the notice spent ~122 tokens per line to deliver what a reader only browses.
 *
 * token_budget bounds the row count by PRICE, not count, since rows differ in length. Ordering is
 * id-ascending on purpose, identical to memory_list, so `memory_list offset n` continues exactly
 * where the catalogue stopped. Rendered from the live entries, never the event table: that keeps
 * DELETED tombstones. NULL when there is nothing to say. */
sds edc_session_memory_catalogue(const struct edc_session_memory *m, size_t token_budget)
{
    if (!m || m->entry_count == 0)
        return NULL;

    struct edc_memo_entry **sorted = malloc(m->entry_count * sizeof(*sorted));
    if (!sorted)
        return NULL;
    for (size_t i = 0; i < m->entry_count; i++)
        sorted[i] = &m->entries[i];
    qsort(sorted, m->entry_count, sizeof(*sorted), memo_entry_cmp_id);

    sds body = sdsempty();
    int64_t spent = 0;
    size_t shown = 0;
    for (size_t i = 0; i < m->entry_count; i++)
    {
        sds line = catalogue_line_for(sorted[i]);
        const int64_t cost = edc_token_estimate_text(line);
        if (shown > 0 && spent + cost > (int64_t)token_budget)
        {
            sdsfree(line);
            break;
        }
        if (sdslen(body))
            body = sdscat(body, "\n");
        body = sdscatsds(body, line);
        sdsfree(line);
        spent += cost;
        shown++;
    }
    free(sorted);

    sds out = sdscatprintf(sdsempty(), "## Session Memory  (共 %zu 条)\n", m->entry_count);
    out = sdscatsds(out, body);
    sdsfree(body);
    if (shown < m->entry_count)
        out = sdscatprintf(out, "\n… %zu more（memory_list %zu 50 接着看）", m->entry_count - shown, shown);
    out = sdscat(out,
                 "\n\nThis is the INDEX only (id + title): no summary, no detail. Fetch an entry with "
                 "memory_get <id> before relying on it; search with memory_search <patterns>.");

    return out;
}

/* Ascending by the numeric part of the id ("m12"), which keeps memory_list paging stable. */
sds edc_session_memory_index_lines(const struct edc_session_memory *m, size_t offset, size_t n, size_t *out_total)
{
    if (out_total)
        *out_total = m ? m->entry_count : 0;
    if (!m || n == 0 || m->entry_count == 0)
        return sdsempty();

    struct edc_memo_entry **sorted = malloc(m->entry_count * sizeof(*sorted));
    if (!sorted)
        return sdsempty();
    size_t k = 0;
    for (size_t i = 0; i < m->entry_count; i++)
    {
        size_t j = k++;
        while (j > 0 && entry_id_num(sorted[j - 1]->id) > entry_id_num(m->entries[i].id))
        {
            sorted[j] = sorted[j - 1];
            j--;
        }
        sorted[j] = &m->entries[i];
    }

    sds out = sdsempty();
    for (size_t i = offset; i < k && i < offset + n; i++)
    {
        if (sdslen(out))
            out = sdscat(out, "\n");
        sds line = index_line_for(sorted[i]);
        out = sdscatsds(out, line);
        sdsfree(line);
    }
    free(sorted);
    return out;
}

static bool contains_ci(const char *hay, const char *needle)
{
    if (!hay || !needle || !needle[0])
        return false;
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; p++)
    {
        size_t i = 0;
        while (i < nl && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
            i++;
        if (i == nl)
            return true;
    }
    return false;
}

/* Index-only search: the detail is not resident, so deliberately not searched. */
sds edc_session_memory_search_lines(const struct edc_session_memory *m, const char *query, size_t cap, size_t *out_hits)
{
    if (out_hits)
        *out_hits = 0;
    if (!m || !query || !query[0] || cap == 0 || m->entry_count == 0)
        return sdsempty();

    size_t *hits = malloc(m->entry_count * sizeof(*hits));
    if (!hits)
        return sdsempty();
    size_t nhits = 0;
    for (size_t i = 0; i < m->entry_count; i++)
    {
        const struct edc_memo_entry *e = &m->entries[i];
        if (contains_ci(e->title, query) || contains_ci(e->summary, query))
        {
            size_t j = nhits++;
            while (j > 0)
            {
                const struct edc_memo_entry *prev = &m->entries[hits[j - 1]];
                uint64_t a = prev->updated_seq ? prev->updated_seq : prev->created_seq;
                uint64_t b = e->updated_seq ? e->updated_seq : e->created_seq;
                if (a >= b)
                    break;
                hits[j] = hits[j - 1];
                j--;
            }
            hits[j] = i;
        }
    }

    sds out = sdsempty();
    for (size_t i = 0; i < nhits && i < cap; i++)
    {
        if (sdslen(out))
            out = sdscat(out, "\n");
        sds line = index_line_for(&m->entries[hits[i]]);
        out = sdscatsds(out, line);
        sdsfree(line);
    }
    free(hits);
    if (out_hits)
        *out_hits = nhits;
    return out;
}

#define EDC_MEMO_MAX_PATTERN_LEN 512

sds edc_session_memory_search_regex_lines(const struct edc_session_memory *m, const char *pattern, size_t cap,
                                          size_t *out_hits, int *out_regerror, char ***out_ids)
{
    if (out_ids)
        *out_ids = NULL;
    if (out_hits)
        *out_hits = 0;
    if (out_regerror)
        *out_regerror = 0;
    if (!m || !pattern || !pattern[0] || cap == 0 || m->entry_count == 0)
        return sdsempty();
    if (strlen(pattern) > EDC_MEMO_MAX_PATTERN_LEN)
    {
        if (out_regerror)
            *out_regerror = 1;
        return sdsempty();
    }

    struct edc_regex re;
    if (!edc_regex_compile(&re, pattern, strlen(pattern), true, NULL, NULL))
    {
        if (out_regerror)
            *out_regerror = 1;
        return sdsempty();
    }

    size_t *hits = malloc(m->entry_count * sizeof(*hits));
    if (!hits)
    {
        edc_regex_free(&re);
        return sdsempty();
    }
    size_t nhits = 0;
    for (size_t i = 0; i < m->entry_count; i++)
    {
        const struct edc_memo_entry *e = &m->entries[i];
        bool hit = (e->title && edc_regex_match(&re, e->title, strlen(e->title))) ||
                   (e->summary && edc_regex_match(&re, e->summary, strlen(e->summary)));
        if (!hit)
            continue;
        size_t j = nhits++;
        while (j > 0)
        {
            const struct edc_memo_entry *prev = &m->entries[hits[j - 1]];
            uint64_t a = prev->updated_seq ? prev->updated_seq : prev->created_seq;
            uint64_t b = e->updated_seq ? e->updated_seq : e->created_seq;
            if (a >= b)
                break;
            hits[j] = hits[j - 1];
            j--;
        }
        hits[j] = i;
    }
    edc_regex_free(&re);

    sds out = sdsempty();
    for (size_t i = 0; i < nhits && i < cap; i++)
    {
        if (sdslen(out))
            out = sdscat(out, "\n");
        sds line = index_line_for(&m->entries[hits[i]]);
        out = sdscatsds(out, line);
        sdsfree(line);
        if (out_ids)
        {
            char **grown = realloc(*out_ids, (i + 2) * sizeof(**out_ids));
            if (grown)
            {
                *out_ids = grown;
                (*out_ids)[i] = m->entries[hits[i]].id ? strdup(m->entries[hits[i]].id) : NULL;
                (*out_ids)[i + 1] = NULL;
            }
        }
    }
    free(hits);
    if (out_hits)
        *out_hits = nhits;
    return out;
}

sds edc_session_memory_get_detail(const struct edc_session_memory *m, const char *id)
{
    if (!m || !id)
        return NULL;
    for (size_t i = 0; i < m->entry_count; i++)
    {
        const struct edc_memo_entry *e = &m->entries[i];
        if (e->id && strcmp(e->id, id) == 0)
        {
            sds stored = (m->session_id > 0) ? edc_state_store_memo_detail_load(m->session_id, id) : NULL;
            sds body = (stored && sdslen(stored) > 0) ? stored : index_line_for(e);
            if (stored && stored != body)
                sdsfree(stored);
            sds created = edc_datetime_format((time_t)e->created_at);
            sds updated = edc_datetime_format((time_t)e->updated_at);
            sds out = sdscatprintf(sdsempty(), "created: %s\nupdated: %s\n%s", created, updated, body);
            sdsfree(body);
            sdsfree(created);
            sdsfree(updated);
            return out;
        }
    }
    return NULL;
}

static bool memo_hex_lower(int c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

static bool memo_word_char(int c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool memo_is_spec_name(const char *s, size_t len)
{
    static const char *const kNames[] = {
        "memory_search", "memory_list", "memory_get", "memory_update", "memory_supersede", "memory_write",
        "memory_delete", "expected_rev", "entry_id", "created_seq", "updated_seq", "session_id", NULL,
    };
    for (size_t i = 0; kNames[i]; i++)
        if (strlen(kNames[i]) == len && strncmp(kNames[i], s, len) == 0)
            return true;
    return false;
}

static void memo_check_fact(sds *rep, size_t *missing, const char *detail, const char *fact, size_t len)
{
    if (len == 0 || len >= 64)
        return;
    char buf[64];
    memcpy(buf, fact, len);
    buf[len] = '\0';
    if (detail && strstr(detail, buf))
        return;
    (*missing)++;
    if (rep)
    {
        if (sdslen(*rep))
            *rep = sdscat(*rep, ", ");
        *rep = sdscatprintf(*rep, "`%s`", buf);
    }
}

size_t edc_session_memory_uncovered_facts(const char *summary, const char *detail, sds *out_report)
{
    if (out_report)
        *out_report = NULL;
    if (!summary || !summary[0] || !detail || !detail[0])
        return 0;

    sds rep = sdsempty();
    size_t missing = 0;
    const size_t n = strlen(summary);

    for (size_t i = 0; i < n;)
    {
        if (!memo_hex_lower((unsigned char)summary[i]) || (i > 0 && memo_word_char((unsigned char)summary[i - 1])))
        {
            i++;
            continue;
        }
        size_t j = i;
        while (j < n && memo_hex_lower((unsigned char)summary[j]))
            j++;
        if (j < n && memo_word_char((unsigned char)summary[j]))
        {
            i = j;
            continue;
        }
        const size_t len = j - i;
        if (len >= 7 && len <= 40)
        {
            bool has_letter = false;
            for (size_t k = i; k < j; k++)
                if (summary[k] >= 'a' && summary[k] <= 'f')
                    has_letter = true;
            if (has_letter)
                memo_check_fact(&rep, &missing, detail, summary + i, len);
        }
        i = j;
    }

    for (size_t i = 0; i < n;)
    {
        const char c = summary[i];
        if (!((c >= 'a' && c <= 'z') || c == '_') || (i > 0 && memo_word_char((unsigned char)summary[i - 1])))
        {
            i++;
            continue;
        }
        size_t j = i;
        while (j < n && memo_word_char((unsigned char)summary[j]))
            j++;
        const size_t len = j - i;
        if (len >= 3)
        {
            bool has_us = false;
            for (size_t k = i; k < j; k++)
                if (summary[k] == '_')
                    has_us = true;
            if (has_us && !memo_is_spec_name(summary + i, len))
                memo_check_fact(&rep, &missing, detail, summary + i, len);
        }
        i = j;
    }

    if (out_report)
        *out_report = rep;
    else
        sdsfree(rep);
    return missing;
}

sds edc_session_memory_create_entry(struct edc_session_memory *m, const char *title, const char *summary,
                                    const char *detail, const char *proposed_by)
{
    if (!m || !title)
        return NULL;
    sds id = sdscatprintf(sdsempty(), "m%" PRIu64, m->next_entry_id + 1);
    struct edc_memo_entry *e = edc_session_memory_upsert_entry(m, id, title, summary, detail, NULL);
    if (!e)
    {
        sdsfree(id);
        return NULL;
    }
    m->next_entry_id++;
    if (proposed_by)
        edc_session_memory_note_proposer(e, proposed_by);
    e->created_at = e->updated_at = (uint64_t)edc_datetime_now();
    memo_trim_if_due(m);
    return id;
}

static const char kCompactSystemPrompt[] =
    "You are compacting this session's shared memory. Nobody is waiting on a conversation: "
    "your only job is to make the memory SMALLER while keeping what is durable.\n"
    "\n"
    "You get the INDEX, not the content: each line carries id / rev / updated / title / summary. "
    "Call memory_get on an entry BEFORE you rewrite or delete it -- never guess or invent what "
    "an entry says. Others rewrote entries too, so read before you touch.\n"
    "\n"
    "Pass the rev you read as expected_rev (memory_update) or in expected_revs (memory_delete / "
    "memory_supersede): if another task changed an entry since you read it, the write is refused "
    "atomically. Re-read and redo rather than forcing a stale delete.\n"
    "\n"
    "Other tasks keep writing while you work. A `## Session Memory Updates` notice at the end of "
    "a round lists entries added or changed since you started — memory_get them and REVISE any "
    "merge or dedup decision that the new information invalidates (e.g. a new entry that overlaps "
    "one you were about to keep).\n"
    "\n"
    "The whole index is in this turn. Judge globally with it: entries whose\n"
    "subjects overlap belong together even when they sit far apart in the list.\n"
    "\n"
    "You may:\n"
    "- MERGE entries that belong together into one: memory_update the survivor with the union, "
    "then memory_delete the entries it absorbed.\n"
    "- CONDENSE a verbose entry into its decision plus the reason, dropping narration, "
    "superseded plans and anything another entry already covers (memory_update).\n"
    "- DROP entries that are obsolete, wrong, or no longer worth a slot (memory_delete).\n"
    "- REBUILD the index if that serves the goal: decide which entries should exist, write "
    "them, delete the rest. Ids are never reused, but keeping an id is not required.\n"
    "\n"
    "Hard rules:\n"
    "- Never lose durable knowledge to save space. A decision, a constraint, a gotcha or an "
    "external fact the next session would need must survive somewhere.\n"
    "- Keep what cannot be recovered otherwise: paths, commands, error text, numbers.\n"
    "- summary ⊆ detail (enforced, the write is refused otherwise): every concrete fact you\n"
    "  leave in a summary -- commit ids, snake_case identifiers -- must also be in that entry's\n"
    "  detail. When you condense, move facts DOWN into the detail rather than keeping them in\n"
    "  the summary alone: a summary-only fact is unresolvable for a reader that stops there.\n"
    "- CHANGING `detail` REQUIRES RESENDING `summary` (enforced): the summary is the entry's\n"
    "  materialized view. A condensed detail with a stale summary leaves the memory saying\n"
    "  something false, so restate the summary in the same memory_update item.\n"
    "- When two entries cover the same thing, keep the content of the one updated LATER "
    "(the index shows each entry's `updated`); if you cannot tell, keep both and note it.\n"
    "- Nothing about this task belongs in the memory: do not write an entry saying you "
    "compacted it.\n"
    "- Do not invent facts. If two entries disagree and you cannot tell which is right, keep "
    "both and say so in the summary.\n"
    "\n"
    "One response must stay short: one line of text, with the tool calls carrying the changes.\n"
    "A long reply gets cut at max_tokens, and a cut reply loses the tool calls in it. Work\n"
    "through the index with as many short turns as you need, and answer DONE on a single line\n"
    "when you have reached the target stated at the top of the material (leave headroom, do\n"
    "not stop at the first size under the cap).\n";

const char *edc_session_memory_compact_prompt(void)
{
    return kCompactSystemPrompt;
}

#define COMPACT_SUMMARY_MAX 240

static void compact_append_clipped(sds *out, const char *text, size_t max)
{
    if (!text || !text[0])
        return;
    size_t n = strlen(text);
    if (n <= max)
    {
        *out = sdscat(*out, text);
        return;
    }
    size_t cut = max;
    while (cut > 0 && ((unsigned char)text[cut] & 0xc0) == 0x80)
        cut--;
    sds head = sdsnewlen(text, cut);
    *out = sdscatprintf(*out, "%s…", head);
    sdsfree(head);
}

static size_t compact_order(const struct edc_session_memory *m, size_t **out)
{
    *out = NULL;
    if (!m || m->entry_count == 0)
        return 0;
    size_t *idx = malloc(m->entry_count * sizeof(*idx));
    if (!idx)
        return 0;
    size_t k = 0;
    for (size_t i = 0; i < m->entry_count; i++)
    {
        const struct edc_memo_entry *e = &m->entries[i];
        const uint64_t rev = e->updated_seq ? e->updated_seq : e->created_seq;
        size_t j = k++;
        while (j > 0)
        {
            const struct edc_memo_entry *p = &m->entries[idx[j - 1]];
            const uint64_t prev = p->updated_seq ? p->updated_seq : p->created_seq;
            if (prev < rev || (prev == rev && entry_id_num(p->id) <= entry_id_num(e->id)))
                break;
            idx[j] = idx[j - 1];
            j--;
        }
        idx[j] = i;
    }
    *out = idx;
    return k;
}

/* Compaction's material is the INDEX only (id / rev / updated / title / summary, never the detail):
 * the model calls memory_get for what it intends to rewrite, so the request stays small however
 * long the entries are -- and only the whole picture shows that two entries are the same subject.
 * One ordinary task suffices: the normal tool loop reads and writes across as many turns as it
 * needs. Asking ONE response to rewrite the table hit max_tokens, and a truncated response carries
 * no tool calls, so nothing landed at all. */
static sds build_compact_prompt(struct edc_session *session)
{
    struct edc_session_memory *m = session ? session->memo : NULL;
    sds out = sdscatprintf(sdsempty(),
                           "## Compact the session memory\n"
                           "It holds %zu entries; the hard cap is %d. Get it DOWN TO ABOUT %d entries --\n"
                           "not merely under the cap. Leaving headroom is the point: stopping at 196 just\n"
                           "starts another compaction a handful of new entries later, so merge and condense\n"
                           "until the table is near %d. Never lose durable knowledge to hit the number.\n"
                           "The material is the INDEX only: id / rev / updated / title / summary, no content.\n"
                           "Call memory_get for any entry you rewrite or delete, and pass the `rev` below as\n"
                           "expected_rev to memory_update.\n"
                           "\n"
                           "The whole index is below, so judge globally: entries whose subjects overlap\n"
                           "belong together even when they are far apart in the list. Work in short turns --\n"
                           "read a few, write a few, repeat -- and stop when it is near %d.\n"
                           "\n"
                           "## Index (stalest first)\n",
                           m ? m->entry_count : (size_t)0, EDC_SESSION_MEMORY_COMPACT_ENTRIES,
                           EDC_SESSION_MEMORY_COMPACT_TARGET, EDC_SESSION_MEMORY_COMPACT_TARGET,
                           EDC_SESSION_MEMORY_COMPACT_TARGET);
    if (!m || m->entry_count == 0)
        return out;

    size_t *idx = NULL;
    const size_t n = compact_order(m, &idx);
    for (size_t i = 0; i < n; i++)
    {
        const struct edc_memo_entry *e = &m->entries[idx[i]];
        sds when = edc_datetime_format_min((time_t)(e->updated_at ? e->updated_at : e->created_at));
        out = sdscatprintf(out, "[%s]%s rev %" PRIu64 " — %s", e->id ? e->id : "?",
                           (e->superseded ? " (retired)" : ""), e->updated_seq,
                           e->title ? e->title : "(untitled)");
        if (e->summary && e->summary[0])
        {
            out = sdscat(out, " — ");
            compact_append_clipped(&out, e->summary, COMPACT_SUMMARY_MAX);
        }
        out = sdscatprintf(out, " (%s)\n", when);
        sdsfree(when);
    }
    free(idx);
    return out;
}

int edc_session_memory_hold_task(struct edc_task *task)
{
    /* A running compact no longer holds new/resumed tasks. Concurrency with a compaction is safe:
     * writes are guarded by expected_rev (delete/supersede included) and a compact sees entries
     * written after its snapshot via the notice tail, so there is nothing for a barrier to
     * protect. The function stays (called by sched_attach_maintenance_barrier alongside the fold
     * hold) but is a no-op; the group-fold hold is unaffected. */
    (void)task;
    return 0;
}

bool edc_session_memory_compact_due(struct edc_session *session)
{
    if (!session || !session->memo)
        return false;
    const struct edc_session_memory *m = session->memo;
    if (m->entry_count <= EDC_SESSION_MEMORY_COMPACT_ENTRIES || m->entry_count <= m->compact_at_entries)
        return false;
    return !edc_scheduler_has_pending_system_task(session);
}

struct edc_task *edc_session_memory_start_compact(struct edc_scheduler *sched, struct edc_session *session)
{
    if (!sched || !session || !session->memo)
        return NULL;
    if (edc_scheduler_has_pending_system_task(session))
        return NULL;

    struct edc_session_memory *m = session->memo;
    sds prompt = build_compact_prompt(session);
    sds desc = sdscatprintf(sdsempty(), "compact session memory (session %" PRId64 ", all entries: %zu)",
                            session->session_id, m ? m->entry_count : (size_t)0);
    struct edc_task *task = edc_scheduler_spawn_system_task_as(sched, session, desc, EDC_SINK_SESSION_MEMORY);
    sdsfree(desc);
    if (!task)
    {
        sdsfree(prompt);
        return NULL;
    }
    task->memo_kind = EDC_MEMO_KIND_COMPACT;
    /* The compact prompt already carries the whole-table index. Seed the notice baseline so the
     * task does NOT get a catalogue re-injection (duplicate + huge); it should only learn about
     * entries written AFTER this snapshot, via the notice tail on later tool rounds. */
    task->memo_baseline_done = true;
    task->memo_seen_seq = m->next_seq;

    /* No barrier: existing tasks are no longer hung on this compact. A compaction runs
     * concurrently with foreground work; expected_rev + the notice tail keep writes safe and the
     * compact's view fresh (see edc_session_memory_hold_task). */
    if (!edc_scheduler_attach_input(sched, task, prompt))
    {
        log_error("L2 memo: could not attach the compaction prompt — nothing started");
        edc_task_mark_failed(task);
        sdsfree(prompt);
        return NULL;
    }
    const size_t material_len = sdslen(prompt);
    const int64_t material_tokens = edc_token_estimate_text(prompt);
    sdsfree(prompt);
    m->compact_at_entries = m->entry_count;
    log_info("L2 memo compact start: session=%s task=%s entries=%zu cap=%d material=%zuB(~%" PRId64 " tok)",
             edc_id_str(session->session_id), edc_id_str(task->task_id), m->entry_count,
             EDC_SESSION_MEMORY_COMPACT_ENTRIES, material_len, material_tokens);
    return task;
}

static const char kCurateSystemPrompt[] =
    "You are the session-memory curator for the EdgeClaw agent.\n"
    "\n"
    "You are given the memory of ONE group that was just folded (appended at the end of\n"
    "your input) and the index of the session's existing memory entries. Your job has TWO\n"
    "parts, and both are mandatory:\n"
    "\n"
    "1) RECONCILE the existing entries against the group memory. The group memory is the\n"
    "   NEWER truth. Go through the index, find the entries whose subject the material\n"
    "   covers, read them (memory_get), and check whether what they say still holds. If an\n"
    "   entry's fact has changed, either UPDATE it to the correct content or, if it is\n"
    "   simply obsolete, RETIRE it. An entry that no longer matches the material must not\n"
    "   stay as it is.\n"
    "2) FOLD IN the material's durable knowledge: update a related entry, or create a new\n"
    "   one when nothing related exists.\n"
    "\n"
    "Rules:\n"
    "- SEARCH FIRST: use memory_search (PCRE2 regexes) / memory_list to find related entries, and\n"
    "  memory_get (a list of ids) to read them in full before changing them.\n"
    "- Prefer UPDATE over creating a near-duplicate. memory_update takes a list; for each item pass\n"
    "  the `rev` you read as `expected_rev`; if the tool says an item is stale, re-read and redo it.\n"
    "- RETIRE entries the material shows to be obsolete or wrong: memory_supersede takes a\n"
    "  list of ids and needs no rev.\n"
    "- memory_write a new entry only when nothing related exists, or when the knowledge\n"
    "  genuinely deserves its own entry.\n"
    "- Record knowledge, not activity: decisions, constraints, gotchas, external facts,\n"
    "  exact paths / commands / error text. Never progress logs, todos or transient\n"
    "  conclusions.\n"
    "- Keep entries small: title <= 80 chars, summary <= 240 chars, detail holds the rest.\n"
    "- summary ⊆ detail (enforced, the write is refused otherwise): every concrete fact you\n"
    "  put in the summary -- commit ids, snake_case identifiers -- MUST also appear in the\n"
    "  detail. The summary is what other tasks read WITHOUT fetching the detail, so a fact\n"
    "  that lives only there is lost to them. Paths and numbers are encouraged in detail;\n"
    "  keep them out of the summary unless the detail repeats them.\n"
    "- CHANGING `detail` REQUIRES RESENDING `summary` (enforced): the summary is the entry's\n"
    "  materialized view, so a detail rewrite without it leaves the summary describing a state\n"
    "  that no longer exists. When you condense or rewrite a detail, restate its summary in the\n"
    "  same memory_update item. You already have both from your memory_get.\n"
    "- TIME IS A HINT, NOT A GATE: every history line carries its timestamp and every entry\n"
    "  carries when it was last updated. If the material is NEWER than an entry, reconcile it\n"
    "  (update to the new truth, or retire it); if the material is OLDER than the entry (the\n"
    "  entry was updated afterwards), treat the entry as already current and do NOT regress it.\n"
    "  If they conflict and time cannot settle it, keep both and say so. Timestamps can be\n"
    "  wrong (the host clock may drift); never discard material only because of a timestamp.\n"
    "- You have ONLY the memory tools. Do not try to read files or run commands.\n"
    "\n"
    "If the material changes nothing, say so and change nothing. When you are done, reply\n"
    "with a one-line summary of what you changed.\n";

const char *edc_session_memory_system_prompt(void)
{
    return kCurateSystemPrompt;
}

static sds build_curate_prompt(struct edc_session *session, struct edc_task_group *group, bool all_groups,
                               const char *focus)
{
    sds out = sdsempty();
    if (all_groups)
    {
        bool any = false;
        struct edc_task_group *g = NULL;
        if (session)
        {
            DL_FOREACH(session->groups, g)
            {
                if (g->memory_tokens <= 0)
                    continue;
                sds body = edc_state_store_group_memory_load(session->session_id, g->group_id,
                                                             NULL, NULL, NULL);
                if (!body || sdslen(body) == 0)
                {
                    if (body) sdsfree(body);
                    continue;
                }
                any = true;
                sds when = edc_datetime_format_min((time_t)g->memory_updated_at);
                out = sdscatprintf(out, "\n### group %s (memory last updated %s)\n%s", edc_id_str(g->group_id),
                                   when, body);
                sdsfree(when);
                sdsfree(body);
            }
        }
        if (!any)
            out = sdscat(out, "(no group has memory yet)");
    }
    else
    {
        out = sdscat(out, "## Group memory to curate\n");
        if (group)
        {
            sds when = edc_datetime_format_min((time_t)group->memory_updated_at);
            sds covers = edc_datetime_format_min((time_t)group->memory_covers_to);
            out = sdscatprintf(out, "Group %s — memory last updated %s (covers up to %s).\n",
                               edc_id_str(group->group_id), when, covers);
            sdsfree(when);
            sdsfree(covers);
        }
        out = sdscat(out, "It is **appended at the end of this message** (the fold task's output).\n"
                          "It is the NEWER truth: reconcile the existing entries against it, then fold in\n"
                          "what is new (use the memory tools; search first).\n");
    }

    if (focus && *focus)
        out = sdscatprintf(out, "\n\nAdditional focus: %s", focus);
    out = sdscat(out, "\n\n## Existing session entries\n");

    const struct edc_session_memory *m = session ? session->memo : NULL;
    size_t total = 0;
    sds index = edc_session_memory_index_lines(m, 0, EDC_SESSION_MEMORY_MAX_ENTRIES + 1, &total);
    if (sdslen(index))
        out = sdscatsds(out, index);
    else
        out = sdscat(out, "(none yet)");
    sdsfree(index);
    out = sdscat(out, "\n\nNow use the memory tools on the material above:\n"
                      "1) RECONCILE -- find the existing entries it covers (memory_search / memory_list),\n"
                      "   read each (memory_get), and update or retire any whose facts it has changed;\n"
                      "2) FOLD IN -- update a related entry, or memory_write a new one when nothing\n"
                      "   related exists.\n");
    return out;
}

static sds edc_session_memory_curate_desc(int64_t session_id, int64_t group_id, const int64_t *covered,
                                          size_t covered_n, int64_t fold_task_id)
{
    enum
    {
        kShowMax = 3
    };
    size_t shown = covered_n < kShowMax ? covered_n : (size_t)kShowMax;
    sds out = sdscatprintf(sdsempty(), "curate session memory (session %" PRId64 ", group %" PRId64 ", tasks ",
                           session_id, group_id);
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
    out = sdscat(out, "; from fold ");
    out = sdscat(out, edc_id_str(fold_task_id));
    out = sdscat(out, ")");
    return out;
}

struct edc_task *edc_session_memory_start(struct edc_scheduler *sched, struct edc_session *session,
                                          struct edc_task_group *folded_group, struct edc_task *fold_task,
                                          const struct edc_fold_scope *scope)
{
    if (!sched || !session || !session->memo)
        return NULL;

    sds prompt = build_curate_prompt(session, folded_group, false, NULL);
    sds desc = edc_session_memory_curate_desc(session->session_id, folded_group ? folded_group->group_id : 0,
                                              scope ? scope->task_ids : NULL, scope ? scope->count : 0,
                                              fold_task ? fold_task->task_id : 0);
    struct edc_task *task = edc_scheduler_spawn_system_task_as(sched, session, desc, EDC_SINK_SESSION_MEMORY);
    sdsfree(desc);
    if (!task)
    {
        sdsfree(prompt);
        return NULL;
    }
    task->sink_group = folded_group;

    if (!edc_scheduler_attach_input(sched, task, prompt))
    {
        log_error("L2 memo: could not attach the curation prompt — no curation this round");
        edc_task_mark_failed(task);
        sdsfree(prompt);
        return NULL;
    }
    sdsfree(prompt);

    if (fold_task)
        edc_task_add_dependency(task, fold_task, TASK_DEP_JOIN);
    if (folded_group)
    {
        struct edc_task *m;
        LL_FOREACH2(folded_group->members, m, group_next)
        {
            if (edc_task_is_completed(m) || edc_task_is_cancelled(m) || edc_task_has_failed(m))
                continue;
            edc_task_add_dependency(m, task, TASK_DEP_BARRIER);
        }
    }

    log_info("L2 memo start: session=%s from group=%s task=%s entries=%zu", edc_id_str(session->session_id),
             edc_id_str(folded_group ? folded_group->group_id : 0), edc_id_str(task->task_id),
             session->memo->entry_count);
    return task;
}

struct edc_task *edc_session_memory_start_manual(struct edc_scheduler *sched, struct edc_session *session,
                                                  const char *focus)
{
    if (!sched || !session || !session->memo)
        return NULL;
    if (edc_scheduler_has_pending_system_task(session))
    {
        log_info("L2 memo: manual compaction refused — a system task is already in flight");
        return NULL;
    }

    sds prompt = build_curate_prompt(session, NULL, true, focus);
    sds desc = sdscatprintf(sdsempty(), "curate session memory (session %" PRId64 ", all groups)",
                            session->session_id);
    struct edc_task *task = edc_scheduler_spawn_system_task_as(sched, session, desc, EDC_SINK_SESSION_MEMORY);
    sdsfree(desc);
    if (!task)
    {
        sdsfree(prompt);
        return NULL;
    }
    if (!edc_scheduler_attach_input(sched, task, prompt))
    {
        log_error("L2 memo: could not attach the manual curation prompt — nothing started");
        edc_task_mark_failed(task);
        sdsfree(prompt);
        return NULL;
    }
    sdsfree(prompt);
    log_info("L2 memo start (manual): session=%s task=%s entries=%zu", edc_id_str(session->session_id), edc_id_str(task->task_id),
             session->memo->entry_count);
    return task;
}

static const char kExtractSystemPrompt[] =
    "You are the session-memory curator for the EdgeClaw agent.\n"
    "\n"
    "You are given the raw, UN-FOLDED conversation history of ONE group (appended at the\n"
    "end of your input) and the index of the session's existing memory entries. That\n"
    "history never reached the group memory, so nothing in it is in the session memory\n"
    "yet except what the existing entries already cover. Your job has TWO parts, and both\n"
    "are mandatory:\n"
    "\n"
    "1) RECONCILE the existing entries against the material. The material is the NEWER\n"
    "   truth. Go through the index, find the entries whose subject it covers, read them\n"
    "   (memory_get), and check whether what they say still holds. If an entry's fact has\n"
    "   changed, either UPDATE it to the correct content or, if it is simply obsolete,\n"
    "   RETIRE it. An entry that no longer matches the material must not stay as it is.\n"
    "2) EXTRACT the material's durable knowledge: update a related entry, or create a new\n"
    "   one when nothing related exists.\n"
    "\n"
    "Rules:\n"
    "- SEARCH FIRST: use memory_search (PCRE2 regexes) / memory_list to find related entries, and\n"
    "  memory_get (a list of ids) to read them in full before changing them.\n"
    "- Prefer UPDATE over creating a near-duplicate. memory_update takes a list; for each item pass\n"
    "  the `rev` you read as `expected_rev`; if the tool says an item is stale, re-read and redo it.\n"
    "- RETIRE entries the material shows to be obsolete or wrong: memory_supersede takes a\n"
    "  list of ids and needs no rev.\n"
    "- memory_write a new entry only when nothing related exists, or when the knowledge\n"
    "  genuinely deserves its own entry.\n"
    "- Record knowledge, not activity: decisions, constraints, gotchas, external facts,\n"
    "  exact paths / commands / error text. Never progress logs, todos or transient\n"
    "  conclusions.\n"
    "- Keep entries small: title <= 80 chars, summary <= 240 chars, detail holds the rest.\n"
    "- summary ⊆ detail (enforced, the write is refused otherwise): every concrete fact you\n"
    "  put in the summary -- commit ids, snake_case identifiers -- MUST also appear in the\n"
    "  detail. The summary is what other tasks read WITHOUT fetching the detail, so a fact\n"
    "  that lives only there is lost to them. Paths and numbers are encouraged in detail;\n"
    "  keep them out of the summary unless the detail repeats them.\n"
    "- CHANGING `detail` REQUIRES RESENDING `summary` (enforced): the summary is the entry's\n"
    "  materialized view, so a detail rewrite without it leaves the summary describing a state\n"
    "  that no longer exists. When you condense or rewrite a detail, restate its summary in the\n"
    "  same memory_update item. You already have both from your memory_get.\n"
    "- TIME IS A HINT, NOT A GATE: every history line carries its timestamp and every entry\n"
    "  carries when it was last updated. If the material is NEWER than an entry, reconcile it\n"
    "  (update to the new truth, or retire it); if the material is OLDER than the entry (the\n"
    "  entry was updated afterwards), treat the entry as already current and do NOT regress it.\n"
    "  If they conflict and time cannot settle it, keep both and say so. Timestamps can be\n"
    "  wrong (the host clock may drift); never discard material only because of a timestamp.\n"
    "- You have ONLY the memory tools. Do not try to read files or run commands.\n"
    "\n"
    "If the material changes nothing, say so and change nothing. When you are done, reply\n"
    "with a one-line summary of what you changed.\n";

const char *edc_session_memory_extract_prompt(void)
{
    return kExtractSystemPrompt;
}

static const char *kExtractSummarySystemPrompt =
    "You are a knowledge-extraction assistant. Read the raw, UN-FOLDED conversation history of ONE "
    "group (in your input) and compress it into KNOWLEDGE CANDIDATES for a session memory.\n"
    "Do NOT continue the conversation, do NOT answer anything in it, and do NOT call tools. "
    "Output ONLY the candidates.\n"
    "\n"
    "Format: a markdown list grouped by subject. Each candidate is one bullet:\n"
    "- **<short subject>**: <the durable fact -- a decision, constraint, gotcha, external fact, "
    "or exact path / command / error text>. (source: <task id>, <timestamp>)\n"
    "\n"
    "Rules:\n"
    "- Record KNOWLEDGE, not activity: no progress logs, no todos, no transient conclusions.\n"
    "- Keep exact file paths, function names, commands and error messages verbatim -- these are "
    "the facts a later reader cannot reconstruct.\n"
    "- If several messages say the same thing, merge into one candidate; if a later message "
    "corrects an earlier one, keep the newer truth and note it superseded the older.\n"
    "- Skip greetings, acknowledgements and anything already reflected in the stated index.\n"
    "- Be concise but complete: every candidate must stand alone without the surrounding chat.\n";

const char *edc_session_memory_extract_summary_prompt(void)
{
    return kExtractSummarySystemPrompt;
}

int64_t edc_group_extract_corpus_cap(const struct edc_task_group *group)
{
    if (!group || group->extract_summary_budget <= 0)
        return EDC_FOLD_MAX_CORPUS_TOKENS;
    int64_t cap = group->extract_summary_budget;
    if (cap < EDC_FOLD_MIN_CORPUS_TOKENS)
        cap = EDC_FOLD_MIN_CORPUS_TOKENS;
    if (cap > EDC_FOLD_MAX_CORPUS_TOKENS)
        cap = EDC_FOLD_MAX_CORPUS_TOKENS;
    return cap;
}

void edc_group_extract_shrink_budget(struct edc_task_group *group)
{
    if (!group)
        return;
    int64_t cur = group->extract_summary_budget > 0 ? group->extract_summary_budget : EDC_FOLD_MAX_CORPUS_TOKENS;
    cur /= 2;
    if (cur < EDC_FOLD_MIN_CORPUS_TOKENS)
        cur = EDC_FOLD_MIN_CORPUS_TOKENS;
    group->extract_summary_budget = cur;
    log_info("L2 extract: group %s corpus budget cut to %" PRId64 " tokens after a failure",
             edc_id_str(group->group_id), cur);
}

void edc_group_extract_reset_budget(struct edc_task_group *group)
{
    if (group)
        group->extract_summary_budget = 0;
}

struct extract_piece
{
    struct edc_task *task;
    struct edc_turn *turn;
    size_t turn_index;
    size_t msg_index;
    cJSON *msg;
    int64_t tokens;
};

static void extract_free_pieces(struct extract_piece *ps, size_t cnt)
{
    if (!ps)
        return;
    for (size_t i = 0; i < cnt; i++)
        if (ps[i].msg)
            cJSON_Delete(ps[i].msg);
    free(ps);
}

static void extract_push(struct extract_piece **ps, size_t *cnt, size_t *cap, struct edc_task *t, struct edc_turn *turn,
                         size_t turn_index)
{
    size_t len = (size_t)turn->msg_count;
    size_t from = (turn->memo_prefix > 0) ? (size_t)turn->memo_prefix : 0;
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
        struct extract_piece *fp = &(*ps)[(*cnt)++];
        fp->task = t;
        fp->turn = turn;
        fp->turn_index = turn_index;
        fp->msg_index = mi;
        fp->msg = msg;
        fp->tokens = edc_token_estimate_msg(msg);
    }
}

struct edc_extract_cut
{
    int64_t task_id;
    uint32_t turn;
    uint32_t prefix;
};

static size_t extract_collect(struct edc_task *const *members, size_t n, struct extract_piece **out)
{
    struct extract_piece *ps = NULL;
    size_t cnt = 0, cap = 0;
    for (size_t i = 0; i < n; i++)
    {
        struct edc_task *t = members[i];
        for (size_t qi = t->turns.head; qi < t->turns.tail; qi++)
            extract_push(&ps, &cnt, &cap, t, t->turns.data[qi], qi);
    }
    *out = ps;
    return cnt;
}

static sds build_extract_prompt(struct edc_session *session, struct edc_task_group *group,
                                struct edc_extract_cut *out_cut, struct edc_fold_scope *out_scope)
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
    if (!session || !group)
        return NULL;

    size_t n = 0;
    struct edc_task **members = edc_task_group_content_order(group, &n);
    struct extract_piece *ps = NULL;
    size_t cnt = extract_collect(members, n, &ps);
    if (cnt == 0)
    {
        free(members);
        extract_free_pieces(ps, cnt);
        return NULL;
    }

    int64_t total = 0;
    for (size_t i = 0; i < cnt; i++)
        total += ps[i].tokens;

    const int64_t corpus_cap =
        edc_group_extract_corpus_cap(group);
    size_t cut_at = cnt;
    if (total > corpus_cap)
    {
        int64_t acc = 0;
        cut_at = 0;
        while (cut_at < cnt && acc + ps[cut_at].tokens <= corpus_cap)
        {
            acc += ps[cut_at].tokens;
            cut_at++;
        }
        if (cut_at == 0)
            cut_at = 1;
        log_info("L2 memo extract: group %s corpus %" PRId64 " > cap %" PRId64
                 " — extracting the oldest %zu of %zu msgs",
                 edc_id_str(group->group_id), total, corpus_cap, cut_at, cnt);
    }

    size_t first_line_max = 0;
    if (cut_at == 1 && cnt > 0 && ps[0].tokens > corpus_cap)
        first_line_max = (size_t)corpus_cap * 4;

    if (out_cut)
    {
        if (cut_at < cnt)
        {
            out_cut->task_id = ps[cut_at].task->task_id;
            out_cut->turn = (uint32_t)ps[cut_at].turn_index;
            out_cut->prefix = (uint32_t)ps[cut_at].msg_index;
        }
        else
        {
            struct extract_piece *last = &ps[cnt - 1];
            out_cut->task_id = last->task->task_id;
            out_cut->turn = (uint32_t)last->turn_index;
            out_cut->prefix = (uint32_t)last->turn->msg_count;
        }
    }

    sds out = sdscatprintf(sdsempty(),
                           "## Group history to compress into knowledge candidates\n"
                           "Group %s. Everything below is raw, un-folded conversation history (tasks in\n"
                           "content order) that has NOT reached the session memory yet. Compress it into\n"
                           "the candidate list your instructions ask for; do NOT answer the conversation.\n\n",
                           edc_id_str(group->group_id));
    if (group->memory_tokens > 0)
    {
        sds when = edc_datetime_format_min((time_t)group->memory_updated_at);
        out = sdscatprintf(out,
                           "This group has a memory last updated %s (not included here); the entries below are the\n"
                           "session's known state.\n\n",
                           when);
        sdsfree(when);
    }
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
            out = sdscatprintf(out, "\n### [task %s] %s\n", edc_id_str(tk->task_id), tk->description ? tk->description : "");
        }
        cJSON *m = ps[i].msg;
        if (cJSON_GetStringValue(cJSON_GetObjectItem(m, "role")))
        {
            sds line = edc_turn_render_message(m);
            if (i == 0 && first_line_max > 0 && sdslen(line) > first_line_max)
            {
                sdsrange(line, 0, (ssize_t)first_line_max - 1);
                line = sdscat(line, "… [truncated]");
            }
            out = sdscatprintf(out, "%s\n", line);
            sdsfree(line);
        }
    }

    out = sdscat(out, "\n\nOutput the KNOWLEDGE CANDIDATES now (markdown bullets grouped by "
                      "subject; each with source task and timestamp). Do not answer the "
                      "conversation.\n");

    free(members);
    extract_free_pieces(ps, cnt);
    return out;
}

size_t edc_task_group_extractable_msg_count(struct edc_task_group *group)
{
    if (!group)
        return 0;
    size_t total = 0;
    struct edc_task *t;
    LL_FOREACH2(group->members, t, group_next)
    {
        if (edc_task_is_memory_sink(t))
            continue;
        for (size_t qi = t->turns.head; qi < t->turns.tail; qi++)
        {
            struct edc_turn *turn = t->turns.data[qi];
            size_t len = (size_t)turn->msg_count;
            size_t from = (turn->memo_prefix > 0) ? (size_t)turn->memo_prefix : 0;
            if (from < len)
                total += len - from;
        }
    }
    return total;
}

bool edc_session_memory_extract_due(struct edc_task_group *group, const struct edc_config *conf, time_t now)
{
    if (!group || edc_task_group_is_system(group))
        return false;
    if (edc_task_group_is_archived(group))
        return false;
    if (group->member_count == 0)
        return false;
    if (group->memo_extract_failures >= EDC_MEMO_EXTRACT_MAX_FAILURES)
        return false;

    if (group->busy_members > 0)
        return false;
    if (group->idle_since == 0)
        return false;
    if (now < group->idle_since + EDC_MEMO_EXTRACT_IDLE_SECS)
        return false;

    if (edc_task_group_extractable_msg_count(group) == 0)
        return false;

    if (edc_group_fold_due(group, conf))
        return false;
    if (edc_group_fold_in_flight(group))
        return false;

    return true;
}

static struct edc_task *extract_curate_start(struct edc_scheduler *sched, struct edc_session *session,
                                             struct edc_task_group *group, struct edc_task *summary_task,
                                             const struct edc_extract_cut *cut, const struct edc_fold_scope *scope)
{
    sds prompt = build_curate_prompt(session, group, false, NULL);
    sds desc = edc_session_memory_curate_desc(session->session_id, group->group_id,
                                              scope ? scope->task_ids : NULL, scope ? scope->count : 0,
                                              summary_task ? summary_task->task_id : 0);
    struct edc_task *task = edc_scheduler_spawn_system_task_as(sched, session, desc, EDC_SINK_SESSION_MEMORY);
    sdsfree(desc);
    if (!task)
    {
        sdsfree(prompt);
        return NULL;
    }
    task->sink_group = group;
    task->memo_cut_task_id = cut->task_id;
    task->memo_cut_turn = cut->turn;
    task->memo_cut_prefix = cut->prefix;
    if (!edc_scheduler_attach_input(sched, task, prompt))
    {
        edc_task_mark_failed(task);
        sdsfree(prompt);
        return NULL;
    }
    sdsfree(prompt);
    if (summary_task)
        edc_task_add_dependency(task, summary_task, TASK_DEP_JOIN);
    return task;
}

static struct edc_task *extract_start(struct edc_scheduler *sched, struct edc_session *session,
                                      struct edc_task_group *group)
{
    if (!sched || !session || !session->memo || !group)
        return NULL;
    if (edc_scheduler_has_pending_system_task(session))
        return NULL;

    struct edc_extract_cut cut;
    memset(&cut, 0, sizeof(cut));
    struct edc_fold_scope scope;
    memset(&scope, 0, sizeof(scope));
    sds prompt = build_extract_prompt(session, group, &cut, &scope);
    if (!prompt)
    {
        edc_fold_scope_free(&scope);
        return NULL;
    }

    sds desc = edc_group_fold_scope_desc("extract knowledge candidates", session->session_id, group->group_id,
                                         scope.task_ids, scope.count, cut.task_id, cut.turn, cut.prefix);
    struct edc_task *l1 = edc_scheduler_spawn_system_task_as(sched, session, desc, EDC_SINK_SESSION_MEMORY);
    sdsfree(desc);
    if (!l1)
    {
        sdsfree(prompt);
        edc_fold_scope_free(&scope);
        return NULL;
    }
    l1->memo_kind = EDC_MEMO_KIND_EXTRACT_SUMMARY;
    l1->sink_group = group;
    l1->memo_cut_task_id = cut.task_id;
    l1->memo_cut_turn = cut.turn;
    l1->memo_cut_prefix = cut.prefix;
    if (!edc_scheduler_attach_input(sched, l1, prompt))
    {
        log_error("L2 extract summary: could not attach the prompt for group %s — nothing started",
                  edc_id_str(group->group_id));
        edc_task_mark_failed(l1);
        sdsfree(prompt);
        edc_fold_scope_free(&scope);
        edc_session_memory_extract_note_failure(group);
        return NULL;
    }
    sdsfree(prompt);

    struct edc_task *l2 = extract_curate_start(sched, session, group, l1, &cut, &scope);
    edc_fold_scope_free(&scope);
    (void)l2;

    log_info("L2 extract start: session=%s group=%s L1=%s cut=task %s turn %u msg %u",
             edc_id_str(session->session_id), edc_id_str(group->group_id), edc_id_str(l1->task_id),
             edc_id_str(l1->memo_cut_task_id), l1->memo_cut_turn, l1->memo_cut_prefix);
    return l1;
}

bool edc_session_memory_extract_try(struct edc_scheduler *sched, struct edc_session_manager *sessions,
                                    struct edc_config *conf, struct edc_session **out_session)
{
    if (out_session)
        *out_session = NULL;
    if (!sched || !sessions)
        return false;

    /* Automatic session-memo extraction is OPT-IN (default off). Tasks can record durable
     * knowledge themselves via memory_write, so the idle-time background extract is no
     * longer a requirement. This is the single choke point for the automatic path -- both
     * the extract-scan timer service and the post-task-advance hook come through here -- so
     * gating here covers the whole mechanism. Manual `/session memo` curation/compact and
     * fold-chained curation take different paths and are unaffected. */
    if (!conf || !conf->memo_extract)
        return false;

    time_t now = time(NULL);
    struct edc_session_manager *sm = sessions;
    for (int si = 0; si < sm->session_count; si++)
    {
        struct edc_session *sess = sm->sessions[si];
        if (!sess || !sess->memo)
            continue;
        if (edc_scheduler_has_pending_system_task(sess))
            continue;

        struct edc_task_group *g;
        DL_FOREACH(sess->groups, g)
        {
            edc_task_group_refresh_busy(g, now);
            if (!edc_session_memory_extract_due(g, conf, now))
                continue;
            log_info("L2 memo extract trigger: group %s idle, %zu msgs pending", edc_id_str(g->group_id),
                     edc_task_group_extractable_msg_count(g));
            struct edc_task *task = extract_start(sched, sess, g);
            if (task)
            {
                if (out_session)
                    *out_session = sess;
                return true;
            }
        }
    }
    return false;
}

void edc_session_memory_extract_note_failure(struct edc_task_group *group)
{
    if (!group)
        return;
    group->memo_extract_failures++;
    edc_group_extract_shrink_budget(group);
    if (group->memo_extract_failures >= EDC_MEMO_EXTRACT_MAX_FAILURES)
        log_error("L2 memo extract: group %s failed %d times in a row — automatic extraction is paused for this "
                  "group (do new work in it, or fold it, to try again)",
                  edc_id_str(group->group_id), group->memo_extract_failures);
    else
        log_info("L2 memo extract: group %s failure %d/%d", edc_id_str(group->group_id), group->memo_extract_failures,
                 EDC_MEMO_EXTRACT_MAX_FAILURES);
}

void edc_session_memory_extract_note_progress(struct edc_task_group *group)
{
    if (!group)
        return;
    if (group->memo_extract_failures > 0)
    {
        log_info("L2 memo extract: group %s failure streak cleared (was %d)", edc_id_str(group->group_id),
                 group->memo_extract_failures);
        group->memo_extract_failures = 0;
    }
    edc_group_extract_reset_budget(group);
}

static void extract_turn_whole(struct edc_turn *turn)
{
    size_t len = (size_t)turn->msg_count;
    if ((size_t)turn->memo_prefix < len)
        turn->memo_prefix = (int)len;
}

static void extract_turn_prefix(struct edc_turn *turn, uint32_t prefix)
{
    size_t len = (size_t)turn->msg_count;
    size_t want = prefix;
    if (want > len)
        want = len;
    if ((size_t)turn->memo_prefix < want)
        turn->memo_prefix = (int)want;
}

bool edc_session_memory_extract_land(struct edc_task *task)
{
    struct edc_task_group *group = task ? task->sink_group : NULL;
    if (!group || !task->memo_cut_task_id)
    {
        log_error("L2 memo extract: task %s carries no resolvable cut — watermark unchanged",
                  edc_id_str(task ? task->task_id : 0));
        edc_session_memory_extract_note_failure(group);
        return false;
    }

    size_t n = 0;
    struct edc_task **members = edc_task_group_content_order(group, &n);
    struct edc_task *cut_member = NULL;
    for (size_t i = 0; i < n && !cut_member; i++)
    {
        if (task->memo_cut_task_id > 0 && members[i]->task_id == task->memo_cut_task_id)
            cut_member = members[i];
    }

    struct edc_turn *cut_turn = NULL;
    if (cut_member && (size_t)task->memo_cut_turn >= cut_member->turns.head &&
        (size_t)task->memo_cut_turn < cut_member->turns.tail)
        cut_turn = cut_member->turns.data[(size_t)task->memo_cut_turn];

    if (!cut_member || !cut_turn)
    {
        log_error("L2 memo extract: cut (task=%s turn=%u) does not resolve in group %s — watermark unchanged",
                  edc_id_str(task->memo_cut_task_id), task->memo_cut_turn, edc_id_str(group->group_id));
        free(members);
        edc_session_memory_extract_note_failure(group);
        return false;
    }

    size_t advanced_turns = 0;
    for (size_t i = 0; i < n; i++)
    {
        struct edc_task *t = members[i];
        bool stop_after = false;
        for (size_t qi = t->turns.head; qi < t->turns.tail; qi++)
        {
            struct edc_turn *turn = t->turns.data[qi];
            if (turn == cut_turn)
            {
                extract_turn_prefix(turn, task->memo_cut_prefix);
                stop_after = true;
                break;
            }
            extract_turn_whole(turn);
            advanced_turns++;
        }
        if (t == cut_member)
            break;
    }
    free(members);

    edc_session_memory_extract_note_progress(group);
    log_info("L2 memo extract done: group %s advanced %zu turns, cut at task %s turn %u msg %u", edc_id_str(group->group_id),
             advanced_turns, edc_id_str(task->memo_cut_task_id), task->memo_cut_turn, task->memo_cut_prefix);
    return true;
}

sds edc_session_memory_show_text(const struct edc_session_memory *m, const char *id)
{
    if (!m)
        return sdsnew("**Session memory** — no session loaded.");

    if (id && *id)
    {
        sds detail = edc_session_memory_get_detail(m, id);
        if (!detail)
            return sdscatprintf(sdsempty(), "**Session memory** — no entry `%s`.", id);
        struct edc_memo_entry *e = NULL;
        for (size_t i = 0; i < m->entry_count; i++)
        {
            if (m->entries[i].id && strcmp(m->entries[i].id, id) == 0)
                e = &m->entries[i];
        }
        sds out = sdscatprintf(sdsempty(), "**Session memory · %s**%s\n\n", id,
                               (e && e->superseded) ? " (retired)" : "");
        if (e && e->title)
            out = sdscatprintf(out, "**%s**\n\n", e->title);
        out = sdscatsds(out, detail);
        if (e && e->sources)
            out = sdscatprintf(out, "\n\n_sources: %s_", e->sources);
        if (e && e->proposed_by)
            out = sdscatprintf(out, "  _proposed by task %s_", e->proposed_by);
        sdsfree(detail);
        return out;
    }

    size_t total = 0;
    sds lines = edc_session_memory_index_lines(m, 0, 200, &total);
    if (total == 0)
        return sdsnew("**Session memory** — nothing yet. It fills up when a group is folded "
                      "(`/group fold`) or a task records something (`memory_write`).");
    sds out = sdscatprintf(sdsempty(), "**Session memory** — %zu entr%s\n\n", total, total == 1 ? "y" : "ies");
    out = sdscatsds(out, lines);
    out = sdscat(out, "\n\n`/session memo show <id>` for one entry · `/session memo search <q>` · "
                      "`/session memo compact` to curate now");
    sdsfree(lines);
    return out;
}

sds edc_session_memory_search_text(const struct edc_session_memory *m, const char *query)
{
    if (!m || !query || !*query)
        return sdsnew("Usage: `/session memo search <keyword>`");
    size_t hits = 0;
    sds lines = edc_session_memory_search_lines(m, query, 50, &hits);
    if (hits == 0)
    {
        sdsfree(lines);
        return sdscatprintf(sdsempty(), "**Session memory** — nothing matches `%s`.", query);
    }
    sds out = sdscatprintf(sdsempty(), "**Session memory** — %zu hit%s for `%s`\n\n", hits, hits == 1 ? "" : "s",
                           query);
    out = sdscatsds(out, lines);
    sdsfree(lines);
    return out;
}

enum edc_memo_write_result edc_session_memory_update(struct edc_session_memory *m, const char *id, const char *title,
                                                     const char *summary, const char *detail, uint64_t expected_rev,
                                                     uint64_t *out_rev)
{
    if (out_rev)
        *out_rev = 0;
    struct edc_memo_entry *e = edc_session_memory_entry(m, id);
    if (!e)
        return EDC_MEMO_WRITE_NOT_FOUND;
    if (expected_rev != e->updated_seq)
    {
        if (out_rev)
            *out_rev = e->updated_seq;
        return EDC_MEMO_WRITE_CONFLICT;
    }
    uint32_t changed = 0;
    if (title && (!e->title || strcmp(title, e->title) != 0))
        changed |= EDC_MEMO_F_TITLE;
    if (summary && (!e->summary || strcmp(summary, e->summary) != 0))
        changed |= EDC_MEMO_F_SUMMARY;
    if (detail)
    {
        sds old = (m->session_id > 0) ? edc_state_store_memo_detail_load(m->session_id, id) : NULL;
        if (!old || strcmp(detail, old) != 0)
            changed |= EDC_MEMO_F_DETAIL;
        if (old)
            sdsfree(old);
    }
    if (title)
    {
        free(e->title);
        e->title = strdup(title);
    }
    if (summary)
    {
        free(e->summary);
        e->summary = strdup(summary);
    }
    if (detail && m->session_id > 0)
    {
        edc_state_store_memo_detail_save(m->session_id, id, detail);
    }
    uint64_t seq = edc_session_memory_add_event(m, id, EDC_MEMO_UPDATED, e->title, e->summary);
    e->updated_seq = seq;
    e->updated_at = (uint64_t)edc_datetime_now();
    if (m->event_count > 0 && m->events[m->event_count - 1].seq == seq)
        m->events[m->event_count - 1].changed = changed;
    if (out_rev)
        *out_rev = seq;
    memo_trim_if_due(m);
    return EDC_MEMO_WRITE_OK;
}

/* Validate a whole retire/delete batch BEFORE mutating anything: every id must resolve, and
 * when expected_revs is given every entry must still be at the rev the caller read. This is the
 * same optimistic-concurrency guard edc_session_memory_update() applies to writes; without it a
 * delete/supersede decided from a stale view could swallow facts another task just wrote. */
static bool memo_mutate_batch_validate(struct edc_session_memory *m, const char *const *ids, size_t n,
                                       const uint64_t *expected_revs, const char **out_conflict)
{
    if (out_conflict)
        *out_conflict = NULL;
    if (!m || !ids || n == 0)
        return false;
    for (size_t i = 0; i < n; i++)
    {
        struct edc_memo_entry *e = ids[i] ? edc_session_memory_entry(m, ids[i]) : NULL;
        if (!e)
        {
            if (out_conflict)
                *out_conflict = ids[i] ? ids[i] : "(not a string)";
            return false;
        }
        if (expected_revs && expected_revs[i] != e->updated_seq)
        {
            if (out_conflict)
                *out_conflict = ids[i];
            return false;
        }
    }
    return true;
}

bool edc_session_memory_supersede(struct edc_session_memory *m, const char *const *ids, size_t n,
                                  const uint64_t *expected_revs, const char **out_conflict)
{
    if (!memo_mutate_batch_validate(m, ids, n, expected_revs, out_conflict))
        return false;
    for (size_t i = 0; i < n; i++)
    {
        struct edc_memo_entry *e = edc_session_memory_entry(m, ids[i]);
        if (e->superseded)
            continue;
        e->superseded = true;
        uint64_t seq = edc_session_memory_add_event(m, ids[i], EDC_MEMO_SUPERSEDED, e->title, e->summary);
        e->updated_seq = seq;
        e->updated_at = (uint64_t)edc_datetime_now();
        if (m->event_count > 0 && m->events[m->event_count - 1].seq == seq)
            m->events[m->event_count - 1].changed = EDC_MEMO_F_RETIRED;
    }
    memo_trim_if_due(m);
    return true;
}

bool edc_session_memory_delete(struct edc_session_memory *m, const char *const *ids, size_t n,
                               const uint64_t *expected_revs, const char **out_conflict)
{
    if (!memo_mutate_batch_validate(m, ids, n, expected_revs, out_conflict))
        return false;
    for (size_t i = 0; i < n; i++)
    {
        struct edc_memo_entry *e = edc_session_memory_entry(m, ids[i]);
        edc_session_memory_add_event(m, ids[i], EDC_MEMO_DELETED, e->title, e->summary);
        size_t idx = (size_t)(e - m->entries);
        memo_entry_free(&m->entries[idx]);
        memmove(&m->entries[idx], &m->entries[idx + 1], (m->entry_count - idx - 1) * sizeof(*m->entries));
        m->entry_count--;
    }
    return true;
}

size_t edc_session_memory_trim_events(struct edc_session_memory *m)
{
    if (!m || m->event_count <= EDC_SESSION_MEMORY_KEEP_EVENTS)
        return 0;

    size_t drop = m->event_count - EDC_SESSION_MEMORY_KEEP_EVENTS;
    for (size_t i = 0; i < drop; i++)
    {
        if (m->events[i].seq > m->pruned_before)
            m->pruned_before = m->events[i].seq;
        memo_event_free(&m->events[i]);
    }
    memmove(m->events, m->events + drop, (m->event_count - drop) * sizeof(*m->events));
    m->event_count -= drop;
    return drop;
}

static void memo_trim_if_due(struct edc_session_memory *m)
{
    if (!m || m->event_count <= EDC_SESSION_MEMORY_TRIM_EVENTS)
        return;
    size_t dropped = edc_session_memory_trim_events(m);
    log_info("session memory: trimmed %zu old events, %zu kept", dropped, m->event_count);
}

sds edc_session_memory_notice(const struct edc_session_memory *m, uint64_t seen, size_t cap, uint64_t *out_max_injected)
{
    if (out_max_injected)
        *out_max_injected = 0;
    if (!m || m->next_seq <= seen || m->event_count == 0)
        return NULL;

    const struct edc_memo_event **picked = malloc(m->event_count * sizeof(*picked));
    if (!picked)
        return NULL;
    size_t npick = 0;
    for (size_t i = 0; i < m->event_count; i++)
    {
        const struct edc_memo_event *e = &m->events[i];
        if (e->seq <= seen || !e->entry_id)
            continue;
        size_t j = 0;
        for (; j < npick; j++)
        {
            if (picked[j]->entry_id && strcmp(picked[j]->entry_id, e->entry_id) == 0)
            {
                if (e->seq > picked[j]->seq)
                    picked[j] = e;
                break;
            }
        }
        if (j == npick)
            picked[npick++] = e;
    }
    if (npick == 0)
    {
        free(picked);
        return NULL;
    }

    if (npick > cap * 3)
    {
        free(picked);
        sds out = sdscatprintf(sdsempty(),
                               "## Session Memory Updates  (注意：%zu 项变化积压 / 记忆共 %zu 条)\n"
                               "Backlog too large to list one by one — these changes are NOT being reported. "
                               "Use memory_list / memory_search to read the CURRENT state; the change feed will "
                               "resume from now on.",
                               npick, m->entry_count);
        if (out_max_injected)
            *out_max_injected = m->next_seq;
        return out;
    }

    for (size_t i = 1; i < npick; i++)
    {
        const struct edc_memo_event *cur = picked[i];
        size_t j = i;
        while (j > 0 && picked[j - 1]->seq > cur->seq)
        {
            picked[j] = picked[j - 1];
            j--;
        }
        picked[j] = cur;
    }

    size_t first = 0;
    size_t shown = (npick > cap) ? cap : npick;

    sds body = sdsempty();
    for (size_t i = first; i < first + shown; i++)
    {
        const struct edc_memo_event *ev = picked[i];
        const struct edc_memo_entry *en = NULL;
        for (size_t k = 0; k < m->entry_count; k++)
        {
            if (m->entries[k].id && strcmp(m->entries[k].id, ev->entry_id) == 0)
            {
                en = &m->entries[k];
                break;
            }
        }
        if (sdslen(body))
            body = sdscat(body, "\n");
        sds when = edc_datetime_format_min((time_t)ev->ts);
        if (ev->kind == EDC_MEMO_DELETED)
        {
            body = sdscatprintf(body, "- [%s] deleted (%s)", ev->entry_id, when);
            sdsfree(when);
            continue;
        }
        body = sdscatprintf(body, "- [%s] %s: %s", ev->entry_id, edc_memo_event_kind_name(ev->kind),
                            en && en->title ? en->title : (ev->title ? ev->title : "(untitled)"));
        if (ev->kind == EDC_MEMO_UPDATED && ev->changed)
        {
            static const struct
            {
                uint32_t bit;
                const char *name;
            } kFields[] = {
                {EDC_MEMO_F_TITLE, "title"},
                {EDC_MEMO_F_SUMMARY, "summary"},
                {EDC_MEMO_F_DETAIL, "detail"},
                {EDC_MEMO_F_RETIRED, "retired"},
            };
            sds fields = sdsempty();
            for (size_t f = 0; f < sizeof(kFields) / sizeof(kFields[0]); f++)
            {
                if (!(ev->changed & kFields[f].bit))
                    continue;
                if (sdslen(fields))
                    fields = sdscat(fields, "+");
                fields = sdscat(fields, kFields[f].name);
            }
            if (sdslen(fields))
            {
                body = sdscatprintf(body, " (%s changed)", fields);
                sdsfree(fields);
                body = sdscatprintf(body, " (%s)", when);
                sdsfree(when);
                continue;
            }
            sdsfree(fields);
        }
        const char *sum = (en && en->summary && en->summary[0]) ? en->summary : ev->summary;
        if (sum && sum[0])
            body = sdscatprintf(body, " — %s", sum);
        body = sdscatprintf(body, " (%s)", when);
        sdsfree(when);
    }

    sds out = sdscatprintf(sdsempty(), "## Session Memory Updates  (本次 %zu 项变化 / 记忆共 %zu 条)\n", npick,
                           m->entry_count);
    if (seen < m->pruned_before)
        out = sdscatprintf(out, "[events up to seq %" PRIu64 " were compacted away — the index/search hold the full picture]\n",
                           m->pruned_before);
    out = sdscatsds(out, body);
    sdsfree(body);
    if (npick > shown)
        out = sdscatprintf(out, "\n… %zu more（memory_list [offset] [n] / memory_search <patterns> / memory_get <ids>）",
                           npick - shown);
    else
        out = sdscat(out, "\n（memory_list / memory_search / memory_get 可查完整内容）");
    out = sdscat(out,
                 "\n\nWhen you act on memory, do NOT just append: RECONCILE first (memory_search / memory_get; "
                 "memory_update an entry that is now wrong, memory_supersede one that is obsolete), then MERGE "
                 "into a related entry; memory_write only when nothing related exists. memory_update needs the "
                 "entry's `rev` as expected_rev.");

    uint64_t watermark = m->next_seq;
    if (shown > 0)
        watermark = picked[first + shown - 1]->seq;
    free(picked);
    if (out_max_injected)
        *out_max_injected = watermark;
    return out;
}

void edc_session_memory_adopt_task(struct edc_session *session, struct edc_task *task)
{
    if (!session || !task || !session->memo)
        return;
    task->memo_seen_seq = 0;
    task->memo_baseline_done = false;
    task->memo_notice_catalogue = false;
}

void edc_session_memory_note_proposer(struct edc_memo_entry *entry, const char *task_id)
{
    if (!entry)
        return;
    free(entry->proposed_by);
    entry->proposed_by = dup_or_null(task_id);
}

static void json_add_str(cJSON *o, const char *key, const char *v)
{
    if (v)
        cJSON_AddStringToObject(o, key, v);
}

cJSON *edc_session_memory_to_json(const struct edc_session_memory *m)
{
    cJSON *root = cJSON_CreateObject();
    if (!m)
        return root;

    cJSON_AddNumberToObject(root, "next_seq", (double)m->next_seq);
    cJSON_AddNumberToObject(root, "next_entry_id", (double)m->next_entry_id);
    cJSON_AddNumberToObject(root, "pruned_before", (double)m->pruned_before);

    cJSON *events = cJSON_AddArrayToObject(root, "events");
    for (size_t i = 0; i < m->event_count; i++)
    {
        const struct edc_memo_event *e = &m->events[i];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "seq", (double)e->seq);
        cJSON_AddNumberToObject(o, "ts", (double)e->ts);
        json_add_str(o, "entry_id", e->entry_id);
        cJSON_AddStringToObject(o, "kind", edc_memo_event_kind_name(e->kind));
        json_add_str(o, "title", e->title);
        json_add_str(o, "summary", e->summary);
        cJSON_AddItemToArray(events, o);
    }

    cJSON *entries = cJSON_AddArrayToObject(root, "entries");
    for (size_t i = 0; i < m->entry_count; i++)
    {
        const struct edc_memo_entry *e = &m->entries[i];
        cJSON *o = cJSON_CreateObject();
        json_add_str(o, "id", e->id);
        json_add_str(o, "title", e->title);
        json_add_str(o, "summary", e->summary);
        json_add_str(o, "sources", e->sources);
        json_add_str(o, "proposed_by", e->proposed_by);
        cJSON_AddNumberToObject(o, "created_seq", (double)e->created_seq);
        cJSON_AddNumberToObject(o, "updated_seq", (double)e->updated_seq);
        cJSON_AddNumberToObject(o, "created_at", (double)e->created_at);
        cJSON_AddNumberToObject(o, "updated_at", (double)e->updated_at);
        cJSON_AddBoolToObject(o, "superseded", e->superseded);
        cJSON_AddItemToArray(entries, o);
    }

    return root;
}

static const char *json_str(const cJSON *o, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

static double json_num(const cJSON *o, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsNumber(v) ? v->valuedouble : 0;
}

struct edc_session_memory *edc_session_memory_from_json(const cJSON *json)
{
    struct edc_session_memory *m = edc_session_memory_new();
    if (!m)
        return NULL;
    if (!json || !cJSON_IsObject(json))
        return m;

    m->next_seq = (uint64_t)json_num(json, "next_seq");
    m->next_entry_id = (uint64_t)json_num(json, "next_entry_id");
    m->pruned_before = (uint64_t)json_num(json, "pruned_before");

    const cJSON *ev;
    cJSON_ArrayForEach(ev, cJSON_GetObjectItemCaseSensitive(json, "events"))
    {
        const char *eid = json_str(ev, "entry_id");
        if (!eid)
            continue;
        uint64_t seq = (uint64_t)json_num(ev, "seq");
        if (!append_event(m, seq, (uint64_t)json_num(ev, "ts"), eid, edc_memo_event_classify_kind(json_str(ev, "kind")),
                          json_str(ev, "title"), json_str(ev, "summary")))
            continue;
        if (seq > m->next_seq)
            m->next_seq = seq;
    }

    const cJSON *en;
    cJSON_ArrayForEach(en, cJSON_GetObjectItemCaseSensitive(json, "entries"))
    {
        const char *id = json_str(en, "id");
        if (!id)
            continue;
        if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(en, "deleted")))
        {
            if ((uint64_t)entry_id_num(id) > m->next_entry_id)
                m->next_entry_id = (uint64_t)entry_id_num(id);
            continue;
        }
        struct edc_memo_entry *e = edc_session_memory_upsert_entry(m, id, json_str(en, "title"),
                                                                   json_str(en, "summary"), NULL,
                                                                   json_str(en, "sources"));
        if (!e)
            continue;
        edc_session_memory_note_proposer(e, json_str(en, "proposed_by"));
        if ((uint64_t)entry_id_num(id) > m->next_entry_id)
            m->next_entry_id = (uint64_t)entry_id_num(id);
        e->created_seq = (uint64_t)json_num(en, "created_seq");
        e->updated_seq = (uint64_t)json_num(en, "updated_seq");
        e->created_at = (uint64_t)json_num(en, "created_at");
        e->updated_at = (uint64_t)json_num(en, "updated_at");
        const cJSON *sup = cJSON_GetObjectItemCaseSensitive(en, "superseded");
        e->superseded = cJSON_IsTrue(sup) != 0;
    }

    return m;
}
