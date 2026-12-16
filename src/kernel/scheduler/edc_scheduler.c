#include "edc_scheduler.h"
#include "edc_state_store.h"
#include "edc_chat_bubble_line.h"
#include "edc_cmd_parse.h"
#include "edc_datetime_utils.h"
#include "edc_compat.h"
#include "edc_config.h"
#include "edc_context.h"
#include "edc_file_utils.h"
#include "edc_group_fold.h"
#include "edc_group_title.h"
#include "edc_session.h"
#include "edc_session_memory.h"
#include "edc_session_manager.h"
#include "edc_session_store.h"
#include "edc_service.h"
#include "edc_turn.h"
#include "log.h"
#include "uthash.h"
#include "utlist_fix.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

struct edc_sched_task_entry
{
    void *request_id;
    struct edc_task *task;
    UT_hash_handle hh;
};

void edc_scheduler_actor_handler(edc_actor_t *actor, edc_actor_msg_t *msg);
static void sched_save_session(struct edc_scheduler *sched, struct edc_session *s, const char *tag);
static void sched_save_progress(struct edc_scheduler *sched, struct edc_task *task, const char *tag);
static struct edc_task *sched_restart_failed_fold(struct edc_scheduler *sched, struct edc_session *session,
                                                  struct edc_task_group *group, const char *tag);
static void sched_handle_pull_snapshot(struct edc_scheduler *sched, const char *session_id);
static void sched_handle_pull_message_payload(struct edc_scheduler *sched, const char *mid);
static void sched_handle_task_snapshot(struct edc_scheduler *sched, struct edc_session *session, const char *reason);
static void sched_trace_notify(const char *reason, const char *session_id);
static const struct edc_executor_ops sched_executor_ops;

/* Whether a member still holds the front, i.e. whether a task joining behind it must wait. Only
 * work that can actually run counts: a task with no input at all is never runnable, so it must
 * not block the ones behind it forever. */
static bool sched_task_holds_front(const struct edc_task *task)
{
    return task && !edc_task_is_finished(task) && (task->active_turn || edc_task_is_running(task));
}

/* Queue |task| behind the group's unfinished member. The edge is a BARRIER, not a SEQUENCE:
 * order only, so a dead predecessor releases the queue instead of cancelling it. One at a time
 * even for a background group; `&` / `--bg` skips this. Returns true when an edge was added. */
static bool sched_chain_behind_unfinished(struct edc_task *task)
{
    struct edc_task *prev = NULL;
    struct edc_task *m;

    if (!task || !task->group || edc_task_group_is_system(task->group))
        return false;

    LL_FOREACH2(task->group->members, m, group_next)
    {
        if (m != task && sched_task_holds_front(m))
            prev = m;
    }
    if (!prev)
        return false;

    if (edc_task_depends_on(task, prev))
        return true;

    return edc_task_add_dependency(task, prev, TASK_DEP_BARRIER);
}

static struct edc_task_group *sched_foreground(struct edc_session *session)
{
    return session ? session->foreground_group : NULL;
}

/* Inbound session label -> session object; NULL makes the caller reject the input. */
static struct edc_session *sched_resolve_session(struct edc_scheduler *sched, const char *session_id)
{
    if (!sched || !sched->sessions)
        return NULL;
    return edc_session_store_resolve_session(sched->sessions, session_id);
}

/* "Some tree changed": which sessions changed, deduped by pointer, flushed at message end. */
static void sched_mark_dirty(struct edc_scheduler *sched, struct edc_session *session, const char *reason)
{
    if (!sched || !session)
        return;
    for (size_t i = 0; i < sched->dirty_count; i++)
    {
        if (sched->dirty[i].session == session)
            return;
    }
    if (sched->dirty_count == sched->dirty_cap)
    {
        size_t cap = sched->dirty_cap ? sched->dirty_cap * 2 : 4;
        struct edc_sched_dirty *grown = realloc(sched->dirty, cap * sizeof(*grown));
        if (!grown)
            return;
        sched->dirty = grown;
        sched->dirty_cap = cap;
    }
    sched->dirty[sched->dirty_count].session = session;
    sched->dirty[sched->dirty_count].reason = reason;
    sched->dirty_count++;
}

/* Settle this message's consequences: notify each dirty session, then clear. */
static void sched_drain_dirty(struct edc_scheduler *sched)
{
    if (!sched || sched->dirty_count == 0)
        return;
    for (size_t i = 0; i < sched->dirty_count; i++)
    {
        struct edc_session *session = sched->dirty[i].session;
        const char *reason = sched->dirty[i].reason;
        const char *sid = (session && session->session_id > 0) ? edc_id_str(session->session_id) : NULL;
        sched_trace_notify(reason, sid);
        if (sched->snapshot_changed && sid)
            sched->snapshot_changed(sched, sid, reason);
    }
    sched->dirty_count = 0;
}

struct edc_scheduler *edc_scheduler_new(struct edc_config *config)
{
    struct edc_scheduler *sched = g_new0(struct edc_scheduler, 1);
    sched->config = config;
    sched->task_hash = NULL;

    edc_executor_init(&sched->executor, &sched_executor_ops, sched, config);

    sched->self = edc_actor_new("edc_scheduler", edc_scheduler_actor_handler, sched);

    return sched;
}

/* Safe here: `sched` is fully constructed, and the load callbacks it triggers (observe_task_id /
 * add_pending_dep) target this same object. */
bool edc_scheduler_open(struct edc_scheduler *sched)
{
    if (!sched || sched->sessions)
        return false;

    struct edc_session_manager *sm = edc_session_manager_new(sched->config);
    if (!sm)
    {
        log_error("scheduler open: failed to create the session manager");
        return false;
    }
    sched->sessions = sm;
    sched->sessions_owned = true;
    sched->sessions_closed = false;

    struct edc_session *active = edc_session_manager_get_active(sm);
    if (active)
        edc_session_store_load_session(sm, sched, active);
    return true;
}

#define EDC_MEMO_EXTRACT_SCAN_MS (60 * 1000)
#define EDC_GROUP_TITLE_SCAN_MS (15 * 1000)
#define EDC_TASK_REAP_SCAN_MS (60 * 1000)

/* ── Terminal system-task reaper ──────────────────────────────────────────────
 *
 * System tasks are PERSISTENT (they must survive a restart), so they stay in the system
 * group's member list forever. Every flush marks them seen, which means delete_stale can
 * never collect them: without a reaper the group grows without bound (one row per fold /
 * extract / curate / title round, plus its turns and messages).
 *
 * The reaper keeps a bounded sample for troubleshooting and drops the rest. Two buckets so a
 * burst of routine completions cannot squeeze out the (more useful) error samples:
 *   - normal terminal: COMPLETED / CANCELLED
 *   - sticky terminal:  ERROR / INTERRUPTED  (kept just as long, in their own right)
 * Each bucket keeps its newest EDC_TASK_REAP_KEEP by task_id (AUTOINCREMENT = age order).
 *
 * A finished task is only eligible when ALL of its dependents are finished too. Cutting a
 * JOIN source out from under a live curate, or a FOLD_HOLD source out from under a waiting
 * task, would either orphan the consumer or silently release a barrier -- so those stay put
 * until their consumers settle. The consumer will be reaped on a later pass once it is also
 * terminal, and then the source becomes eligible.
 */

/* A task is "normal" terminal if it ended without an error signal, "sticky" otherwise. */
static bool task_reap_is_sticky(const struct edc_task *t)
{
    return edc_task_has_failed(t) || edc_task_is_interrupted(t);
}

static bool task_reap_dependents_settled(const struct edc_task *t)
{
    struct edc_task_dep *d;
    LL_FOREACH(t->dependents, d)
    {
        if (d->source == t && d->target && !edc_task_is_finished(d->target))
            return false;
    }
    return true;
}

static int cmp_task_by_id(const void *a, const void *b)
{
    const struct edc_task *ta = *(const struct edc_task *const *)a;
    const struct edc_task *tb = *(const struct edc_task *const *)b;
    if (ta->task_id < tb->task_id)
        return -1;
    if (ta->task_id > tb->task_id)
        return 1;
    return 0;
}

/* Reap one system group: collect eligible terminal tasks per bucket, keep the newest K of
 * each, remove + free the rest. Returns how many were reaped. */
static int reap_system_group(struct edc_task_group *group)
{
    if (!group || !edc_task_group_is_system(group))
        return 0;

    struct edc_task **normal = NULL, **sticky = NULL;
    size_t n_normal = 0, c_normal = 0, n_sticky = 0, c_sticky = 0;
    struct edc_task *t;

    LL_FOREACH2(group->members, t, group_next)
    {
        if (!edc_task_is_finished(t) || t == group->leader || !task_reap_dependents_settled(t))
            continue;
        struct edc_task ***arr = task_reap_is_sticky(t) ? &sticky : &normal;
        size_t *n = task_reap_is_sticky(t) ? &n_sticky : &n_normal;
        size_t *cap = task_reap_is_sticky(t) ? &c_sticky : &c_normal;
        if (*n == *cap)
        {
            size_t next = *cap ? *cap * 2 : 16;
            struct edc_task **grown = realloc(*arr, next * sizeof(**arr));
            if (!grown)
                continue; /* OOM: skip this candidate, keep the data intact */
            *arr = grown;
            *cap = next;
        }
        (*arr)[(*n)++] = t;
    }

    int reaped = 0;
    struct edc_task **buckets[2] = {normal, sticky};
    size_t counts[2] = {n_normal, n_sticky};
    for (int b = 0; b < 2; b++)
    {
        struct edc_task **arr = buckets[b];
        size_t n = counts[b];
        if (!arr || n <= (size_t)EDC_TASK_REAP_KEEP)
        {
            free(arr);
            continue;
        }
        qsort(arr, n, sizeof(*arr), cmp_task_by_id);
        /* Newest K are kept; everything older is reaped. Remove from the group first so the
         * member walk that follows never sees a freed node. */
        size_t keep_from = n - (size_t)EDC_TASK_REAP_KEEP;
        for (size_t i = 0; i < keep_from; i++)
        {
            struct edc_task *victim = arr[i];
            edc_task_group_remove_task(group, victim);
            edc_task_free(victim);
            reaped++;
        }
        free(arr);
    }
    return reaped;
}

int edc_scheduler_reap_system_tasks(struct edc_scheduler *sched)
{
    if (!sched || !sched->sessions || (sched->config && !sched->config->task_reaper))
        return 0;

    int reaped = 0;
    for (int i = 0; i < sched->sessions->session_count; i++)
    {
        struct edc_session *s = sched->sessions->sessions[i];
        if (!s)
            continue;
        struct edc_task_group *sys = edc_session_find_system_group(s);
        if (!sys)
            continue;
        int n = reap_system_group(sys);
        if (n > 0)
        {
            reaped += n;
            /* Flush this session now: its removed tasks must stop being mark_seen so the
             * next delete_stale collects their rows (and cascades turns/messages). */
            sched_save_session(sched, s, "sm:reap");
        }
    }

    if (reaped > 0)
        log_info("system task reaper: dropped %d finished task(s)", reaped);
    return reaped;
}

/* Built-in service: periodically reap terminal system tasks. Cheap no-op on a quiet system
 * group, so a 60s interval is just one scan. */
static void sched_service_task_reaper(struct edc_service *svc, void *ud)
{
    (void)svc;
    edc_scheduler_reap_system_tasks((struct edc_scheduler *)ud);
}

/* Built-in service: start one extraction round on an idle group with unfolded history. It only
 * "knocks" -- edc_session_memory_extract_try decides (idle, nothing in flight, no fold due) and
 * is a cheap no-op otherwise, so a short interval costs one function call. */
static void sched_service_extract_scan(struct edc_service *svc, void *ud)
{
    (void)svc;
    struct edc_scheduler *sched = ud;
    if (!sched || !sched->sessions)
        return;
    struct edc_session *got = NULL;
    if (edc_session_memory_extract_try(sched, sched->sessions, sched->config, &got) && got)
        sched_save_session(sched, got, "sm:extract-done");
}

/* Built-in service: name any user group whose first turn has finished but which has no title yet.
 * edc_group_title_try is a cheap no-op once every group is named or a system task is running, so
 * the interval only costs one scan. */
static void sched_service_title_scan(struct edc_service *svc, void *ud)
{
    (void)svc;
    struct edc_scheduler *sched = ud;
    if (!sched || !sched->sessions)
        return;
    struct edc_session *got = NULL;
    if (edc_group_title_try(sched, sched->sessions, &got) && got)
        sched_save_session(sched, got, "title:start");
}

void edc_scheduler_services_start(struct edc_scheduler *sched)
{
    if (!sched)
        return;
    edc_service_register(sched, "extract-scan", EDC_MEMO_EXTRACT_SCAN_MS, sched_service_extract_scan, sched);
    edc_service_register(sched, "title-scan", EDC_GROUP_TITLE_SCAN_MS, sched_service_title_scan, sched);
    /* Independent opt-out: a missing config defaults to on; only an explicit false disables it.
     * The tick also checks the flag, so a config flipped at runtime is respected too. */
    if (!sched->config || sched->config->task_reaper)
        edc_service_register(sched, "system-task-reaper", EDC_TASK_REAP_SCAN_MS, sched_service_task_reaper, sched);
}

struct sched_hint_group
{
    int64_t session_id;
    sds task_ids;
};

struct sched_hint_ctx
{
    struct sched_hint_group *groups;
    int n;
    int cap;
};

static struct sched_hint_group *hint_group_for(struct sched_hint_ctx *ctx, int64_t session_id)
{
    for (int i = 0; i < ctx->n; i++)
        if (ctx->groups[i].session_id == session_id)
            return &ctx->groups[i];
    if (ctx->n == ctx->cap)
    {
        int cap = ctx->cap ? ctx->cap * 2 : 4;
        struct sched_hint_group *grown = realloc(ctx->groups, (size_t)cap * sizeof(*ctx->groups));
        if (!grown)
            return NULL;
        ctx->groups = grown;
        ctx->cap = cap;
    }
    struct sched_hint_group *g = &ctx->groups[ctx->n++];
    g->session_id = session_id;
    g->task_ids = sdsempty();
    return g;
}

/* Shutdown: nothing will advance any more, so every non-terminal task says so in its own state,
 * READY and waiting ones included -- the queue they sat in is over and each needs a decision
 * now. Memory-sink tasks are the exception: the scan re-dispatches a half-done fold on load. */
static void sched_interrupt_all(void *ctx, struct edc_task *task)
{
    if (!task || edc_task_is_finished(task) || edc_task_is_memory_sink(task))
        return;

    edc_task_mark_interrupted(task);

    struct sched_hint_ctx *hctx = ctx;
    if (hctx)
    {
        struct sched_hint_group *g = hint_group_for(hctx, task->session_id);
        if (g)
        {
            if (sdslen(g->task_ids) > 0)
                g->task_ids = sdscat(g->task_ids, ",");
            char idbuf[24];
            snprintf(idbuf, sizeof(idbuf), "%" PRId64, (int64_t)task->task_id);
            g->task_ids = sdscat(g->task_ids, idbuf);
        }
    }
    edc_task_drain_moves(task, NULL, NULL);
}

/* Startup "interrupted" hint, written at shutdown while the store is still open and the actors
 * are already stopped: one durable sys bubble per session listing its interrupted tasks. The
 * next start reads it back through the ordinary chat_bubbles page, so it cannot duplicate. */
static void sched_write_interrupted_hints(struct edc_scheduler *sched, struct sched_hint_ctx *ctx)
{
    (void)sched;
    for (int i = 0; i < ctx->n; i++)
    {
        struct sched_hint_group *g = &ctx->groups[i];
        if (sdslen(g->task_ids) == 0)
            continue;

        const bool single = strchr(g->task_ids, ',') == NULL;
        sds line = single
                       ? sdscatprintf(sdsempty(), "task %s was interrupted — `/task resume %s` to continue it",
                                      g->task_ids, g->task_ids)
                       : sdscatprintf(sdsempty(),
                                      "tasks %s were interrupted — `/task resume <id>` brings one back, one at a time",
                                      g->task_ids);

        char sid[24];
        snprintf(sid, sizeof(sid), "%" PRId64, (int64_t)g->session_id);
        struct edc_chat_bubble_fields fields = {
            .kind = "sys", .render_pref = 0, .task_id = "", .header = "",
            .content = line, .highlight_lang = "",
        };
        int64_t seq = 0;
        if (!edc_chat_bubble_append(sid, &fields, &seq))
            log_warn("interrupted hint not persisted for session %s -- is the state store open?", sid);
        sdsfree(line);
        sdsfree(g->task_ids);
    }
    free(ctx->groups);
}

/* Exit = closing the process, not a user-driven /session remove, so persist what happened.
 * Every unfinished task is stated as INTERRUPTED first (tool ledger intact) and the user decides
 * whether to resume one by one -- hence no CANCELLED and no second save. The interrupt also
 * broadcasts, so a task queued behind another is not left waiting for a predecessor that will
 * never run on its own. */
bool edc_scheduler_close(struct edc_scheduler *sched)
{
    if (!sched || !sched->sessions || sched->sessions_closed)
        return false;

    struct sched_hint_ctx hints = {0};
    edc_session_manager_foreach_task(sched->sessions, sched_interrupt_all, &hints);
    sched_write_interrupted_hints(sched, &hints);
    edc_session_store_save_all_sessions_state(sched->sessions, sched);

    /* Nothing is in flight any more: forget the pending requests (a late reply must not land)
     * without touching the states just written. */
    edc_session_store_drop_in_flight_requests(sched->sessions, sched);

    /* Idempotent with edc_scheduler_free; frees the registry only (no uv -- the timer is closed
     * by the actor runner's shutdown walk, which runs after this). */
    edc_services_close(sched);

    sched->sessions_closed = true;
    return true;
}

void edc_scheduler_free(struct edc_scheduler *sched)
{
    if (!sched)
        return;

    struct edc_sched_task_entry *entry, *tmp;
    HASH_ITER(hh, sched->task_hash, entry, tmp)
    {
        HASH_DEL(sched->task_hash, entry);
        free(entry);
    }

    edc_services_close(sched);

    struct edc_pending_dep *pd, *pd_tmp;
    for (pd = sched->pending_deps; pd; pd = pd_tmp)
    {
        pd_tmp = pd->next;

        free(pd);
    }

    /* The dirty list holds session pointers only; sessions belong to session_manager, so only the
     * array is freed here. */
    free(sched->dirty);
    sched->dirty = NULL;
    sched->dirty_count = 0;
    sched->dirty_cap = 0;

    /* The store is ours only when open() created it; a borrowed one (a test fixture) belongs to
     * its installer. Released last, after our own arrays are gone, so no session pointer this
     * object held outlives the sessions. */
    if (sched->sessions_owned && sched->sessions)
        edc_session_manager_free(sched->sessions);
    sched->sessions = NULL;
    sched->sessions_owned = false;

    if (sched->self)
        edc_actor_free(sched->self);
    free(sched);
}

void edc_scheduler_add_pending_dep(struct edc_scheduler *sched, int64_t target_task_id,
                                   int64_t source_task_id, edc_task_dep_type type, bool completed, bool cancelled,
                                   bool injected)
{
    if (!sched || target_task_id <= 0 || source_task_id <= 0)
        return;
    struct edc_pending_dep *pd = g_new0(struct edc_pending_dep, 1);
    pd->target_task_id = target_task_id;
    pd->source_task_id = source_task_id;
    pd->type = type;
    pd->completed = completed;
    pd->cancelled = cancelled;
    pd->injected = injected;
    pd->next = NULL;

    if (!sched->pending_deps)
    {
        sched->pending_deps = pd;
        return;
    }
    struct edc_pending_dep *tail = sched->pending_deps;
    while (tail->next)
        tail = tail->next;
    tail->next = pd;
}

bool edc_scheduler_task_has_unresolved_deps(struct edc_scheduler *sched, struct edc_task *task)
{
    return edc_scheduler_first_unresolved_dep(sched, task) != NULL;
}

int64_t edc_scheduler_first_unresolved_dep(struct edc_scheduler *sched, struct edc_task *task)
{
    if (!sched || !task || task->task_id <= 0)
        return 0;
    for (struct edc_pending_dep *pd = sched->pending_deps; pd; pd = pd->next)
    {
        if (pd->target_task_id == task->task_id)
            return pd->source_task_id;
    }
    return 0;
}

const struct edc_pending_dep *edc_scheduler_next_pending_dep(const struct edc_scheduler *sched, int64_t task_id,
                                                             const struct edc_pending_dep *prev)
{
    if (!sched || !task_id)
        return NULL;
    const struct edc_pending_dep *pd = prev ? prev->next : sched->pending_deps;
    for (; pd; pd = pd->next)
    {
        if (pd->target_task_id == task_id)
            return pd;
    }
    return NULL;
}

int edc_scheduler_drop_pending_dep(struct edc_scheduler *sched, int64_t target_task_id, int64_t source_task_id)
{
    if (!sched || target_task_id <= 0)
        return 0;
    int dropped = 0;
    struct edc_pending_dep **link = &sched->pending_deps;
    while (*link)
    {
        struct edc_pending_dep *pd = *link;
        const bool match =
            pd->target_task_id == target_task_id &&
            (source_task_id <= 0 || pd->source_task_id == source_task_id);
        if (!match)
        {
            link = &pd->next;
            continue;
        }
        *link = pd->next;

        free(pd);
        dropped++;
    }
    return dropped;
}

edc_actor_t *edc_scheduler_get_actor(struct edc_scheduler *sched)
{
    return sched ? sched->self : NULL;
}

struct edc_task *edc_scheduler_task_new(struct edc_scheduler *sched, struct edc_session *session, const char *desc,
                                           edc_channel_type channel_type)
{
    if (!sched || !session)
        return NULL;

    const int64_t sid = session->session_id;
    struct edc_task_group *fg = sched_foreground(session);

    int64_t tid = 0;
    if (!edc_state_store_insert_task_new(sid, fg ? fg->group_id : 0, &tid))
    {
        log_error("task_new: the store could not allocate a task id");
        return NULL;
    }

    struct edc_task *task = edc_task_new(tid, sid, fg ? fg->group_id : tid, desc, channel_type);
    if (!task)
        return NULL;

    edc_session_memory_adopt_task(session, task);

    if (sched->input_raw)
        task->raw_input = sdsnew(sched->input_raw);

    sched_mark_dirty(sched, session, "task");

    return task;
}

/* The ONE place that decides "a maintenance round holds this task": attach the barrier edges at
 * the two doors that can make a task runnable (creation, resume). Everything else follows from
 * the dep graph, and there is deliberately no drive-time predicate -- two mechanisms deciding
 * the same thing is how they drift apart. */
static int sched_attach_maintenance_barrier(struct edc_task *task)
{
    return edc_group_fold_hold_task(task) + edc_session_memory_hold_task(task);
}

/* A task joining a group whose fold FAILED is the second retry trigger (the first is
 * /group fold). Retry BEFORE the new task is adopted: the corpus is built from the group as it
 * is now, and the barrier then hangs the new task on the live fold, so it parks in AWAIT_DEPS
 * and the corpus being retried cannot grow underneath us. */
static void sched_retry_fold_before_task(struct edc_scheduler *sched, struct edc_session *session,
                                         struct edc_task *task)
{
    if (!sched || !session || !task || !task->group || edc_task_is_memory_sink(task))
        return;
    if (!task->group->fold_held)
        return;
    (void)sched_restart_failed_fold(sched, session, task->group, "fold:new-task-retry");
}

/* Choose the group a task lands in and join it: the single answer to "where does a new task
 * go", so create / fork / system all settle through here instead of each deciding for itself. */
static struct edc_task_group *sched_settle_task(struct edc_scheduler *sched, struct edc_session *session,
                                                struct edc_task *task, const struct edc_task_spec *spec,
                                                bool *chained_out)
{
    struct edc_task_group *group = NULL;

    if (chained_out)
        *chained_out = false;

    switch (spec->place)
    {
    case EDC_TASK_PLACE_SYSTEM:
        task->sink = spec->sink;
        group = edc_session_find_system_group(session);
        if (group)
        {
            edc_task_group_add_task(group, task);
        }
        else
        {
            group = edc_task_group_new(task);
            if (!group)
                return NULL;
            group->kind = EDC_GROUP_KIND_SYSTEM;
            edc_session_add_group(session, group);
        }
        break;

    case EDC_TASK_PLACE_GROUP:
        group = spec->group_id > 0 ? edc_session_find_group(session, spec->group_id) : NULL;
        if (group)
            edc_task_group_add_task(group, task);
        else
            group = edc_scheduler_create_group(sched, session, task);
        break;

    case EDC_TASK_PLACE_NEW_GROUP:
        group = edc_scheduler_create_group(sched, session, task);
        break;

    case EDC_TASK_PLACE_FOREGROUND:
    default:
        group = sched_foreground(session);
        if (!edc_task_group_accepts_work(group))
            group = edc_scheduler_create_group(sched, session, task);
        else
            edc_task_group_add_task(group, task);
        break;
    }

    if (!spec->background)
    {
        bool chained = sched_chain_behind_unfinished(task);
        if (chained_out)
            *chained_out = chained;
    }

    sched_retry_fold_before_task(sched, session, task);

    sched_attach_maintenance_barrier(task);

    return group;
}

bool edc_scheduler_task_adopt(struct edc_scheduler *sched, struct edc_session *session, struct edc_task *task,
                              const struct edc_task_spec *spec)
{
    if (!sched || !session || !task || !spec)
        return false;

    task->is_background = spec->background;

    for (size_t i = 0; i < spec->dep_count; i++)
        edc_task_add_dependency(task, spec->deps[i], TASK_DEP_JOIN);
    if (spec->prev)
        edc_task_add_dependency(task, spec->prev, spec->prev_type);

    bool chained = false;
    struct edc_task_group *group = sched_settle_task(sched, session, task, spec, &chained);
    if (!group)
    {
        log_error("task %s: nowhere to land (group not creatable)", edc_id_str(task->task_id));
        return false;
    }

    if (spec->take_foreground)
    {
        edc_scheduler_set_foreground(session, group);
        if (!chained)
            edc_session_set_active_task(session, task);
    }

    if (spec->input)
    {
        struct edc_turn *turn = edc_turn_new_for(task->session_id, task->group_id, task->task_id,
                                                 (int)edc_queue_length(&task->turns));
        edc_turn_add_user_message(turn, spec->input);
        for (int i = 0; i < spec->nparts; i++)
            edc_turn_add_extra_message(turn, spec->parts[i].role, spec->parts[i].synthetic,
                                       spec->parts[i].content);
        task->active_turn = turn;
    }

    if (spec->initial_tool_name)
    {
        task->tool_only = true;

        sds call_id = sdscatprintf(sdsempty(), "call_local_%" PRId64, task->task_id);
        if (task->active_turn)
            edc_turn_add_assistant_tool_call(task->active_turn, call_id, spec->initial_tool_name,
                                             spec->initial_tool_args);
        edc_task_tool_call_add(task, call_id, spec->initial_tool_name, spec->initial_tool_args);
        sdsfree(call_id);
    }

    sched_save_progress(sched, task, "task:create");

    return true;
}

struct edc_task *edc_scheduler_task_create(struct edc_scheduler *sched, struct edc_session *session,
                                           const struct edc_task_spec *spec)
{
    if (!sched || !session || !spec)
        return NULL;

    struct edc_task *task =
        edc_scheduler_task_new(sched, session, (spec->desc && *spec->desc) ? spec->desc : "New task",
                               spec->channel_type);
    if (!task)
        return NULL;

    if (!edc_scheduler_task_adopt(sched, session, task, spec))
    {
        edc_task_free(task);
        return NULL;
    }

    return task;
}

struct edc_task_group *edc_scheduler_create_group(struct edc_scheduler *sched, struct edc_session *session,
                                                  struct edc_task *leader)
{
    if (!sched || !session || !leader)
        return NULL;
    struct edc_task_group *group = edc_task_group_new(leader);
    edc_scheduler_add_group(sched, session, group);
    edc_session_memory_adopt_task(session, leader);
    return group;
}

void edc_scheduler_add_group(struct edc_scheduler *sched, struct edc_session *session, struct edc_task_group *group)
{
    if (!sched || !group || !session)
        return;
    edc_session_add_group(session, group);
}

struct edc_task *edc_scheduler_spawn_system_task(struct edc_scheduler *sched, struct edc_session *session,
                                                 const char *desc)
{
    return edc_scheduler_spawn_system_task_as(sched, session, desc, EDC_SINK_GROUP_MEMORY);
}

struct edc_task *edc_scheduler_spawn_system_task_as(struct edc_scheduler *sched, struct edc_session *session,
                                                    const char *desc, edc_sink sink)
{
    if (!sched || !session)
        return NULL;

    struct edc_task_group *group = edc_session_find_system_group(session);

    int64_t tid = 0;
    /* The row comes FIRST, because that is what allocates the id: `tasks.task_id` is an INTEGER
     * PRIMARY KEY, and group_id 0 means "this task leads its own group", which the store fills in
     * from the task id inside the same transaction. */
    if (!edc_state_store_insert_task_new(session->session_id, group ? group->group_id : 0, &tid))
    {
        log_error("system task: the store could not allocate a task id");
        return NULL;
    }
    struct edc_task *task =
        edc_task_new(tid, session->session_id, group ? group->group_id : tid, desc, edc_channel_adapter);
    if (!task)
        return NULL;
    edc_session_memory_adopt_task(session, task);

    struct edc_task_spec spec;
    memset(&spec, 0, sizeof(spec));
    spec.place = EDC_TASK_PLACE_SYSTEM;
    spec.sink = sink;
    if (!edc_scheduler_task_adopt(sched, session, task, &spec))
    {
        edc_task_free(task);
        return NULL;
    }

    sched_mark_dirty(sched, session, "system-task");
    return task;
}

bool edc_scheduler_has_pending_system_task(struct edc_session *session)
{
    struct edc_task_group *group = edc_session_find_system_group(session);
    if (!group)
        return false;
    struct edc_task *t;
    LL_FOREACH2(group->members, t, group_next)
    {
        if (!edc_task_is_finished(t))
            return true;
    }
    return false;
}

bool edc_scheduler_attach_input(struct edc_scheduler *sched, struct edc_task *task, const char *input)
{
    (void)sched;
    if (!task || !input)
        return false;

    struct edc_turn *turn = edc_turn_new_for(task->session_id, task->group_id, task->task_id,
                                             (int)edc_queue_length(&task->turns));
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "role", "user");
    cJSON_AddStringToObject(msg, "content", input);
    task->active_turn = turn;
    return edc_turn_add_message(turn, msg);
}

static void *sched_gen_request_id(void)
{
    static int64_t seq = (int64_t)1 << 42;
    return (void *)(intptr_t)(++seq);
}

static bool sched_task_runnable(struct edc_scheduler *sched, struct edc_task *task)
{
    return task && edc_task_is_ready(task) && task->active_turn &&
           !edc_task_has_unresolved_deps(task) && !edc_scheduler_task_has_unresolved_deps(sched, task);
}

static void sched_drive_task(struct edc_scheduler *sched, struct edc_task *task);
static void sched_save_session(struct edc_scheduler *sched, struct edc_session *s, const char *tag);

static void sched_fold_before_request(struct edc_scheduler *sched, struct edc_task *task)
{
    if (!sched || !sched->sessions || !task || !task->group || !task->active_turn)
        return;
    if (!edc_task_is_ready(task) || edc_task_is_memory_sink(task))
        return;
    if (task->tool_only)
        return;

    struct edc_session *session = task->group->session;
    if (!session || edc_scheduler_has_pending_system_task(session))
        return;
    if (!edc_group_fold_due(task->group, sched->config))
        return;
    if (edc_group_fold_start(sched, session, task->group, NULL))
        sched_save_session(sched, session, "fold:auto");
}

static struct edc_task *sched_restart_failed_fold(struct edc_scheduler *sched, struct edc_session *session,
                                                  struct edc_task_group *group, const char *tag)
{
    if (!sched || !session || !group || !group->fold_held)
        return NULL;
    struct edc_task *fold = edc_group_fold_start(sched, session, group, NULL);
    if (fold)
    {
        log_info("L1 fold: group %s restarted by %s (failure streak %d, corpus budget %" PRId64 ")",
                 edc_id_str(group->group_id), tag, group->fold_failures, group->fold_corpus_budget);
        sched_save_session(sched, session, tag);
    }
    return fold;
}

struct edc_task *edc_scheduler_fold_group_now(struct edc_scheduler *sched, struct edc_session *session,
                                              struct edc_task_group *group, const char *focus)
{
    if (sched && session && group && group->fold_held)
        return sched_restart_failed_fold(sched, session, group, "fold:manual-retry");

    struct edc_task *fold = edc_group_fold_start(sched, session, group, focus);
    if (fold)
        sched_save_session(sched, session, "fold:manual");
    return fold;
}

struct sched_sweep_ctx
{
    struct edc_scheduler *sched;
    size_t driven;
};

static void sched_schedule_visit(void *ctx, struct edc_task *task)
{
    struct sched_sweep_ctx *sweep = ctx;
    sched_fold_before_request(sweep->sched, task);
    if (!sched_task_runnable(sweep->sched, task))
        return;
    sched_drive_task(sweep->sched, task);
    sweep->driven++;
}

void edc_scheduler_schedule(struct edc_scheduler *sched)
{
    if (!sched || !sched->sessions)
        return;
    size_t driven;
    do
    {
        struct sched_sweep_ctx sweep = {.sched = sched, .driven = 0};
        edc_session_manager_foreach_task(sched->sessions, sched_schedule_visit, &sweep);
        driven = sweep.driven;
    } while (driven > 0);
}

/* The between-tasks gate is here, before the executor sees the event: unresolved deps and a
 * non-runnable state stop the drive, so the executor only ever advances a task that may run. */
static void sched_drive_task(struct edc_scheduler *sched, struct edc_task *task)
{
    struct edc_session *own = edc_task_session(task);
    if (own && task->group && !task->is_background && own->foreground_group == task->group)
    {
        struct edc_task *cur = edc_session_get_active_task(own);
        if (cur != task && (!cur || !edc_task_is_running(cur)))
            edc_session_set_active_task(own, task);
    }

    void *req_id = sched_gen_request_id();
    edc_scheduler_register_task(sched, task, req_id);
    task->current_request_id = req_id;

    struct edc_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = EDC_EVENT_START;
    ev.request_id = (const char *)req_id;

    struct edc_advance_result res = edc_executor_advance(&sched->executor, task, &ev);

    if (!res.settled && !edc_task_is_running(task))
    {
        edc_scheduler_unregister_task(sched, req_id);
        task->current_request_id = NULL;
    }
    edc_scheduler_apply_advance(sched, task, req_id, &res);
}

struct edc_task *edc_scheduler_find_task(struct edc_scheduler *sched, void *request_id)
{
    if (!sched || !request_id)
        return NULL;
    struct edc_sched_task_entry *entry;
    HASH_FIND_PTR(sched->task_hash, &request_id, entry);
    return entry ? entry->task : NULL;
}

struct edc_task *edc_scheduler_find_task_by_id(struct edc_scheduler *sched, struct edc_session *session,
                                               int64_t task_id)
{
    if (!sched || !task_id || !session)
        return NULL;
    struct edc_task_group *group;
    DL_FOREACH(session->groups, group)
    {
        struct edc_task *task = edc_task_group_find_task(group, task_id);
        if (task)
            return task;
    }
    return NULL;
}

void edc_scheduler_set_foreground(struct edc_session *session, struct edc_task_group *group)
{
    struct edc_session *owner = group ? group->session : session;
    if (owner)
        owner->foreground_group = group;
}

struct edc_task_group *edc_scheduler_get_foreground(struct edc_session *session)
{
    return sched_foreground(session);
}

struct edc_task *edc_scheduler_current_task(struct edc_session *session)
{
    struct edc_task_group *fg = sched_foreground(session);
    struct edc_task *last = NULL;
    struct edc_task *t;

    if (!fg)
        return NULL;

    LL_FOREACH2(fg->members, t, group_next)
    {
        if (!edc_task_is_finished(t))
            last = t;
    }
    return last;
}

const char *edc_scheduler_task_workdir(struct edc_task *task)
{
    struct edc_session *own = (task && task->group) ? task->group->session : NULL;
    return own ? edc_session_get_workdir(own) : NULL;
}

void edc_scheduler_register_task(struct edc_scheduler *sched, struct edc_task *task, void *request_id)
{
    if (task)
        task->cancelled_request = 0;

    struct edc_sched_task_entry *e = g_new0(struct edc_sched_task_entry, 1);
    e->request_id = request_id;
    e->task = task;
    HASH_ADD_PTR(sched->task_hash, request_id, e);
}

void edc_scheduler_unregister_task(struct edc_scheduler *sched, void *request_id)
{
    struct edc_sched_task_entry *e;
    HASH_FIND_PTR(sched->task_hash, &request_id, e);
    if (e)
    {
        HASH_DEL(sched->task_hash, e);
        free(e);
    }
}

/* A cancelled task's child process must die with it, or a `!cmd` (which has no timeout) runs
 * forever. */
static void sched_abort_cancelled_tools(struct edc_scheduler *sched, struct edc_task *task, void *request_id)
{
    if (sched->abort_tools && edc_task_is_cancelled(task))
        sched->abort_tools(sched, request_id);
}

void edc_scheduler_send_signal_to_task_ptr(struct edc_scheduler *sched, struct edc_task *task, edc_task_signal sig)
{
    if (!sched || !task)
        return;

    struct edc_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = EDC_EVENT_SIGNAL;
    ev.as.signal.sig = sig;
    void *req_id = task->current_request_id;
    struct edc_advance_result res = edc_executor_advance(&sched->executor, task, &ev);
    sched_abort_cancelled_tools(sched, task, req_id);
    edc_scheduler_apply_advance(sched, task, req_id, &res);
}

void edc_scheduler_send_signal_to_task(struct edc_scheduler *sched, struct edc_session *session, int64_t task_id,
                                       edc_task_signal sig)
{
    struct edc_task *task = edc_scheduler_find_task_by_id(sched, session, task_id);
    if (!task)
        return;
    edc_scheduler_send_signal_to_task_ptr(sched, task, sig);
}

static void sched_signal_one(struct edc_scheduler *sched, struct edc_task *task, edc_task_signal sig)
{
    edc_task_step step_before = task->step;
    edc_task_life life_before = task->life;

    edc_task_send_signal(task, sig);

    if (task->step == step_before && task->life == life_before)
        return;

    void *req_id = task->current_request_id;
    sched_abort_cancelled_tools(sched, task, req_id);
    struct edc_advance_result res;
    memset(&res, 0, sizeof(res));
    res.outcome = EDC_STEP_DONE;
    res.changed = true;
    res.settled = true;
    edc_scheduler_apply_advance(sched, task, req_id, &res);
}

static void sched_signal_group_members(struct edc_scheduler *sched, struct edc_task_group *group, edc_task_signal sig,
                                       bool running_only)
{
    if (!sched || !group)
        return;
    struct edc_task *task, *next;
    LL_FOREACH_SAFE2(group->members, task, next, group_next)
    {
        if (running_only && !edc_task_is_running(task))
            continue;
        sched_signal_one(sched, task, sig);
    }
    edc_task_group_finish_signal(group);
}

void edc_scheduler_send_signal_to_group(struct edc_scheduler *sched, struct edc_session *session, int64_t group_id,
                                        edc_task_signal sig)
{
    if (!sched || !session)
        return;
    struct edc_task_group *group = NULL;
    DL_FOREACH(session->groups, group)
    {
        if (group->group_id == group_id)
            break;
    }
    sched_signal_group_members(sched, group, sig, false);
}

void edc_scheduler_send_signal_to_session(struct edc_scheduler *sched, struct edc_session *session, edc_task_signal sig,
                                          bool running_only)
{
    if (!sched || !session)
        return;
    struct edc_task_group *group, *tmp;
    DL_FOREACH_SAFE(session->groups, group, tmp)
    {
        sched_signal_group_members(sched, group, sig, running_only);
    }
}

void edc_scheduler_send_signal_to_all(struct edc_scheduler *sched, struct edc_session *session, edc_task_signal sig)
{
    edc_scheduler_send_signal_to_session(sched, session, sig, false);
}

void edc_scheduler_resume_task(struct edc_scheduler *sched, struct edc_task *task)
{
    if (!sched || !task)
        return;

    edc_task_recover_unanswered_tool_turn(task);

    if (task->end == EDC_END_BLOCKED)
        edc_task_set_output(task, NULL);

    sched_retry_fold_before_task(sched, task->group ? task->group->session : NULL, task);

    if (sched_attach_maintenance_barrier(task) > 0)
    {
        edc_task_mark_waiting_deps(task);
        edc_scheduler_task_moved(sched, task);
        return;
    }

    if (edc_scheduler_task_has_unresolved_deps(sched, task))
        return;

    {
        size_t total = 0, completed = 0;
        struct edc_task_dep *dep;
        LL_FOREACH(task->deps, dep)
        {
            if (dep->cancelled)
                continue;
            total++;
            if (dep->completed)
                completed++;
        }
        task->deps_total = total;
        task->deps_completed = completed;
        if (completed < total)
        {
            edc_task_mark_waiting_deps(task);
            edc_scheduler_task_moved(sched, task);
            return;
        }
    }

    if (sched_chain_behind_unfinished(task))
    {
        edc_task_mark_waiting_deps(task);
        edc_scheduler_task_moved(sched, task);
        return;
    }

    sched_fold_before_request(sched, task);

    sched_drive_task(sched, task);
}

static void sched_handle_input(struct edc_scheduler *sched, struct edc_actor_msg *msg)
{
    const struct edc_sched_input *input = msg->data;
    if (!input)
        return;

    /* An empty line is not a task. The shell layer rejects it by returning false, and the
     * fall-through below must not turn that rejection into an empty LLM request. */
    if (!input->content || !*input->content)
        return;

    /* A fired scheduled job pins the group it was created in (place_group_id > 0).
     * Ordinary input (0) keeps the old behaviour exactly: the resolved session's
     * foreground group, and an unknown explicit session label is still dropped. */
    const int64_t pin_group = input->place_group_id;
    struct edc_session *session = sched_resolve_session(sched, input->session_id);
    /* A job may name a session that no longer exists. Only a job (place_group_id > 0) is
     * allowed to fall back; ordinary input with an unknown label is still rejected. */
    const bool captured_session_gone = (pin_group > 0 && !session);
    if (captured_session_gone)
        session = edc_session_manager_get_active(sched->sessions);
    if (!session)
    {
        log_warn("input dropped: no session for tag '%s'", input->session_id);
        return;
    }

    sched->input_raw = input->content;

    const bool is_plain = input->content && input->content[0] != '/' && input->content[0] != '+';

    if (sched->handle_command && sched->handle_command(sched, msg->from, input))
    {
        sched->input_raw = NULL;
        return;
    }

    /* Resolve the landing zone BEFORE building the spec: the single placement entry
     * (edc_task_spec.place) still decides the group, we only choose which place it is.
     * If the captured group is gone or cannot take work, "land back in active" -- the
     * active session's foreground group, which is exactly the pre-job-pin behaviour. */
    edc_task_place place = EDC_TASK_PLACE_FOREGROUND;
    int64_t place_group_id = 0;
    if (pin_group > 0)
    {
        /* A group id is only meaningful inside the session it was captured in. If that
         * session is gone, do NOT look the id up in the active session (it could name an
         * unrelated group there) -- go straight to the active foreground group. */
        struct edc_task_group *pinned =
            captured_session_gone ? NULL : edc_session_find_group(session, pin_group);
        if (edc_task_group_accepts_work(pinned))
        {
            place = EDC_TASK_PLACE_GROUP;
            place_group_id = pin_group;
        }
        else
        {
            struct edc_session *active = edc_session_manager_get_active(sched->sessions);
            if (active)
                session = active; /* captured group/session gone: land in active */
            place = EDC_TASK_PLACE_FOREGROUND;
        }
    }

    sds effective_input = NULL;
    if (is_plain)
    {
        struct edc_cmd_task_opts popts;
        edc_cmd_parse_task_opts(input->content, &popts);
        if (popts.input && sdslen(popts.input) > 0)
            effective_input = sdsdup(popts.input);
        edc_cmd_task_opts_free(&popts);
    }

    struct edc_task_spec spec;
    memset(&spec, 0, sizeof(spec));
    spec.desc = input->content;
    spec.channel_type = input->type;
    spec.input = effective_input ? effective_input : input->content;
    spec.place = place;
    spec.group_id = place_group_id;
    /* A fired scheduler job is background work: land in its pinned/fallback group but
     * leave the foreground group and active task exactly where they are. */
    spec.take_foreground = !input->scheduled_job;
    spec.background = input->scheduled_job;
    edc_scheduler_task_create(sched, session, &spec);
    if (effective_input)
        sdsfree(effective_input);

    sched->input_raw = NULL;
}

static bool ex_send_llm(void *ctx, struct edc_task *task, void *request_id)
{
    struct edc_scheduler *sched = ctx;
    if (!sched->send_llm)
        return false;
    sched->send_llm(sched, task, request_id);
    return true;
}

static void ex_dispatch_tools(void *ctx, struct edc_task *task, void *llm_resp, void *request_id)
{
    struct edc_scheduler *sched = ctx;
    sched_save_progress(sched, task, "r8:pre-dispatch");
    if (sched->dispatch_tools)
        sched->dispatch_tools(sched, task, llm_resp, request_id);
}

static int ex_redispatch_tools(void *ctx, struct edc_task *task, void *request_id)
{
    struct edc_scheduler *sched = ctx;
    if (sched->redispatch_tools)
        return sched->redispatch_tools(sched, task, request_id);
    return 0;
}

static const struct edc_executor_ops sched_executor_ops = {
    .send_llm = ex_send_llm,
    .dispatch_tools = ex_dispatch_tools,
    .redispatch_tools = ex_redispatch_tools,
};

static void sched_save_session(struct edc_scheduler *sched, struct edc_session *s, const char *tag)
{
    if (!sched || !sched->sessions)
        return;
    edc_session_store_save_session_state_tagged(sched->sessions, sched, s, tag);
}

static void sched_save_progress(struct edc_scheduler *sched, struct edc_task *task, const char *tag)
{
    if (!sched || !task)
        return;
    struct edc_session *own = edc_task_session(task);
    if (own)
        sched_save_session(sched, own, tag);
}

static sds sched_error_copy(struct edc_scheduler *sched, const char *notice)
{
    const char *err = notice ? notice : "LLM request failed";
    const sds key = (sched && sched->config) ? sched->config->llm_api_conf.api_key : NULL;
    if (!key || sdslen(key) == 0)
    {
        return sdscatprintf(sdsempty(),
                            "%s\n\nNo API key configured — run /connect to set the API URL, model and key.", err);
    }
    return sdsnew(err);
}

static void sched_settle_cascaded(void *ctx, struct edc_task *task, edc_task_move_kind kind, const char *notice)
{
    struct edc_scheduler *sched = ctx;
    bool finished = edc_task_is_finished(task);

    if (kind == EDC_MOVE_UNBLOCKED && notice && !finished && sched->send_reply)
    {
        sds copy = sdsnew(notice);
        sched->send_reply(sched, task, copy, EDC_CHANNEL_MESSAGE_SYS_TYPE, task->current_request_id);
        sdsfree(copy);
    }

    struct edc_advance_result res;
    memset(&res, 0, sizeof(res));
    res.outcome = finished ? EDC_STEP_DONE : EDC_STEP_BLOCKED;
    res.changed = true;
    res.settled = finished;
    res.notice = task->output;
    edc_scheduler_apply_advance(sched, task, task->current_request_id, &res);
}

static void sched_apply_advance_one(struct edc_scheduler *sched, struct edc_task *task, void *req_id,
                                    const struct edc_advance_result *res)
{
    if (!sched || !task || !res)
        return;
    struct edc_session *own = edc_task_session(task);

    if (res->settled && req_id)
        edc_scheduler_unregister_task(sched, req_id);

    if (res->changed)
    {
        sched_mark_dirty(sched, own, "state");
    }

    if (!res->settled)
        return;

    if (edc_task_is_completed(task))
    {
        if (task->sink == EDC_SINK_CHANNEL && own)
        {
            edc_task_set_completion_seq(task, own->next_completion_seq++);
        }
        else
            edc_task_set_completion_seq(task, 0);

        sched_mark_dirty(sched, own, "complete");

        edc_task_notify_dependents(task);

        if (task->sink == EDC_SINK_GROUP_MEMORY)
        {
            bool landed = edc_group_fold_deliver_memory(task, res->notice);
            if (!landed)
                log_warn("L1 fold: group %s landed nothing — the chained curation will see the previous memory",
                         edc_id_str(task->sink_group ? task->sink_group->group_id : 0));
        }
        else if (task->sink == EDC_SINK_GROUP_TITLE)
        {
            if (res->outcome != EDC_STEP_DONE || !edc_group_title_deliver(task, res->notice))
                log_warn("group title: group %s produced no usable title — it stays unnamed",
                         edc_id_str(task->sink_group ? task->sink_group->group_id : 0));
        }
        else if (task->sink == EDC_SINK_SESSION_MEMORY)
        {
            if (task->memo_kind == EDC_MEMO_KIND_EXTRACT)
            {
                if (res->outcome == EDC_STEP_DONE)
                    edc_session_memory_extract_land(task);
                else
                    edc_session_memory_extract_note_failure(task->sink_group);
            }
            else if (task->memo_kind == EDC_MEMO_KIND_EXTRACT_SUMMARY)
            {
                if (res->outcome != EDC_STEP_DONE)
                    edc_session_memory_extract_note_failure(task->sink_group);
                else
                    log_info("L2 extract: knowledge-candidate summary landed from task %s",
                             edc_id_str(task->task_id));
            }
            else if (task->memo_kind == EDC_MEMO_KIND_CURATE && task->memo_cut_task_id)
            {
                if (res->outcome == EDC_STEP_DONE)
                    edc_session_memory_extract_land(task);
                else
                    edc_session_memory_extract_note_failure(task->sink_group);
            }
            else
                log_info("L2 memo done: task=%s (writes already landed via the memory tools)",
                         edc_id_str(task->task_id));
        }
        else if (sched->send_reply)
            sched->send_reply(sched, task, res->notice, EDC_CHANNEL_MESSAGE_RESP_TYPE, req_id);

        if (res->warning[0] && sched->send_reply)
        {
            sds copy = sdsnew(res->warning);
            sched->send_reply(sched, task, copy, EDC_CHANNEL_MESSAGE_SYS_TYPE, req_id);
            sdsfree(copy);
        }

        sched_save_session(sched, own, "settle:done");
    }
    else if (edc_task_is_cancelled(task))
    {
        sched_mark_dirty(sched, own, "foreground");
        if (task->sink == EDC_SINK_SESSION_MEMORY && task->memo_kind == EDC_MEMO_KIND_EXTRACT)
            edc_session_memory_extract_note_failure(task->sink_group);
        if (task->sink == EDC_SINK_GROUP_TITLE)
            edc_group_title_note_failure(task->sink_group);
        sched_save_session(sched, own, "settle:cancelled");
    }
    else
    {
        sched_mark_dirty(sched, own, "state");
        if (task->sink == EDC_SINK_GROUP_TITLE)
        {
            edc_group_title_note_failure(task->sink_group);
        }
        if (task->sink == EDC_SINK_GROUP_MEMORY)
        {
            struct edc_task_group *g = task->sink_group;
            if (edc_group_fold_is_volume_failure(task->fail))
            {
                edc_group_fold_note_failure(g);
            }
            else if (g)
            {
                g->fold_held = true;
                log_warn("L1 fold: group %s failed for a non-volume reason (%s) — corpus unchanged, "
                         "barrier held", edc_id_str(g->group_id), edc_task_fail_name(task->fail));
            }
        }
        if (task->sink == EDC_SINK_SESSION_MEMORY && task->memo_kind == EDC_MEMO_KIND_EXTRACT)
            edc_session_memory_extract_note_failure(task->sink_group);
        if (sched->send_reply)
        {
            sds copy = sched_error_copy(sched, res->notice);
            sched->send_reply(sched, task, copy, EDC_CHANNEL_MESSAGE_SYS_TYPE, req_id);
            sdsfree(copy);
        }
        sched_save_session(sched, own, "settle:error");
    }
}

void edc_scheduler_apply_advance(struct edc_scheduler *sched, struct edc_task *task, void *req_id,
                                 const struct edc_advance_result *res)
{
    if (!sched || !task || !res)
        return;

    sched_apply_advance_one(sched, task, req_id, res);

    edc_task_drain_moves(task, sched_settle_cascaded, sched);

    if (task->sink == EDC_SINK_GROUP_MEMORY && task->sink_group &&
        task->sink_group->fold_failures < EDC_FOLD_MAX_FAILURES)
    {
        bool error_volume = edc_task_has_failed(task) && edc_group_fold_is_volume_failure(task->fail);
        bool landing_failed = edc_task_is_completed(task) && task->sink_group->fold_held;
        if (error_volume || landing_failed)
        {
            struct edc_session *fold_session = edc_task_session(task);
            sched_restart_failed_fold(sched, fold_session, task->sink_group, "fold:auto-retry");
        }
    }

    if (sched->sessions)
    {
        struct edc_session *folded = NULL;
        if (edc_group_fold_try(sched, sched->sessions, sched->config, &folded) && folded)
            sched_save_session(sched, folded, "fold:post-advance");
    }

    {
        struct edc_session *extracted = NULL;
        if (edc_session_memory_extract_try(sched, sched->sessions, sched->config, &extracted) && extracted)
            sched_save_session(sched, extracted, "sm:extract-post");
    }

    {
        struct edc_session *titled = NULL;
        if (edc_group_title_try(sched, sched->sessions, &titled) && titled)
            sched_save_session(sched, titled, "title:post");
    }

    {
        struct edc_session *own = edc_task_session(task);
        if (own && edc_session_memory_compact_due(own))
        {
            struct edc_task *compact = edc_session_memory_start_compact(sched, own);
            if (compact)
                sched_save_session(sched, own, "memo:compact");
        }
    }
}

void edc_scheduler_task_moved(struct edc_scheduler *sched, struct edc_task *task)
{
    struct edc_advance_result res;
    memset(&res, 0, sizeof(res));
    res.outcome = EDC_STEP_BLOCKED;
    res.changed = true;
    edc_scheduler_apply_advance(sched, task, NULL, &res);
}

static void sched_handle_llm_resp(struct edc_scheduler *sched, struct edc_actor_msg *msg)
{
    struct edc_task *task = edc_scheduler_find_task(sched, msg->request_id);
    if (!task || task->cancelled_request)
        return;
    struct edc_advance_result res = edc_executor_advance_llm_resp(&sched->executor, task, msg->request_id, msg->data);
    edc_scheduler_apply_advance(sched, task, msg->request_id, &res);
}

static void sched_handle_tool_resp(struct edc_scheduler *sched, struct edc_actor_msg *msg)
{
    struct edc_task *task = edc_scheduler_find_task(sched, msg->request_id);
    if (!task || task->cancelled_request)
        return;
    struct edc_advance_result res = edc_executor_advance_tool_resp(&sched->executor, task, msg->request_id, msg->data);
    edc_scheduler_apply_advance(sched, task, msg->request_id, &res);

    sched_save_progress(sched, task, "tool:result");

    if (!res.settled && !edc_task_is_running(task) && task->current_request_id == msg->request_id)
    {
        edc_scheduler_unregister_task(sched, msg->request_id);
        task->current_request_id = NULL;
    }
}

static void sched_handle_tool_started(struct edc_scheduler *sched, struct edc_actor_msg *msg)
{
    struct edc_task *task = edc_scheduler_find_task(sched, msg->request_id);
    if (!task || task->cancelled_request)
        return;

    struct edc_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = EDC_EVENT_TOOL_STARTED;
    ev.request_id = msg->request_id;
    ev.as.call_id = (const char *)msg->data;
    struct edc_advance_result res = edc_executor_advance(&sched->executor, task, &ev);
    edc_scheduler_apply_advance(sched, task, msg->request_id, &res);

    sched_save_progress(sched, task, "tool:started");
}

static void sched_handle_tool_emit(struct edc_scheduler *sched, struct edc_actor_msg *msg)
{
    struct edc_tool_emit_view v;
    if (!edc_executor_view_tool_emit(msg->data, &v) || !v.content)
        return;

    struct edc_task *task = edc_scheduler_find_task(sched, msg->request_id);
    if (!task || task->cancelled_request)
        return;

    struct edc_session *own = edc_task_session(task);
    if (!own)
        return;

    if (sched->send_tool_message)
        sched->send_tool_message(sched, task, v.header, v.content, v.render_pref,
                                 v.highlight_lang, msg->request_id);

    if (v.header && strcmp(v.header, "todowrite") == 0)
        sched_mark_dirty(sched, own, "todo");
}

static void sched_trace_snapshot(const char *reason, sds json)
{
    const char *path = getenv("EDGECLAW_SNAPSHOT_TRACE");
    if (!path || !*path)
        return;
    FILE *f = fopen(path, "a");
    if (!f)
        return;
    fprintf(f, "pull reason=%s %s\n", reason ? reason : "?", json ? json : "");
    fclose(f);
}

static void sched_trace_notify(const char *reason, const char *session_id)
{
    const char *path = getenv("EDGECLAW_SNAPSHOT_TRACE");
    if (!path || !*path)
        return;
    FILE *f = fopen(path, "a");
    if (!f)
        return;
    fprintf(f, "notify reason=%s session=%s\n", reason ? reason : "?", session_id ? session_id : "?");
    fclose(f);
}

static void sched_handle_pull_snapshot(struct edc_scheduler *sched, const char *session_id)
{
    struct edc_session *session = sched_resolve_session(sched, session_id);
    if (!session)
    {
        log_warn("snapshot request dropped: no session for tag '%s'", session_id);
        return;
    }
    sched_handle_task_snapshot(sched, session, "pull");
}

struct sched_payload_lookup
{
    const char *mid;
    cJSON *payload;
};

static void sched_payload_lookup_visit(void *ctx, struct edc_task *task)
{
    struct sched_payload_lookup *lookup = ctx;
    if (lookup->payload)
        return;
    lookup->payload = edc_task_find_user_payload(task, lookup->mid);
}

static void sched_handle_pull_message_payload(struct edc_scheduler *sched, const char *mid)
{
    if (!sched || !mid || !*mid)
        return;

    struct sched_payload_lookup lookup = {.mid = mid, .payload = NULL};
    edc_session_manager_foreach_task(sched->sessions, sched_payload_lookup_visit, &lookup);

    sds json = sdsempty();
    if (lookup.payload)
    {
        char *printed = cJSON_PrintUnformatted(lookup.payload);
        if (printed)
        {
            sdsfree(json);
            json = sdsnew(printed);
            cJSON_free(printed);
        }
    }
    if (sched->message_payload_reply)
        sched->message_payload_reply(sched, mid, json);
}

static void sched_handle_task_snapshot(struct edc_scheduler *sched, struct edc_session *session, const char *reason)
{
    if (!sched || !session)
        return;

    cJSON *root = cJSON_CreateObject();
    struct edc_session *sess = session;
    cJSON_AddStringToObject(root, "session_id", edc_id_str(sess->session_id));
    cJSON_AddStringToObject(root, "session_name", edc_session_get_name(sess));
    size_t msg_count = edc_session_get_message_count(sess);
    {
        struct edc_task_group *g;
        DL_FOREACH(sess->groups, g)
        {
            struct edc_task *t;
            LL_FOREACH2(g->members, t, group_next)
            {
                if (t->active_turn)
                    msg_count += (size_t)t->active_turn->msg_count;
            }
        }
    }
    cJSON_AddNumberToObject(root, "message_count", (double)msg_count);
    {
        sds created = sess->created_at ? edc_datetime_format((time_t)sess->created_at) : NULL;
        cJSON_AddStringToObject(root, "created_at", created ? created : "");
        sdsfree(created);
    }
    const char *sess_wd = edc_session_get_workdir(sess);
    cJSON_AddStringToObject(root, "workdir", sess_wd ? sess_wd : "");

    cJSON *groups = cJSON_AddArrayToObject(root, "groups");
    struct edc_task_group *g;
    DL_FOREACH(session->groups, g)
    {
        cJSON *gj = cJSON_CreateObject();
        cJSON_AddStringToObject(gj, "id", edc_id_str(g->group_id));
        cJSON_AddStringToObject(gj, "kind", edc_task_group_kind_name(g->kind));
        cJSON_AddStringToObject(gj, "title", edc_task_group_get_title(g));
        cJSON_AddNumberToObject(gj, "member_count", g->member_count);
        cJSON_AddBoolToObject(gj, "orphaned", g->is_orphaned);
        cJSON_AddBoolToObject(gj, "archived", g->is_archived);
        cJSON_AddBoolToObject(gj, "fg", sched_foreground(session) == g);
        size_t g_msg_count = (size_t)edc_task_group_history_count(g);
        if (g_msg_count > 0)
            g_msg_count -= 1;
        int64_t g_tokens_total = 0;
        int64_t g_tokens_prompt = 0;
        int64_t g_tokens_completion = 0;
        int64_t g_tokens_cached = 0;
        {
            struct edc_task *mt;
            LL_FOREACH2(g->members, mt, group_next)
            {
                if (mt->active_turn)
                    g_msg_count += (size_t)mt->active_turn->msg_count;
                g_tokens_total += mt->tokens_total;
                g_tokens_prompt += mt->tokens_prompt;
                g_tokens_completion += mt->tokens_completion;
                g_tokens_cached += mt->tokens_cached;
            }
        }
        bool g_ctx_estimated = false;
        int64_t g_ctx_tokens = edc_context_group_ctx_tokens(g, &g_ctx_estimated);
        cJSON_AddNumberToObject(gj, "msg_count", (double)g_msg_count);
        cJSON_AddNumberToObject(gj, "tokens_total", (double)g_tokens_total);
        cJSON_AddNumberToObject(gj, "tokens_prompt", (double)g_tokens_prompt);
        cJSON_AddNumberToObject(gj, "tokens_completion", (double)g_tokens_completion);
        cJSON_AddNumberToObject(gj, "tokens_cached", (double)g_tokens_cached);
        cJSON_AddNumberToObject(gj, "ctx_tokens", (double)g_ctx_tokens);
        cJSON_AddBoolToObject(gj, "ctx_estimated", g_ctx_estimated);

        cJSON *tasks = cJSON_AddArrayToObject(gj, "tasks");
        struct edc_task *t;
        LL_FOREACH2(g->members, t, group_next)
        {
            cJSON *tj = cJSON_CreateObject();
            cJSON_AddStringToObject(tj, "id", edc_id_str(t->task_id));
            cJSON_AddStringToObject(tj, "state", edc_task_state_str(t));
            cJSON_AddStringToObject(tj, "end", edc_task_end_name(t->end));
            cJSON_AddBoolToObject(tj, "leader", t->is_group_leader);
            cJSON_AddBoolToObject(tj, "active", sess->active_task == t);
            cJSON_AddStringToObject(tj, "desc", t->description ? t->description : "");
            cJSON_AddStringToObject(tj, "input", t->raw_input ? t->raw_input : "");
            cJSON *task_payload = edc_task_user_payload(t);
            if (task_payload)
                cJSON_AddItemToObject(tj, "payload", task_payload);
            cJSON_AddNumberToObject(tj, "tokens_prompt", (double)t->tokens_prompt);
            cJSON_AddNumberToObject(tj, "tokens_completion", (double)t->tokens_completion);
            cJSON_AddNumberToObject(tj, "tokens_total", (double)t->tokens_total);
            cJSON_AddNumberToObject(tj, "tokens_cached", (double)t->tokens_cached);
            if (t->todos && cJSON_GetArraySize(t->todos) > 0)
                cJSON_AddItemToObject(tj, "todos", cJSON_Duplicate(t->todos, 1));
            cJSON_AddItemToArray(tasks, tj);
        }

        cJSON_AddItemToArray(groups, gj);
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json)
        return;

    sds out = sdsnew(json);
    cJSON_free(json);

    sched_trace_snapshot(reason, out);

    if (sched->snapshot_reply)
        sched->snapshot_reply(sched, out);
    else
        sdsfree(out);
}

static void sched_handle_pull_chat_bubble_page(struct edc_scheduler *sched, const char *request_json)
{
    if (!sched || !request_json || !*request_json)
        return;
    cJSON *root = cJSON_Parse(request_json);
    if (!root)
        return;
    const cJSON *sid = cJSON_GetObjectItem(root, "session_id");
    const cJSON *before = cJSON_GetObjectItem(root, "before_seq");
    const cJSON *limit = cJSON_GetObjectItem(root, "limit");
    if (!cJSON_IsString(sid) || !sid->valuestring || !*sid->valuestring ||
        !cJSON_IsNumber(before) || !cJSON_IsNumber(limit) || limit->valueint <= 0)
    {
        cJSON_Delete(root);
        return;
    }
    char session_id[256];
    snprintf(session_id, sizeof(session_id), "%s", sid->valuestring);
    const double raw_before = before->valuedouble;
    const int64_t requested_before = (raw_before > 0 && raw_before < 9.0e18) ? (int64_t)raw_before : 0;
    const int64_t before_seq = requested_before > 0 ? requested_before : INT64_MAX;
    const int want = limit->valueint;

    struct edc_chat_bubble_row *rows = NULL;
    int n = 0;
    const bool ok = edc_chat_bubble_page(session_id, before_seq, want + 1, &rows, &n);
    if (!ok)
    {
        cJSON_Delete(root);
        return;
    }
    const bool has_more = n > want;
    const int send_n = has_more ? want : n;

    cJSON *reply = cJSON_CreateObject();
    cJSON_AddStringToObject(reply, "session_id", session_id);
    cJSON_AddNumberToObject(reply, "before_seq", (double)requested_before);
    cJSON_AddBoolToObject(reply, "has_more", has_more);
    cJSON *arr = cJSON_AddArrayToObject(reply, "rows");
    const int first = has_more ? 1 : 0;
    for (int i = first; i < first + send_n; i++)
    {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "seq", (double)rows[i].seq);
        cJSON_AddStringToObject(item, "kind", rows[i].kind ? rows[i].kind : "");
        cJSON_AddNumberToObject(item, "render_pref", rows[i].render_pref);
        cJSON_AddStringToObject(item, "task_id", rows[i].task_id ? rows[i].task_id : "");
        cJSON_AddStringToObject(item, "header", rows[i].header ? rows[i].header : "");
        cJSON_AddStringToObject(item, "content", rows[i].content ? rows[i].content : "");
        cJSON_AddStringToObject(item, "highlight_lang", rows[i].highlight_lang ? rows[i].highlight_lang : "");
        cJSON_AddItemToArray(arr, item);
    }
    edc_chat_bubble_rows_free(rows, n);
    cJSON_Delete(root);

    char *printed = cJSON_PrintUnformatted(reply);
    cJSON_Delete(reply);
    if (!printed)
        return;
    sds payload = sdsnew(printed);
    cJSON_free(printed);
    if (sched->chat_bubble_page_reply)
        sched->chat_bubble_page_reply(sched, session_id, payload);
    else
        sdsfree(payload);
}

/* Is any task in this session currently running (LLM generating / tool in flight)? Uses the
 * in-memory tree, which is authoritative on this thread; a session that was never activated this
 * run has no loaded groups and is therefore idle. */
static bool sched_session_running(struct edc_scheduler *sched, int64_t session_id)
{
    if (!sched || !sched->sessions || session_id <= 0)
        return false;
    char idbuf[32];
    snprintf(idbuf, sizeof idbuf, "%" PRId64, session_id);
    struct edc_session *s = edc_session_manager_find(sched->sessions, idbuf);
    if (!s)
        return false;
    struct edc_task_group *g;
    DL_FOREACH(s->groups, g)
    {
        struct edc_task *t;
        LL_FOREACH2(g->members, t, group_next)
            if (edc_task_is_running(t))
                return true;
    }
    return false;
}

/* v23/v24: answer the UI's request for the open-session tab strip. The store read happens
 * here on the scheduler thread (store invariant); the payload is a JSON array of
 * {session_id,name,is_active,busy}. */
static void sched_handle_pull_session_tabs(struct edc_scheduler *sched)
{
    if (!sched || !sched->session_tabs_reply)
        return;

    cJSON *reply = cJSON_CreateArray();
    if (!reply)
        return;
    struct edc_session_row *rows = NULL;
    int n = 0;
    if (edc_state_store_list_open_sessions(&rows, &n))
    {
        for (int i = 0; i < n; i++)
        {
            cJSON *item = cJSON_CreateObject();
            if (!item)
                continue;
            char idbuf[32];
            snprintf(idbuf, sizeof idbuf, "%" PRId64, rows[i].session_id);
            cJSON_AddStringToObject(item, "session_id", idbuf);
            cJSON_AddStringToObject(item, "name", rows[i].name ? rows[i].name : "");
            cJSON_AddBoolToObject(item, "is_active", rows[i].is_active);
            cJSON_AddBoolToObject(item, "busy", sched_session_running(sched, rows[i].session_id));
            cJSON_AddItemToArray(reply, item);
        }
        edc_session_rows_free(rows, n);
    }
    char *printed = cJSON_PrintUnformatted(reply);
    cJSON_Delete(reply);
    if (!printed)
        return;
    sds payload = sdsnew(printed);
    cJSON_free(printed);
    sched->session_tabs_reply(sched, payload);
}

void edc_scheduler_actor_handler(edc_actor_t *actor, edc_actor_msg_t *msg)
{
    struct edc_scheduler *sched = actor->state;
    if (!sched || !msg)
        return;

    switch (msg->type)
    {
    case BC_ACTOR_MSG_CHANNEL_RECV:
        sched_handle_input(sched, msg);
        break;
    case BC_ACTOR_MSG_LLM_RESPONSE:
        sched_handle_llm_resp(sched, msg);
        break;
    case BC_ACTOR_MSG_TOOL_RESPONSE:
        sched_handle_tool_resp(sched, msg);
        break;
    case BC_ACTOR_MSG_TOOL_STARTED:
        sched_handle_tool_started(sched, msg);
        break;
    case BC_ACTOR_MSG_TOOL_EMIT:
        sched_handle_tool_emit(sched, msg);
        break;
    case BC_ACTOR_MSG_SERVICE_PUMP:
        edc_services_pump(sched, sched->self && sched->self->loop ? uv_now(sched->self->loop) : 0);
        break;
    case BC_ACTOR_MSG_TASK_SNAPSHOT:
        sched_handle_pull_snapshot(sched, (const char *)msg->data);
        break;
    case BC_ACTOR_MSG_MESSAGE_PAYLOAD:
        sched_handle_pull_message_payload(sched, (const char *)msg->data);
        break;
    case BC_ACTOR_MSG_CHAT_BUBBLE_PAGE:
        sched_handle_pull_chat_bubble_page(sched, (const char *)msg->data);
        break;
    case BC_ACTOR_MSG_SESSION_TABS:
        sched_handle_pull_session_tabs(sched);
        break;
    case BC_ACTOR_MSG_APP_OP:
        /* data is owned by the app port; it consumes/frees the op. Do not let
         * edc_actor_msg_free free it again: detach it first. */
        if (sched->app_op)
            sched->app_op(sched, msg->data);
        msg->data = NULL;
        break;
    default:
        break;
    }

    edc_scheduler_schedule(sched);

    sched_drain_dirty(sched);

    edc_actor_msg_free(msg);
}

static void history_append_messages(const struct edc_task *task, cJSON *messages)
{
    for (size_t i = task->turns.head; i < task->turns.tail; i++)
    {
        const struct edc_turn *turn = (const struct edc_turn *)task->turns.data[i];
        cJSON *arr = edc_turn_msgs(turn, 0, turn->msg_count);
        if (!arr)
            continue;
        while (cJSON_GetArraySize(arr) > 0)
            cJSON_AddItemToArray(messages, cJSON_DetachItemFromArray(arr, 0));
        cJSON_Delete(arr);
    }
}

static cJSON *history_task_block(const struct edc_task *task)
{
    cJSON *block = cJSON_CreateObject();
    cJSON_AddStringToObject(block, "id", edc_id_str(task->task_id));
    cJSON_AddStringToObject(block, "input", task->raw_input ? task->raw_input : "");
    history_append_messages(task, cJSON_AddArrayToObject(block, "messages"));
    return block;
}

char *edc_scheduler_task_history_json(struct edc_scheduler *sched, struct edc_session *session,
                                      int64_t group_id, int64_t task_id)
{
    if (!sched || !session || (!group_id && !task_id))
        return NULL;

    struct edc_task_group *g = NULL;
    if (group_id > 0)
    {
        DL_FOREACH(session->groups, g)
        {
            if (group_id > 0 && g->group_id != group_id)
                continue;
            cJSON *root = cJSON_CreateObject();
            cJSON_AddStringToObject(root, "kind", "group");
            cJSON_AddStringToObject(root, "id", edc_id_str(group_id));
            cJSON *blocks = cJSON_AddArrayToObject(root, "tasks");
            struct edc_task *t = NULL;
            LL_FOREACH2(g->members, t, group_next)
                cJSON_AddItemToArray(blocks, history_task_block(t));
            char *out = cJSON_PrintUnformatted(root);
            cJSON_Delete(root);
            return out;
        }
        return NULL;
    }

    struct edc_task *t = edc_scheduler_find_task_by_id(sched, session, task_id);
    if (!t)
        return NULL;
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "kind", "task");
    cJSON_AddStringToObject(root, "id", edc_id_str(t->task_id));
    cJSON_AddStringToObject(root, "input", t->raw_input ? t->raw_input : "");
    history_append_messages(t, cJSON_AddArrayToObject(root, "messages"));
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}
