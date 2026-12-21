#ifndef __BC_GROUP_FOLD_H__
#define __BC_GROUP_FOLD_H__

#include "sds.h"
#include <stdint.h>
#include <stdbool.h>

struct edc_scheduler;
struct edc_session;
struct edc_session_manager;
struct edc_config;
struct edc_task;
struct edc_task_group;

#define EDC_FOLD_RESERVE_TOKENS 16384
#define EDC_FOLD_KEEP_RECENT_TOKENS 20000

#define EDC_FOLD_SUMMARY_MAX_TOKENS 32768

#define EDC_FOLD_MAX_CORPUS_TOKENS (EDC_FOLD_SUMMARY_MAX_TOKENS * 4)

#define EDC_FOLD_MIN_CORPUS_TOKENS 16384

extern int64_t edc_group_fold_corpus_cap(const struct edc_task_group *group);

extern void edc_group_fold_shrink_corpus(struct edc_task_group *group);

#define EDC_FOLD_MAX_FAILURES 3

extern bool edc_group_fold_due(struct edc_task_group *group, const struct edc_config *conf);

extern bool edc_group_fold_try(struct edc_scheduler *sched, struct edc_session_manager *sessions,
                               struct edc_config *conf, struct edc_session **out_session);

#define EDC_FOLD_CUT_ACTIVE_TURN 0x7fffffffu

struct edc_fold_cut
{
    int64_t task_id;
    uint32_t turn;
    uint32_t prefix;
};

struct edc_fold_scope
{
    int64_t *task_ids;
    size_t count;
};

extern void edc_fold_scope_free(struct edc_fold_scope *scope);

extern sds edc_group_fold_build_prompt(struct edc_task_group *group, const char *focus, struct edc_fold_cut *out_cut);

extern sds edc_group_fold_scope_desc(const char *kind, int64_t session_id, int64_t group_id,
                                     const int64_t *covered, size_t covered_n, int64_t cut_task,
                                     uint32_t cut_turn, uint32_t cut_prefix);

extern struct edc_task *edc_group_fold_start(struct edc_scheduler *sched, struct edc_session *session,
                                             struct edc_task_group *group, const char *focus);

extern const char *edc_group_fold_system_prompt(void);

extern bool edc_group_fold_in_flight(struct edc_task_group *group);

extern int edc_group_fold_hold_task(struct edc_task *task);

extern bool edc_group_fold_deliver_memory(struct edc_task *task, const char *content);

extern bool edc_group_fold_is_volume_failure(int task_fail);

extern void edc_group_fold_note_failure(struct edc_task_group *group);

extern void edc_group_fold_note_progress(struct edc_task_group *group);

extern int edc_group_fold_tracked_files(const struct edc_task_group *group, sds *out_reads, sds *out_writes);

#endif
