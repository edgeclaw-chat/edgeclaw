#ifndef __BC_TASK_GROUP_H__
#define __BC_TASK_GROUP_H__

#include "edc_fold_files.h"
#include "edc_task.h"
#include "sds.h"
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

struct edc_session;

/* USER groups hold user tasks (default); SYSTEM groups hold system tasks (fold) and render as a
 * separate sidebar block. The kind is readable by the display layer only: system tasks still show
 * up in `/task list` and in snapshots, so no consumer may skip a group on this basis. */
typedef enum
{
    EDC_GROUP_KIND_USER,
    EDC_GROUP_KIND_SYSTEM,
} edc_group_kind;

extern const char *edc_task_group_kind_name(edc_group_kind kind);
extern edc_group_kind edc_task_group_classify_kind(const char *name);
extern bool edc_task_group_is_system(const struct edc_task_group *group);

struct edc_task_group
{
    int64_t group_id;      /* PGID = the leader's task_id */
    struct edc_task *leader;
    struct edc_task *members; /* all tasks in the group, including the leader */
    int member_count;
    struct edc_session *session; /* owner, bound by edc_session_add_group */

    edc_group_kind kind; /* display layer only */

    bool is_orphaned; /* set once the leader exits */

    /* A short LLM-generated display name, derived once from the group's first user turn and
     * persisted (groups.title). '' means "no title yet" (the sidebar falls back to the id). Only
     * user groups get one; system/fold groups are never titled. */
    sds title;
    /* Consecutive failed title rounds. Auto-titling pauses after EDC_GROUP_TITLE_MAX_FAILURES so a
     * group the model cannot name cannot spawn a system task forever. In-memory only. */
    int title_failures;

    /* Retirement (a user decision, independent of is_orphaned and of the system kind). An archived
     * group STAYS in session->groups with all its tasks and edges -- only display and placement
     * treat it differently. Both fields are set together by edc_task_group_set_archived. */
    bool is_archived;
    uint64_t archived_at; /* epoch seconds, 0 while active; persisted (groups.archived_at) */

    struct edc_history_slot *history;
    int history_count;
    int history_cap;
    char role_buf[32];

    cJSON *tools_decl;
    uint32_t toolset_epoch;

    cJSON *tool_deltas;

    int64_t memory_tokens;
    struct edc_fold_files *fold_files;

    uint64_t memory_created_at;
    uint64_t memory_updated_at;
    uint64_t memory_covers_to;

    uint32_t fold_epoch;

    int64_t fold_corpus_budget;

    int fold_failures;

    bool fold_held;

    int memo_extract_failures;

    int64_t extract_summary_budget;

    int busy_members;
    time_t idle_since;

    struct edc_task_group *prev, *next;
};

extern struct edc_task_group *edc_task_group_new(struct edc_task *leader);
extern void edc_task_group_free(struct edc_task_group *group);

extern void edc_task_group_add_task(struct edc_task_group *group, struct edc_task *task);
extern void edc_task_group_remove_task(struct edc_task_group *group, struct edc_task *task);
extern struct edc_task *edc_task_group_find_task(struct edc_task_group *group, int64_t task_id);

extern void edc_task_group_refresh_busy(struct edc_task_group *group, time_t now);

extern void edc_task_group_set_archived(struct edc_task_group *group, bool archived);
static inline bool edc_task_group_is_archived(const struct edc_task_group *group)
{
    return group && group->is_archived;
}

/* The group's display title (never NULL: "" until one is generated). set_title copies, and
 * ignores an empty/whitespace-only value so a failed title round cannot erase a good one. */
extern const char *edc_task_group_get_title(const struct edc_task_group *group);
extern bool edc_task_group_set_title(struct edc_task_group *group, const char *title);

static inline bool edc_task_group_accepts_work(const struct edc_task_group *g)
{
    return g && !g->is_orphaned && !g->is_archived && g->member_count > 0 && !edc_task_group_is_system(g);
}

extern sds edc_task_group_unavailable_reason(const struct edc_task_group *g, const char *flag);

struct edc_history_slot
{
    sds msg_id;
    cJSON *owned;
    int64_t tokens;
};

extern void edc_task_group_history_add_owned(struct edc_task_group *group, cJSON *msg);
extern void edc_task_group_history_add_turn(struct edc_task_group *group, struct edc_turn *turn);

extern void edc_task_group_history_reset(struct edc_task_group *group);

/* History entries may be OWNED (a message the group allocated) or borrowed from the store; the
 * _owned_at accessor returns the owned object only, for callers that must not free a borrowed one. */
extern cJSON *edc_task_group_history_owned_at(struct edc_task_group *group, int i);

extern int edc_task_group_history_count(struct edc_task_group *group);
extern cJSON *edc_task_group_history_at(struct edc_task_group *group, int i);
extern cJSON *edc_task_group_history_msgs(struct edc_task_group *group, int from, int to);
extern int64_t edc_task_group_history_tokens(struct edc_task_group *group, int from, int to);

extern const char *edc_task_group_history_role(struct edc_task_group *group, int i);

/* Rebuilds history[0] (the system prompt) after a load: that slot is not persisted. */
extern void edc_task_group_rebuild_history(struct edc_task_group *group);

extern struct edc_task **edc_task_group_content_order(struct edc_task_group *group, size_t *n);

extern void edc_task_group_set_leader(struct edc_task_group *group, struct edc_task *new_leader);
extern void edc_task_group_mark_orphaned(struct edc_task_group *group);

extern void edc_task_group_finish_signal(struct edc_task_group *group);

extern bool edc_task_group_is_foreground_capable(struct edc_task_group *group);
extern const char *edc_task_group_status_label(struct edc_task_group *group);

extern size_t edc_task_group_count_foldable(struct edc_task_group *group);
extern size_t edc_task_group_unfolded_msg_count(struct edc_task_group *group);

#endif
