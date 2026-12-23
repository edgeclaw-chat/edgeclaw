#ifndef __BC_GROUP_TITLE_H__
#define __BC_GROUP_TITLE_H__

#include "sds.h"
#include <stdbool.h>

struct edc_task_group;
struct edc_toolbox_call_ctx;
struct cJSON;

#define EDC_GROUP_TITLE_MAX_CHARS 48

#define EDC_GROUP_TITLE_COOLDOWN_SECS 30

/* Consecutive failed one-shot title tasks after which auto-titling pauses for a group. */
#define EDC_GROUP_TITLE_MAX_FAILURES 3

/* Output budget for the title task: reasoning models spend part of max_tokens on hidden
 * thinking before emitting the one-line answer. */
#define EDC_GROUP_TITLE_MAX_TOKENS 1024

/* Periodic topic-shift reminder, paced like the todo reminder (every EDC_GROUP_TITLE_REMIND_GAP
 * normal LLM requests). */
#define EDC_GROUP_TITLE_REMIND_GAP 10

struct edc_scheduler;
struct edc_session;
struct edc_session_manager;
struct edc_task;

extern sds edc_group_title_sanitize(const char *raw);

extern bool edc_group_title_set(struct edc_task_group *group, const char *raw);

/* Deterministic first-turn naming: spawn a system task (sink=GROUP_TITLE) that turns the
 * leader's raw input into a short summary label, rather than relying on the main reply to
 * call group_title_update. */
extern const char *edc_group_title_system_prompt(void);
extern sds edc_group_title_build_prompt(const char *raw_input);
extern bool edc_group_title_due(struct edc_task_group *group, struct edc_session *session);
extern struct edc_task *edc_group_title_start(struct edc_scheduler *sched, struct edc_session *session,
                                              struct edc_task_group *group);
extern bool edc_group_title_try(struct edc_scheduler *sched, struct edc_session_manager *sessions,
                                struct edc_session **out_session);
extern bool edc_group_title_deliver(struct edc_task *task, const char *content);
extern void edc_group_title_note_failure(struct edc_task_group *group);

extern void edc_group_title_inject(struct edc_task_group *group, struct cJSON *msgs);

/* Returns true once every EDC_GROUP_TITLE_REMIND_GAP requests for a titled group; the caller
 * then injects a static topic-shift reminder (like the todo reminder). */
extern bool edc_group_title_remind_due(struct edc_task_group *group);
extern struct cJSON *edc_group_title_make_reminder(struct edc_task_group *group);

/* The current topic is baked into the group-memory body as a marked section, so it rides the
 * stable (fold-time) cache prefix instead of the per-request title hint. section() renders it,
 * strip_section() removes any prior copy (idempotent refresh), and bake_into_memory() writes the
 * current title into the group's persisted memory body. Rename does NOT call bake -- the tool
 * call's own result carries the new title in history; bake runs on first title and on fold. */
extern sds edc_group_title_section(const char *title);
extern sds edc_group_title_strip_section(const char *body);
extern bool edc_group_title_bake_into_memory(struct edc_task_group *group);

#endif
