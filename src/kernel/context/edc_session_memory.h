#ifndef __BC_SESSION_MEMORY_H__
#define __BC_SESSION_MEMORY_H__

#include <cJSON.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "sds.h"

struct edc_scheduler;
struct edc_session;
struct edc_session_manager;
struct edc_config;
struct edc_task;
struct edc_task_group;
struct edc_fold_scope;

enum edc_memo_event_kind
{
    EDC_MEMO_CREATED,
    EDC_MEMO_UPDATED,
    EDC_MEMO_SUPERSEDED,
    EDC_MEMO_DELETED,
};

#define EDC_MEMO_F_TITLE (1u << 0)
#define EDC_MEMO_F_SUMMARY (1u << 1)
#define EDC_MEMO_F_DETAIL (1u << 2)
#define EDC_MEMO_F_RETIRED (1u << 3)

struct edc_memo_event
{
    uint64_t seq;
    uint64_t ts;
    char *entry_id;
    enum edc_memo_event_kind kind;
    char *title;
    char *summary;
    uint32_t changed;
};

struct edc_memo_entry
{
    char *id;
    char *title;
    char *summary;
    char *sources;
    char *proposed_by;
    uint64_t created_seq;
    uint64_t updated_seq;
    uint64_t created_at;
    uint64_t updated_at;
    uint64_t get_count;
    uint64_t search_count;
    bool superseded;
};

struct edc_session_memory
{
    int64_t session_id;
    struct edc_memo_event *events;
    size_t event_count, event_cap;

    struct edc_memo_entry *entries;
    size_t entry_count, entry_cap;

    uint64_t next_seq;
    uint64_t next_entry_id;
    uint64_t pruned_before;
    int fail_count;
    size_t compact_at_entries;
};

extern const char *edc_memo_event_kind_name(enum edc_memo_event_kind kind);
extern enum edc_memo_event_kind edc_memo_event_classify_kind(const char *name);

#define EDC_SESSION_MEMORY_MAX_TOKENS 32768
#define EDC_SESSION_MEMORY_MAX_ENTRIES 200

#define EDC_SESSION_MEMORY_TRIM_EVENTS 512
#define EDC_SESSION_MEMORY_KEEP_EVENTS 256

#define EDC_SESSION_MEMORY_COMPACT_ENTRIES EDC_SESSION_MEMORY_MAX_ENTRIES

#define EDC_SESSION_MEMORY_COMPACT_TARGET 100

extern struct edc_session_memory *edc_session_memory_new(void);
extern void edc_session_memory_free(struct edc_session_memory *m);

extern struct edc_memo_event *edc_session_memory_restore_event(struct edc_session_memory *m, uint64_t seq, uint64_t ts,
                                                              const char *entry_id, const char *kind_name,
                                                              const char *title, const char *summary,
                                                              uint32_t changed);
extern struct edc_memo_entry *edc_session_memory_restore_entry(struct edc_session_memory *m, const char *id,
                                                              const char *title, const char *summary,
                                                              const char *sources,
                                                              const char *proposed_by, uint64_t created_seq,
                                                              uint64_t updated_seq, uint64_t created_at,
                                                              uint64_t updated_at, uint64_t get_count,
                                                              uint64_t search_count, bool superseded);

extern uint64_t edc_session_memory_add_event(struct edc_session_memory *m, const char *entry_id,
                                             enum edc_memo_event_kind kind, const char *title, const char *summary);

extern struct edc_memo_entry *edc_session_memory_entry(struct edc_session_memory *m, const char *id);
extern struct edc_memo_entry *edc_session_memory_upsert_entry(struct edc_session_memory *m, const char *id,
                                                              const char *title, const char *summary,
                                                              const char *detail, const char *sources);

extern void edc_session_memory_note_proposer(struct edc_memo_entry *entry, const char *task_id);
extern bool edc_session_memory_note_get(struct edc_session_memory *m, const char *id);
extern bool edc_session_memory_note_search(struct edc_session_memory *m, const char *id);

extern sds edc_session_memory_index_lines(const struct edc_session_memory *m, size_t offset, size_t n,
                                          size_t *out_total);

extern sds edc_session_memory_search_lines(const struct edc_session_memory *m, const char *query, size_t cap,
                                           size_t *out_hits);

extern sds edc_session_memory_search_regex_lines(const struct edc_session_memory *m, const char *pattern, size_t cap,
                                                 size_t *out_hits, int *out_regerror,
                                                 char ***out_ids );

#define EDC_SESSION_MEMORY_CATALOGUE_TOKENS 2000
extern sds edc_session_memory_catalogue(const struct edc_session_memory *m, size_t token_budget);

extern sds edc_session_memory_notice(const struct edc_session_memory *m, uint64_t seen, size_t cap,
                                     uint64_t *out_max_injected);

extern sds edc_session_memory_get_detail(const struct edc_session_memory *m, const char *id);

extern size_t edc_session_memory_uncovered_facts(const char *summary, const char *detail, sds *out_report);

extern sds edc_session_memory_create_entry(struct edc_session_memory *m, const char *title, const char *summary,
                                           const char *detail, const char *proposed_by);

extern void edc_session_memory_adopt_task(struct edc_session *session, struct edc_task *task);

extern const char *edc_session_memory_system_prompt(void);

extern const char *edc_session_memory_compact_prompt(void);

extern struct edc_task *edc_session_memory_start(struct edc_scheduler *sched, struct edc_session *session,
                                                 struct edc_task_group *folded_group, struct edc_task *fold_task,
                                                 const struct edc_fold_scope *scope);

enum edc_memo_write_result
{
    EDC_MEMO_WRITE_OK = 0,
    EDC_MEMO_WRITE_NOT_FOUND,
    EDC_MEMO_WRITE_CONFLICT,
};

extern enum edc_memo_write_result edc_session_memory_update(struct edc_session_memory *m, const char *id,
                                                            const char *title, const char *summary, const char *detail,
                                                            uint64_t expected_rev, uint64_t *out_rev);

extern bool edc_session_memory_supersede(struct edc_session_memory *m, const char *const *ids, size_t n,
                                         const uint64_t *expected_revs, const char **out_conflict);

extern bool edc_session_memory_delete(struct edc_session_memory *m, const char *const *ids, size_t n,
                                      const uint64_t *expected_revs, const char **out_conflict);

extern size_t edc_session_memory_trim_events(struct edc_session_memory *m);

extern bool edc_session_memory_compact_due(struct edc_session *session);

extern int edc_session_memory_hold_task(struct edc_task *task);

extern struct edc_task *edc_session_memory_start_compact(struct edc_scheduler *sched, struct edc_session *session);

extern struct edc_task *edc_session_memory_start_manual(struct edc_scheduler *sched, struct edc_session *session,
                                                        const char *focus);

#define EDC_MEMO_EXTRACT_IDLE_SECS 1800
#define EDC_MEMO_EXTRACT_MAX_FAILURES 3

extern const char *edc_session_memory_extract_prompt(void);
extern const char *edc_session_memory_extract_summary_prompt(void);

extern int64_t edc_group_extract_corpus_cap(const struct edc_task_group *group);
extern void edc_group_extract_shrink_budget(struct edc_task_group *group);
extern void edc_group_extract_reset_budget(struct edc_task_group *group);

extern size_t edc_task_group_extractable_msg_count(struct edc_task_group *group);

extern bool edc_session_memory_extract_due(struct edc_task_group *group, const struct edc_config *conf, time_t now);

extern bool edc_session_memory_extract_try(struct edc_scheduler *sched, struct edc_session_manager *sessions,
                                           struct edc_config *conf, struct edc_session **out_session);

extern bool edc_session_memory_extract_land(struct edc_task *task);

extern void edc_session_memory_extract_note_failure(struct edc_task_group *group);
extern void edc_session_memory_extract_note_progress(struct edc_task_group *group);

extern sds edc_session_memory_show_text(const struct edc_session_memory *m, const char *id);

extern sds edc_session_memory_search_text(const struct edc_session_memory *m, const char *query);

extern cJSON *edc_session_memory_to_json(const struct edc_session_memory *m);
extern struct edc_session_memory *edc_session_memory_from_json(const cJSON *json);

#endif
