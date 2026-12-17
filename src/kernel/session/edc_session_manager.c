#include "edc_session_manager.h"
#include "edc_compat.h"
#include "edc_config.h"
#include "edc_datetime_utils.h"
#include "edc_file_utils.h"
#include "edc_session.h"
#include "edc_state_store.h"
#include "edc_task.h"
#include "edc_task_group.h"
#include "log.h"
#include "sds.h"
#include "uthash.h"
#include "utlist_fix.h"
#include <dirent.h>
#include <inttypes.h>
#include <errno.h>
#include <string.h>

static sds edc_sm_gen_session_name(struct edc_session_manager *sm)
{
    int max_n = 0;
    for (int i = 0; i < sm->session_count; i++)
    {
        const char *name = edc_session_get_name(sm->sessions[i]);
        if (name && strncmp(name, "Session ", 8) == 0)
        {
            int n = atoi(name + 8);
            if (n > max_n)
                max_n = n;
        }
    }
    return sdscatprintf(sdsempty(), "Session %d", max_n + 1);
}

/* Persist which session is active; called at every point that moves it. Without a store (a
 * hand-built test manager) this is memory only. */
static void edc_sm_persist_active(struct edc_session_manager *sm)
{
    if (!sm || sm->active_index < 0 || sm->active_index >= sm->session_count)
        return;
    struct edc_session *s = sm->sessions[sm->active_index];
    if (!s || s->session_id <= 0)
        return;
    if (!edc_state_store_open(sm->config))
        return;
    edc_state_store_set_active_session(s->session_id);
}

bool edc_session_manager_load(struct edc_session_manager *sm)
{
    if (!sm)
        return false;

    if (!edc_state_store_open(sm->config))
    {
        log_error("session manager: cannot open the state store at %s",
                  sm->config && sm->config->workspace ? sm->config->workspace : "?");
        return false;
    }

    struct edc_session_row *rows = NULL;
    int n = 0;
    /* v23: only open sessions become tabs. Closed sessions keep their data in the store and can
     * be reopened with /session open (or the B-scheme /session switch). */
    if (!edc_state_store_list_open_sessions(&rows, &n))
    {
        log_error("session manager: cannot read the session list");
        return false;
    }

    if (n == 0)
    {
        /* Either a genuinely fresh workspace, or a store whose sessions were all closed (should
         * not happen: close() refuses the last tab). In both cases ensure one open session. On a
         * fresh store create() allocates the default; on a store with closed rows, open the
         * most recent one so the user is never stranded with zero tabs. */
        edc_session_rows_free(rows, 0);
        struct edc_session_row *all = NULL;
        int all_n = 0;
        if (edc_state_store_list_sessions(&all, &all_n) && all_n > 0)
        {
            int64_t newest = all[0].session_id;
            uint64_t newest_active = all[0].last_active;
            for (int i = 1; i < all_n; i++)
                if (all[i].last_active >= newest_active)
                {
                    newest = all[i].session_id;
                    newest_active = all[i].last_active;
                }
            edc_session_rows_free(all, all_n);
            edc_state_store_set_active_session(newest);
            edc_state_store_set_session_open(newest, true);
            if (!edc_state_store_list_open_sessions(&rows, &n))
                return false;
        }
        else
        {
            edc_session_rows_free(all, all_n);
            struct edc_session *def = edc_session_manager_create(sm, "default");
            if (!def)
                return false;
            sm->active_index = 0;
            edc_sm_persist_active(sm);
            return true;
        }
    }

    sm->sessions = g_new0(struct edc_session *, n);
    sm->session_count = n;
    int active_idx = -1;
    for (int i = 0; i < n; i++)
    {
        char idbuf[32];
        snprintf(idbuf, sizeof(idbuf), "%" PRId64, rows[i].session_id);
        struct edc_session *s = edc_session_new(sm->config, rows[i].session_id,
                                                rows[i].name && *rows[i].name ? rows[i].name : idbuf);
        if (!s)
        {
            edc_session_rows_free(rows, n);
            return false;
        }
        s->created_at = rows[i].created_at;
        s->last_active = rows[i].last_active;
        sm->sessions[i] = s;
        if (rows[i].is_active)
            active_idx = i;
    }
    edc_session_rows_free(rows, n);

    if (active_idx < 0)
        active_idx = n - 1;
    sm->active_index = active_idx;
    edc_sm_persist_active(sm);

    return true;
}

struct edc_session_manager *edc_session_manager_new(struct edc_config *config)
{
    struct edc_session_manager *sm = g_new0(struct edc_session_manager, 1);
    sm->config = config;
    sm->active_index = -1;
    sm->sessions_dir = sdsnew(config->workspace);

    if (!edc_session_manager_load(sm))
    {
        edc_session_manager_free(sm);
        return NULL;
    }

    struct edc_session *active = edc_session_manager_get_active(sm);
    if (active)
    {
        active->last_active = (uint64_t)edc_datetime_now();
    }

    return sm;
}

void edc_session_manager_free(struct edc_session_manager *sm)
{
    if (!sm)
        return;

    edc_session_manager_save_all(sm);

    for (int i = 0; i < sm->session_count; i++)
        edc_session_free(sm->sessions[i]);

    free(sm->sessions);
    sdsfree(sm->sessions_dir);
    free(sm);
}

struct edc_session *edc_session_manager_get_active(struct edc_session_manager *sm)
{
    if (!sm || sm->active_index < 0 || sm->active_index >= sm->session_count)
        return NULL;
    return sm->sessions[sm->active_index];
}

/* Does the text the user typed spell the session with this id? An id's text form is its integer and
 * that is the only form recognised; the old "s13" spelling deliberately falls through to the name
 * comparison -- tolerating an input format is only free while something still produces it. */
static bool edc_sm_id_matches(int64_t session_id, const char *typed)
{
    if (!typed || !*typed || session_id <= 0)
        return false;
    char *end = NULL;
    const int64_t v = strtoll(typed, &end, 10);
    return end != typed && end && *end == '\0' && v == session_id;
}

struct edc_session *edc_session_manager_find(struct edc_session_manager *sm, const char *name_or_id)
{
    if (!sm || !name_or_id)
        return NULL;
    for (int i = 0; i < sm->session_count; i++)
    {
        struct edc_session *s = sm->sessions[i];
        if (edc_sm_id_matches(s->session_id, name_or_id))
            return s;
        if (s->name && strcmp(s->name, name_or_id) == 0)
            return s;
    }
    return NULL;
}

/* Exact NAME lookup -- unlike find(), this never interprets the argument as an id. Names must be
 * unique because find/switch/remove all resolve by name; two sessions sharing one would make those
 * commands ambiguous. Creation and rename both use this to refuse a clash. */
struct edc_session *edc_session_manager_find_by_name(struct edc_session_manager *sm, const char *name)
{
    if (!sm || !name || !*name)
        return NULL;
    for (int i = 0; i < sm->session_count; i++)
    {
        struct edc_session *s = sm->sessions[i];
        if (s && s->name && strcmp(s->name, name) == 0)
            return s;
    }
    return NULL;
}

int edc_session_manager_index_of(struct edc_session_manager *sm, const char *name_or_id)
{
    if (!sm || !name_or_id)
        return -1;
    for (int i = 0; i < sm->session_count; i++)
    {
        struct edc_session *s = sm->sessions[i];
        if (edc_sm_id_matches(s->session_id, name_or_id))
            return i;
        if (s->name && strcmp(s->name, name_or_id) == 0)
            return i;
    }
    return -1;
}

struct edc_task *edc_session_manager_find_task_any(struct edc_session_manager *sm, int64_t task_id,
                                                   struct edc_session **owner_out)
{
    if (owner_out)
        *owner_out = NULL;
    if (!sm || !task_id)
        return NULL;

    for (int i = 0; i < sm->session_count; i++)
    {
        struct edc_session *s = sm->sessions[i];
        if (!s)
            continue;
        struct edc_task *t = edc_session_find_task(s, task_id);
        if (t)
        {
            if (owner_out)
                *owner_out = s;
            return t;
        }
    }
    return NULL;
}

void edc_session_manager_foreach_task(struct edc_session_manager *sm, edc_session_task_visit_fn cb, void *ctx)
{
    if (!sm || !cb)
        return;

    for (int i = 0; i < sm->session_count; i++)
    {
        struct edc_session *s = sm->sessions[i];
        if (!s)
            continue;
        struct edc_task_group *group;
        DL_FOREACH(s->groups, group)
        {
            struct edc_task *t;
            LL_FOREACH2(group->members, t, group_next)
            cb(ctx, t);
        }
    }
}

void edc_session_manager_reset_task_index(struct edc_session_manager *sm)
{
    (void)sm;
}

struct edc_session *edc_session_manager_session_for_task(struct edc_session_manager *sm, int64_t task_id)
{
    if (!sm || task_id <= 0)
        return NULL;

    for (int i = 0; i < sm->session_count; i++)
    {
        struct edc_session *s = sm->sessions[i];
        if (!s)
            continue;
        if (edc_session_find_task(s, task_id))
            return s;
    }

    char *owner = edc_state_store_session_for_task(task_id);
    if (!owner)
        return NULL;
    struct edc_session *found = edc_session_manager_find(sm, owner);
    free(owner);
    return found;
}

struct edc_session *edc_session_manager_create(struct edc_session_manager *sm, const char *name)
{
    return edc_session_manager_create_ex(sm, name, NULL);
}

struct edc_session *edc_session_manager_create_ex(struct edc_session_manager *sm, const char *name, const char *workdir)
{
    if (!sm)
        return NULL;

    sds sname = (name && strlen(name) > 0) ? sdsnew(name) : edc_sm_gen_session_name(sm);

    /* Names are the handle switch/remove/rename resolve by, so they must be unique. Refuse a
     * duplicate BEFORE allocating a row or workdir, leaving the manager untouched on failure. */
    if (edc_session_manager_find_by_name(sm, sname))
    {
        log_error("session create: a session named '%s' already exists", sname);
        sdsfree(sname);
        return NULL;
    }

    int64_t id = 0;
    bool allocated = false;
    for (int attempt = 0; attempt < 1024 && !allocated; attempt++)
    {
        if (!edc_state_store_insert_session_new(sname, &id))
        {
            log_error("session create: the store could not allocate a session id");
            sdsfree(sname);
            return NULL;
        }
        sds dir = edc_session_dir_name(id);
        sds path = edc_path_join(sm->config->workspace, dir, NULL);
        const bool taken = edc_file_exists(path);
        sdsfree(path);
        sdsfree(dir);
        if (!taken)
        {
            allocated = true;
            break;
        }
        edc_state_store_delete_session(id);
        log_info("session create: id %" PRId64 " is taken by an existing directory, trying the next",
                 (int64_t)id);
    }
    if (!allocated)
    {
        log_error("session create: could not find a free session id");
        sdsfree(sname);
        return NULL;
    }

    sds default_wd = (!workdir || !workdir[0]) ? edc_cwd() : NULL;
    if (default_wd)
        workdir = default_wd;

    struct edc_session *s = edc_session_new_with_workdir(sm->config, id, sname, workdir);
    sdsfree(default_wd);
    sdsfree(sname);

    if (!s)
        return NULL;

    int new_count = sm->session_count + 1;
    struct edc_session **new_arr = g_new0(struct edc_session *, new_count);
    if (sm->sessions && sm->session_count > 0)
        memcpy(new_arr, sm->sessions, (size_t)sm->session_count * sizeof(struct edc_session *));
    new_arr[sm->session_count] = s;
    free(sm->sessions);
    sm->sessions = new_arr;
    sm->session_count = new_count;
    sm->active_index = sm->session_count - 1;

    s->last_active = (uint64_t)edc_datetime_now();

    edc_state_store_ensure_session(s->session_id, s->name, s->created_at);
    edc_sm_persist_active(sm);
    log_info("created session: id=%s name=%s", edc_id_str(s->session_id), s->name);
    return s;
}

struct edc_session *edc_session_manager_open(struct edc_session_manager *sm, const char *name_or_id)
{
    if (!sm || !name_or_id)
        return NULL;

    /* Already an open tab: nothing to do. */
    struct edc_session *existing = edc_session_manager_find(sm, name_or_id);
    if (existing)
        return existing;

    /* Not a tab: look in the store for a closed session with this name or numeric id. */
    struct edc_session_row *rows = NULL;
    int n = 0;
    if (!edc_state_store_list_sessions(&rows, &n))
        return NULL;
    struct edc_session_row *hit = NULL;
    char idbuf[32];
    for (int i = 0; i < n; i++)
    {
        snprintf(idbuf, sizeof(idbuf), "%" PRId64, rows[i].session_id);
        if (strcmp(rows[i].name, name_or_id) == 0 || strcmp(idbuf, name_or_id) == 0)
        {
            hit = &rows[i];
            break;
        }
    }
    if (!hit)
    {
        edc_session_rows_free(rows, n);
        return NULL;
    }
    const int64_t id = hit->session_id;
    sds name = sdsnew(hit->name);
    edc_session_rows_free(rows, n);

    if (!edc_state_store_set_session_open(id, true))
    {
        sdsfree(name);
        return NULL;
    }

    struct edc_session *s = edc_session_new(sm->config, id, name);
    sdsfree(name);
    if (!s)
        return NULL;

    int new_count = sm->session_count + 1;
    struct edc_session **new_arr = g_new0(struct edc_session *, new_count);
    if (sm->sessions && sm->session_count > 0)
        memcpy(new_arr, sm->sessions, (size_t)sm->session_count * sizeof(struct edc_session *));
    new_arr[sm->session_count] = s;
    free(sm->sessions);
    sm->sessions = new_arr;
    sm->session_count = new_count;
    edc_session_manager_reset_task_index(sm);
    log_info("opened session tab: id=%s name=%s", edc_id_str(id), s->name);
    return s;
}

bool edc_session_manager_close(struct edc_session_manager *sm, const char *name_or_id)
{
    if (!sm || !name_or_id)
        return false;
    if (sm->session_count <= 1)
    {
        log_error("cannot close the last session tab");
        return false;
    }

    int idx = edc_session_manager_index_of(sm, name_or_id);
    if (idx < 0)
    {
        log_error("session not found: %s", name_or_id);
        return false;
    }

    struct edc_session *to_close = sm->sessions[idx];
    /* Persist this session's in-memory state before dropping the tab, so reopening restores it. */
    edc_session_save_state_tagged(to_close, NULL, "sm:close");
    if (!edc_state_store_set_session_open(to_close->session_id, false))
    {
        log_warn("session close: could not mark session %s closed in the store",
                 edc_id_str(to_close->session_id));
        return false;
    }

    /* Adjust the active tab: closing the active one selects its neighbour. */
    const bool was_active = (idx == sm->active_index);
    int new_count = sm->session_count - 1;
    struct edc_session **new_arr = g_new0(struct edc_session *, new_count);
    int write = 0;
    for (int i = 0; i < sm->session_count; i++)
        if (i != idx)
            new_arr[write++] = sm->sessions[i];
    free(sm->sessions);
    sm->sessions = new_arr;
    sm->session_count = new_count;
    if (idx < sm->active_index)
        sm->active_index--;
    if (sm->active_index >= sm->session_count)
        sm->active_index = sm->session_count - 1;
    if (sm->active_index < 0)
        sm->active_index = 0;

    edc_session_free(to_close);
    edc_session_manager_reset_task_index(sm);
    if (was_active)
        edc_sm_persist_active(sm);
    log_info("closed session tab: %s (data preserved)", name_or_id);
    return true;
}

bool edc_session_manager_switch(struct edc_session_manager *sm, const char *name_or_id)
{
    if (!sm || !name_or_id)
        return false;

    int idx = edc_session_manager_index_of(sm, name_or_id);
    if (idx < 0)
    {
        /* B scheme: not among the open tabs. If the session exists in the store but was closed,
         * reopen it (adds a tab) and then switch to it. Only a name/id absent from BOTH the tabs
         * and the store is a genuine "not found". */
        if (!edc_session_manager_open(sm, name_or_id))
        {
            log_error("session not found: %s", name_or_id);
            return false;
        }
        idx = edc_session_manager_index_of(sm, name_or_id);
        if (idx < 0)
            return false;
    }

    if (idx == sm->active_index)
    {
        log_info("already on session: %s", name_or_id);
        return true;
    }

    struct edc_session *old = edc_session_manager_get_active(sm);
    if (old)
    {
        old->last_active = (uint64_t)edc_datetime_now();
    }

    sm->active_index = idx;
    struct edc_session *new_sess = sm->sessions[idx];

    new_sess->last_active = (uint64_t)edc_datetime_now();

    edc_sm_persist_active(sm);
    log_info("switched to session: id=%s name=%s", edc_id_str(new_sess->session_id), new_sess->name);
    return true;
}

bool edc_session_manager_stop(struct edc_session_manager *sm, const char *name_or_id)
{
    if (!sm || !name_or_id)
        return false;
    if (sm->session_count <= 1)
    {
        log_error("cannot stop the last session");
        return false;
    }

    int idx = edc_session_manager_index_of(sm, name_or_id);
    if (idx < 0)
    {
        log_error("session not found: %s", name_or_id);
        return false;
    }

    struct edc_session *to_stop = sm->sessions[idx];

    if (to_stop->state_loaded)
        edc_session_save_state_tagged(to_stop, NULL, "sm:stop");

    int new_count = sm->session_count - 1;
    struct edc_session **new_arr = g_new0(struct edc_session *, new_count);
    int write = 0;
    for (int i = 0; i < sm->session_count; i++)
    {
        if (i != idx)
            new_arr[write++] = sm->sessions[i];
    }
    free(sm->sessions);
    sm->sessions = new_arr;
    sm->session_count = new_count;

    if (sm->active_index >= idx)
        sm->active_index--;
    if (sm->active_index < 0)
        sm->active_index = 0;
    if (sm->active_index >= sm->session_count)
        sm->active_index = sm->session_count - 1;

    /* The session is being removed for good, not just switched away from. Drop its row from
     * the state store too: ON DELETE CASCADE takes its groups/tasks/messages with it. Without
     * this the row survives and edc_session_manager_load() recreates the tab on next start.
     * Do it BEFORE freeing (we still need the id) and AFTER the save above (so we never write
     * the removed session back via ensure_session on a later flush). */
    if (to_stop->session_id > 0 && !edc_state_store_delete_session(to_stop->session_id))
        log_warn("session remove: could not delete session %s from the state store",
                 edc_id_str(to_stop->session_id));

    log_info("stopped session: id=%s name=%s", edc_id_str(to_stop->session_id), to_stop->name);
    edc_session_free(to_stop);

    struct edc_session *active = edc_session_manager_get_active(sm);
    if (active)
    {
        active->last_active = (uint64_t)edc_datetime_now();
    }

    edc_sm_persist_active(sm);
    return true;
}

bool edc_session_manager_rename(struct edc_session_manager *sm, const char *name_or_id, const char *new_name)
{
    if (!sm || !name_or_id || !new_name || strlen(new_name) == 0)
        return false;

    struct edc_session *s = edc_session_manager_find(sm, name_or_id);
    if (!s)
    {
        log_error("session not found: %s", name_or_id);
        return false;
    }

    /* Renaming onto another session's name would make that name ambiguous for find/switch.
     * Renaming to the session's own name is a harmless no-op, so allow that one case. */
    struct edc_session *clash = edc_session_manager_find_by_name(sm, new_name);
    if (clash && clash != s)
    {
        log_error("session rename: a session named '%s' already exists", new_name);
        return false;
    }

    sdsfree(s->name);
    s->name = sdsnew(new_name);

    edc_state_store_ensure_session(s->session_id, s->name, s->created_at);
    log_info("renamed session %s to %s", edc_id_str(s->session_id), new_name);
    return true;
}

sds edc_session_manager_list(struct edc_session_manager *sm)
{
    if (!sm)
        return sdsnew("**Sessions** — none.");

    /* List from the STORE, not the in-memory tab strip. Since v23 only open sessions are loaded
     * into sm->sessions, iterating that array would hide every closed session -- and the user
     * could not discover what to /session open. The store is the authoritative full set. */
    struct edc_session_row *rows = NULL;
    int n = 0;
    if (!edc_state_store_list_sessions(&rows, &n))
        return sdsnew("**Sessions** — could not read the session list.");

    sds result = sdscatprintf(sdsempty(), "## Sessions (%d)\n\n", n);
    for (int i = 0; i < n; i++)
    {
        const struct edc_session_row *row = &rows[i];
        /* Counts always come from the store: an open session may not have its tree loaded yet,
         * and a closed one has no in-memory shell at all. */
        size_t msg_count = 0;
        if (!edc_state_store_session_message_count(row->session_id, &msg_count))
            msg_count = 0;

        /* Mark current (the active/open tab) and closed (a tab the user can reopen). */
        sds markers = sdsempty();
        if (row->is_active)
            markers = sdscat(markers, " · **current**");
        if (!row->is_open)
            markers = sdscat(markers, " · _closed_ (open with `/session open`)");
        result = sdscatprintf(result, "- `[%s]` **%s**%s\n", edc_id_str(row->session_id),
                              row->name && *row->name ? row->name : "(unnamed)", markers);
        sdsfree(markers);

        sds created = row->created_at ? edc_datetime_format((time_t)row->created_at) : NULL;
        result = sdscatprintf(result, "  - messages: %zu · created: %s\n", msg_count,
                              created ? created : "unknown");
        sdsfree(created);
    }
    if (n == 0)
        result = sdscat(result, "_No sessions._\n");

    edc_session_rows_free(rows, n);
    return result;
}

void edc_session_manager_save_all(struct edc_session_manager *sm)
{
    if (!sm)
        return;

    edc_sm_persist_active(sm);
}

void edc_session_manager_save_loaded_states(struct edc_session_manager *sm, struct edc_scheduler *sched)
{
    if (!sm)
        return;

    for (int i = 0; i < sm->session_count; i++)
    {
        struct edc_session *s = sm->sessions[i];
        if (!s || !s->state_loaded)
            continue;
        edc_session_save_state_tagged(s, sched, "sm:save-loaded");
    }
}
