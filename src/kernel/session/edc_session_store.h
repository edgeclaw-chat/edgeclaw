#ifndef __EDC_SESSION_STORE_H__
#define __EDC_SESSION_STORE_H__

#include <stdbool.h>
#include <stdint.h>

struct edc_scheduler;
struct edc_session;
struct edc_session_manager;
struct edc_task;

extern struct edc_task *edc_session_store_resolve_task(struct edc_session_manager *sm, struct edc_scheduler *sched,
                                                       int64_t task_id, struct edc_session **owner_out);

extern bool edc_session_store_load_session(struct edc_session_manager *sm, struct edc_scheduler *sched,
                                           struct edc_session *session);

extern void edc_session_store_reconcile_pending_deps(struct edc_session_manager *sm, struct edc_scheduler *sched);

extern struct edc_session *edc_session_store_resolve_session(struct edc_session_manager *sm, const char *session_id);

extern void edc_session_store_save_all_sessions_state(struct edc_session_manager *sm, struct edc_scheduler *sched);

extern void edc_session_store_save_session_state(struct edc_session_manager *sm, struct edc_scheduler *sched,
                                                struct edc_session *session);

extern void edc_session_store_save_session_state_tagged(struct edc_session_manager *sm,
                                                       struct edc_scheduler *sched,
                                                       struct edc_session *session,
                                                       const char *tag);

#define EDC_SESSION_MAX_LOADED 4

bool edc_session_unload(struct edc_session_manager *sm, struct edc_scheduler *sched,
                        struct edc_session *session);

bool edc_session_has_live_work(struct edc_session *session);

int edc_session_manager_evict_idle(struct edc_session_manager *sm, struct edc_scheduler *sched,
                                   int max_loaded);

int edc_session_manager_loaded_count(struct edc_session_manager *sm);

extern void edc_session_store_stop_all_turns(struct edc_session_manager *sm, struct edc_scheduler *sched);

extern void edc_session_store_drop_in_flight_requests(struct edc_session_manager *sm, struct edc_scheduler *sched);

#endif
