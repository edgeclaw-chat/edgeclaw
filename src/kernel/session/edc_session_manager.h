#ifndef __BC_SESSION_MANAGER_H__
#define __BC_SESSION_MANAGER_H__

#include "sds.h"
#include <stdint.h>
#include <cJSON.h>
#include <stdbool.h>

struct edc_session;
struct edc_config;
struct edc_task;
struct edc_scheduler;
struct edc_task_index_entry;

struct edc_session_manager
{
    struct edc_session **sessions;
    int session_count;
    int active_index;

    sds sessions_dir;
    struct edc_config *config;

};

extern struct edc_session_manager *edc_session_manager_new(struct edc_config *config);
extern void edc_session_manager_free(struct edc_session_manager *sm);

extern struct edc_session *edc_session_manager_get_active(struct edc_session_manager *sm);
/* |name_or_id| accepts either the display name or the numeric id as text. */
extern struct edc_session *edc_session_manager_find(struct edc_session_manager *sm, const char *name_or_id);
extern int edc_session_manager_index_of(struct edc_session_manager *sm, const char *name_or_id);

extern struct edc_task *edc_session_manager_find_task_any(struct edc_session_manager *sm, int64_t task_id,
                                                          struct edc_session **owner_out);

typedef void (*edc_session_task_visit_fn)(void *ctx, struct edc_task *task);
extern void edc_session_manager_foreach_task(struct edc_session_manager *sm, edc_session_task_visit_fn cb, void *ctx);

extern struct edc_session *edc_session_manager_session_for_task(struct edc_session_manager *sm, int64_t task_id);

/* task_id -> session_id lookup; rebuilt by load and after any structural change. */
extern void edc_session_manager_reset_task_index(struct edc_session_manager *sm);

/* Exact-name lookup (never treats the argument as an id). Returns a session only if some session's
 * name equals `name` byte-for-byte; used to enforce unique names on create/rename. */
extern struct edc_session *edc_session_manager_find_by_name(struct edc_session_manager *sm, const char *name);

extern struct edc_session *edc_session_manager_create(struct edc_session_manager *sm, const char *name);

extern struct edc_session *edc_session_manager_create_ex(struct edc_session_manager *sm, const char *name,
                                                         const char *workdir);

extern bool edc_session_manager_switch(struct edc_session_manager *sm, const char *name_or_id);

/* v23 tab lifecycle. A closed session keeps its data in the store but is not loaded as a tab.
 * open(): if the session exists in the store (by name or numeric id) but is closed, mark it open
 * and load it into the in-memory tab strip; a no-op when it is already open. Returns the session
 * now occupying the tab, or NULL when no such session exists. close(): mark closed and drop the
 * tab (data preserved); the last open tab cannot be closed. */
extern struct edc_session *edc_session_manager_open(struct edc_session_manager *sm, const char *name_or_id);
extern bool edc_session_manager_close(struct edc_session_manager *sm, const char *name_or_id);

extern bool edc_session_manager_stop(struct edc_session_manager *sm, const char *name_or_id);

extern bool edc_session_manager_rename(struct edc_session_manager *sm, const char *name_or_id, const char *new_name);

extern sds edc_session_manager_list(struct edc_session_manager *sm);

extern void edc_session_manager_save_all(struct edc_session_manager *sm);

/* The exit path: saves only the sessions whose state was loaded this run. */
extern void edc_session_manager_save_loaded_states(struct edc_session_manager *sm, struct edc_scheduler *sched);

extern bool edc_session_manager_load(struct edc_session_manager *sm);

#endif
