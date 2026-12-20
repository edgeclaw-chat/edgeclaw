#ifndef __BC_GROUP_TITLE_H__
#define __BC_GROUP_TITLE_H__

#include "sds.h"
#include <stdbool.h>

struct edc_task_group;
struct edc_toolbox_call_ctx;
struct cJSON;

/* A group title is a short display name shown in the sidebar. It is owned entirely by this
 * module: the `group_title_update` tool calls edc_group_title_set() to write it, and
 * edc_group_title_inject() makes the current title visible to the model on every request.
 * There is no background task, no sink and no history side channel -- the tool call itself
 * lands in the group's transcript as the audit trail.
 *
 * It lives on edc_task_group.title, is persisted in groups.title, and is sent in the task
 * snapshot (group "title" key). Any group may change its title at any time; a short cooldown
 * keeps a chatty model from churning it. */

/* Max characters kept from a title (single line, no control chars). */
#define EDC_GROUP_TITLE_MAX_CHARS 48

/* Minimum seconds between two accepted title changes on the same group. A title that just
 * landed is not updated again until the conversation has had time to move on. */
#define EDC_GROUP_TITLE_COOLDOWN_SECS 30

/* Sanitize a raw model answer into a display title. Trims whitespace and control characters,
 * flattens newlines to spaces, strips surrounding quotes and a leading markdown heading marker,
 * and truncates on UTF-8 code-point boundaries to EDC_GROUP_TITLE_MAX_CHARS. Returns an sds
 * (possibly empty) the caller owns. Pure -- no scheduler/session state. */
extern sds edc_group_title_sanitize(const char *raw);

/* Set |group|'s title from |raw|, sanitizing first. Returns true when a non-empty title was
 * stored. Refuses (returns false, leaving the title untouched) when: raw sanitizes to empty,
 * the group is NULL/system/archived/orphaned, the title is unchanged, or the last accepted
 * change was less than EDC_GROUP_TITLE_COOLDOWN_SECS ago. This is the single write entry point
 * shared by the tool and by tests. */
extern bool edc_group_title_set(struct edc_task_group *group, const char *raw);

/* Append one system message to |msgs] describing the group's current title so the model can
 * decide whether to rename it. Called on every normal request in edc_llm_request.c. When the
 * group is untitled it instead asks the model to name the group via group_title_update on its
 * first reply. No side effects: the message is built fresh from group->title each request, so
 * fold pruning of old history can never leave a stale title in the prompt. */
extern void edc_group_title_inject(struct edc_task_group *group, struct cJSON *msgs);

#endif
