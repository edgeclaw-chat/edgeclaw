#include "edc_session_store.h"
#include "edc_scheduler.h"
#include "edc_session.h"
#include "edc_session_manager.h"
#include "edc_task.h"
#include "log.h"
#include "sds.h"
#include "utlist_fix.h"
#include <stdlib.h>
#include <string.h>

struct edc_task *edc_session_store_resolve_task(struct edc_session_manager *sm, struct edc_scheduler *sched,
                                                int64_t task_id, struct edc_session **owner_out)
{
    if (owner_out)
        *owner_out = NULL;
    if (!sm || !task_id)
        return NULL;

    struct edc_session *owner = NULL;
    struct edc_task *t = edc_session_manager_find_task_any(sm, task_id, &owner);
    if (t)
    {
        if (owner_out)
            *owner_out = owner;
        return t;
    }

    struct edc_session *s = edc_session_manager_session_for_task(sm, task_id);
    if (!s)
        return NULL;
    if (!s->state_loaded)
    {
        edc_session_store_load_session(sm, sched, s);
    }

    t = edc_session_manager_find_task_any(sm, task_id, &owner);
    if (owner_out)
        *owner_out = owner;
    return t;
}

static void apply_dep_flags(struct edc_task *target, struct edc_task *source, bool completed,
                                      bool cancelled, bool injected)
{
    if (completed)
        edc_task_on_dep_completed(target, source);
    if (cancelled)
        edc_task_on_dep_cancelled(target, source);
    if (injected)
    {
        struct edc_task_dep *dep;
        LL_FOREACH(target->deps, dep)
        {
            if (dep->source == source)
            {
                dep->injected = true;
                break;
            }
        }
    }
}

static void free_pending_dep(struct edc_pending_dep *pd)
{
    free(pd);
}

bool edc_session_store_load_session(struct edc_session_manager *sm, struct edc_scheduler *sched,
                                    struct edc_session *session)
{
    if (!session)
        return false;
    bool ok = edc_session_load_state(session, sched);
    session->state_loaded = true;
    if (!sched || !sched->reconciling)
        edc_session_store_reconcile_pending_deps(sm, sched);
    return ok;
}

void edc_session_store_reconcile_pending_deps(struct edc_session_manager *sm, struct edc_scheduler *sched)
{
    if (!sm || !sched)
        return;
    if (sched->reconciling)
        return;
    sched->reconciling = true;

    bool progress = true;
    while (progress)
    {
        progress = false;
        struct edc_pending_dep **link = &sched->pending_deps;
        while (*link)
        {
            struct edc_pending_dep *pd = *link;

            struct edc_task *target = edc_session_manager_find_task_any(sm, pd->target_task_id, NULL);
            if (!target)
            {
                *link = pd->next;
                free_pending_dep(pd);
                progress = true;
                continue;
            }

            struct edc_task *source = edc_session_store_resolve_task(sm, sched, pd->source_task_id, NULL);
            if (source)
            {
                if (edc_task_add_dependency(target, source, pd->type))
                    apply_dep_flags(target, source, pd->completed, pd->cancelled, pd->injected);
                *link = pd->next;
                free_pending_dep(pd);
                progress = true;
                continue;
            }

            if (pd->completed || pd->cancelled)
            {
                *link = pd->next;
                free_pending_dep(pd);
                progress = true;
                continue;
            }

            link = &pd->next;
        }
    }

    for (struct edc_pending_dep *pd = sched->pending_deps; pd; pd = pd->next)
        log_warn("cross-session dep unresolved: task `%s` waits on `%s` (owner session not found)", edc_id_str(pd->target_task_id),
                 edc_id_str(pd->source_task_id));

    sched->reconciling = false;
}

struct edc_session *edc_session_store_resolve_session(struct edc_session_manager *sm, const char *session_id)
{
    if (!sm)
        return NULL;
    if (session_id && *session_id)
        return edc_session_manager_find(sm, session_id);
    return edc_session_manager_get_active(sm);
}

void edc_session_store_save_all_sessions_state(struct edc_session_manager *sm, struct edc_scheduler *sched)
{
    if (!sm || !sched)
        return;
    edc_session_manager_save_all(sm);
    edc_session_manager_save_loaded_states(sm, sched);
}

void edc_session_store_save_session_state_tagged(struct edc_session_manager *sm,
                                                 struct edc_scheduler *sched,
                                                 struct edc_session *session, const char *tag)
{
    if (!sm || !sched)
        return;

    edc_session_manager_save_all(sm);

    struct edc_session *target = session ? session : edc_session_manager_get_active(sm);
    if (target)
        edc_session_save_state_tagged(target, sched, tag);
}

void edc_session_store_save_session_state(struct edc_session_manager *sm, struct edc_scheduler *sched,
                                          struct edc_session *session)
{
    edc_session_store_save_session_state_tagged(sm, sched, session, "store:direct");
}

void edc_session_store_stop_all_turns(struct edc_session_manager *sm, struct edc_scheduler *sched)
{
    if (!sched)
        return;
    struct edc_session *active = edc_session_manager_get_active(sm);
    edc_scheduler_send_signal_to_all(sched, active, TASK_SIGTERM);
    edc_session_store_save_session_state_tagged(sm, sched, active, "session:stop");
}

static void drop_in_flight_request(void *ctx, struct edc_task *task)
{
    (void)ctx;
    if (!task)
        return;
    task->current_request_id = NULL;
    task->cancelled_request = 1;
}

void edc_session_store_drop_in_flight_requests(struct edc_session_manager *sm, struct edc_scheduler *sched)
{
    (void)sched;
    if (!sm)
        return;
    edc_session_manager_foreach_task(sm, drop_in_flight_request, NULL);
}

bool edc_session_has_live_work(struct edc_session *session)
{
    if (!session)
        return false;
    struct edc_task_group *g;
    DL_FOREACH(session->groups, g)
    {
        struct edc_task *t;
        LL_FOREACH2(g->members, t, group_next)
        {
            if (edc_task_is_alive(t))
                return true;
        }
    }
    return false;
}

struct dep_scan_ctx
{
    struct edc_session *victim;
    bool referenced;
};

static void dep_scan_cb(void *ctx, struct edc_task *task)
{
    struct dep_scan_ctx *c = ctx;
    if (!c || c->referenced || !task)
        return;
    struct edc_task_group *g = task->group;
    if (g && g->session == c->victim)
        return;

    struct edc_task_dep *dep;
    LL_FOREACH(task->deps, dep)
    {
        if (dep->source && dep->source->group && dep->source->group->session == c->victim)
        {
            c->referenced = true;
            return;
        }
    }
}

static bool session_referenced_elsewhere(struct edc_session_manager *sm, struct edc_session *victim)
{
    struct dep_scan_ctx c = {victim, false};
    edc_session_manager_foreach_task(sm, dep_scan_cb, &c);
    return c.referenced;
}

bool edc_session_unload(struct edc_session_manager *sm, struct edc_scheduler *sched,
                        struct edc_session *session)
{
    if (!sm || !session)
        return false;

    if (edc_session_manager_get_active(sm) == session)
        return false;

    if (!session->state_loaded)
        return false;

    if (session->state_quarantined)
        return false;

    if (edc_session_has_live_work(session))
        return false;

    if (session_referenced_elsewhere(sm, session))
    {
        log_info("session_unload: %s stays resident (another session depends on its tasks)",
                 edc_id_str(session->session_id));
        return false;
    }

    edc_session_store_save_session_state_tagged(sm, sched, session, "unload");

    edc_session_reset(session);

    session->state_loaded = false;

    log_info("session_unload: %s released (its state is in the database)", edc_id_str(session->session_id));
    return true;
}

int edc_session_manager_loaded_count(struct edc_session_manager *sm)
{
    if (!sm)
        return 0;
    int n = 0;
    for (int i = 0; i < sm->session_count; i++)
        if (sm->sessions[i] && sm->sessions[i]->state_loaded)
            n++;
    return n;
}

int edc_session_manager_evict_idle(struct edc_session_manager *sm, struct edc_scheduler *sched,
                                   int max_loaded)
{
    if (!sm)
        return 0;
    if (max_loaded <= 0)
        max_loaded = EDC_SESSION_MAX_LOADED;

    int evicted = 0;
    while (edc_session_manager_loaded_count(sm) > max_loaded)
    {
        struct edc_session *victim = NULL;
        struct edc_session *active = edc_session_manager_get_active(sm);
        for (int i = 0; i < sm->session_count; i++)
        {
            struct edc_session *s = sm->sessions[i];
            if (!s || !s->state_loaded || s == active)
                continue;
            if (s->state_quarantined || edc_session_has_live_work(s))
                continue;
            if (session_referenced_elsewhere(sm, s))
                continue;
            if (!victim || s->last_active < victim->last_active)
                victim = s;
        }
        if (!victim)
            break;

        if (!edc_session_unload(sm, sched, victim))
            break;
        evicted++;
    }
    return evicted;
}
