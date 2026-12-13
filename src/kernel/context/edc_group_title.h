#ifndef __BC_GROUP_TITLE_H__
#define __BC_GROUP_TITLE_H__

#include "sds.h"
#include <stdbool.h>

struct edc_scheduler;
struct edc_session;
struct edc_session_manager;
struct edc_task;
struct edc_task_group;

/* A group title is a short LLM-generated display name derived once from the group's first user
 * turn. It lives on edc_task_group.title, is persisted in groups.title, and is sent in the task
 * snapshot (group "title" key). A system task with sink=GROUP_TITLE produces it; no transcript
 * message is emitted and it is never retried automatically once it has landed. */

/* Max characters kept from the model's answer (single line, no control chars). */
#define EDC_GROUP_TITLE_MAX_CHARS 48

/* Consecutive failed auto-title rounds after which this group stops being retried. */
#define EDC_GROUP_TITLE_MAX_FAILURES 3

/* Output budget for the title request. Reasoning models spend part of max_tokens on hidden
 * thinking before emitting the answer; 64 (the original value) was swallowed whole by the
 * reasoning trace, so finish_reason=length arrived with an empty answer and every title failed.
 * A title is a handful of tokens; 1024 leaves ample room for thinking without the cost of a
 * fold-summary budget. */
#define EDC_GROUP_TITLE_MAX_TOKENS 1024

/* The system prompt given to the title task: one line, plain text, no tools. */
extern const char *edc_group_title_system_prompt(void);

/* Build the one-shot user message for a title task from the leader's raw first input. The raw
 * input is a command fragment (it may start with the `+` new-group sigil and reads like an order),
 * so wrap it as quoted data under an explicit "name this request" instruction: sending it verbatim
 * as the user turn made weak instruction-followers try to CARRY OUT the request (tool calls) rather
 * than name it. Returns an sds the caller owns. */
extern sds edc_group_title_build_prompt(const char *raw_input);

/* Sanitize a raw model answer into a display title. Trims whitespace and control characters,
 * flattens newlines to spaces, strips surrounding quotes and a leading markdown heading marker,
 * and truncates on UTF-8 code-point boundaries to EDC_GROUP_TITLE_MAX_CHARS. Returns an sds
 * (possibly empty) the caller owns. Pure -- no scheduler/session state. */
extern sds edc_group_title_sanitize(const char *raw);

/* True when |group| should be auto-titled right now: a user group with no title yet, at least one
 * completed user turn, a leader whose raw input names the request, no archived/orphaned state,
 * and no system task already pending in the session. */
extern bool edc_group_title_due(struct edc_task_group *group, struct edc_session *session);

/* Start one title task for |group|. Sends the leader's raw input as a one-shot prompt, attaches it
 * to a system task (sink=GROUP_TITLE), and saves the session. Returns the task (caller does not
 * own it) or NULL when it could not be started. */
extern struct edc_task *edc_group_title_start(struct edc_scheduler *sched, struct edc_session *session,
                                              struct edc_task_group *group);

/* Scan every session and start at most one title task. Used by the post-advance hook and a slow
 * timer service so groups restored from disk also get titled. |*out_session| (optional) names the
 * session whose group was titled. */
extern bool edc_group_title_try(struct edc_scheduler *sched, struct edc_session_manager *sessions,
                                struct edc_session **out_session);

/* Land the completed title task's output on its sink_group. Called from the scheduler's settle
 * path. Returns true when a non-empty title was stored. */
extern bool edc_group_title_deliver(struct edc_task *task, const char *content);

/* Record a failed title round (empty/unsafe output, or the task ended in error/cancel). After
 * EDC_GROUP_TITLE_MAX_FAILURES the group stops being auto-titled. */
extern void edc_group_title_note_failure(struct edc_task_group *group);

#endif
