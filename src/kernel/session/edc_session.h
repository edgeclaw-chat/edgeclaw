#ifndef __BC_SESSION_H__
#define __BC_SESSION_H__

#include "edc_error.h"
#include "sds.h"
#include <stdint.h>
#include <cJSON.h>
#include <stdbool.h>

struct edc_config;
struct edc_session_memory;
struct edc_turn;

struct edc_timestamp_node
{
    sds ts;
    struct edc_timestamp_node *prev, *next;
};

struct edc_task;
struct edc_task_group;

struct edc_session
{
    int64_t session_id;   /* the sessions table key, assigned by the DB (0 = not assigned yet) */
    char *name;
    uint64_t created_at;  /* unix seconds, the ONE representation (DB, disk and memory alike) */
    uint64_t last_active;

    struct edc_task_group *groups; /* doubly-linked list, the only representation of task state */
    struct edc_task *active_task;  /* the active task within the foreground group */

    /* This session's own foreground group (owner info, like group->session): it travels with the
     * session across switches, so a background session's persist brings back the right id. */
    struct edc_task_group *foreground_group;

    /* Whether the in-memory tree is ready. First activation reads the rows once; after that this
     * tree is the working copy and a switch back must NOT load again (that would rebuild live
     * objects from the DB and discard unsaved changes). */
    bool state_loaded;

    /* Set when the session HAS rows but they could not be read (version mismatch, corrupt page,
     * SQL error). While set, this process REFUSES to persist -- otherwise the half-built shell
     * would be flushed over the real rows, turning a recoverable database into a plausibly-shaped
     * empty one. */
    bool state_quarantined;

    bool legacy_state_warned; /* the leftover session.json was reported once, not per tool call */

    struct edc_config *config;

    struct edc_session_memory *memo; /* L2; never NULL, built at construction */

    sds history_dir; /* workspace/<session_id> */

    sds last_local_cmd; /* the last `!cmd` (for `!!`); in memory only, not session state */

    /* Bound working directory (absolute realpath). NULL = unset, fall back to the launch directory
     * (config->sandbox_root_real). exec_shell's cwd, the fs tools' relative paths and {{cwd}} all
     * use it. */
    sds workdir;

    /* The session's decision about loading project-level MCP config from |workdir|. NULL/empty =
     * undecided; otherwise a compact JSON object keyed by tool id, e.g.
     * {"edgeclaw":true,"pi":false}. Persisted in sessions.project_mcp_decision; owned here. */
    sds project_mcp_decision;

    uint32_t next_completion_seq; /* completion-order counter, starts at 1 */
};

extern struct edc_session *edc_session_new(struct edc_config *config, int64_t session_id, const char *name);

/* |workdir| is resolved with realpath() and must name an existing directory; NULL/empty keeps the
 * default. A |workdir| that is given but unusable FAILS creation rather than silently binding the
 * default. */
extern struct edc_session *edc_session_new_with_workdir(struct edc_config *config, int64_t session_id,
                                                        const char *name, const char *workdir);

/* The id's text form, without the workspace prefix. There is deliberately ONE text form for an id:
 * prefixed session ids beside bare task ids made "which renderer is right here?" a question a
 * developer had to remember, and getting it wrong compiled cleanly and wrote a transcript into a
 * directory that did not exist. Caller frees. */
extern sds edc_session_dir_name(int64_t session_id);

extern const char *edc_session_get_workdir(struct edc_session *session);

/* The single place the "relative -> absolute, must exist" rule lives: absolute as-is, "~" expands
 * to home, anything else resolves against |base|. Returns a new sds, or NULL with |error| set
 * (empty, nonexistent, or not a directory). */
extern sds edc_session_resolve_workdir(const char *base, const char *workdir, EdcError **error);

/* Also grants read+write in the sandbox (edc_config_add_sandbox_rw). NULL/empty unbinds. On
 * failure |error| carries the reason and the binding is unchanged. */
extern bool edc_session_set_workdir(struct edc_session *session, const char *workdir, EdcError **error);

/* The project-MCP decision, owned by the session. Returns "" when undecided (never NULL). The
 * setter copies |json| (NULL/empty clears it back to undecided). */
extern const char *edc_session_get_project_mcp_decision(const struct edc_session *session);
extern void edc_session_set_project_mcp_decision(struct edc_session *session, const char *json);

extern void edc_session_free(struct edc_session *session);

extern sds edc_session_status_text(struct edc_session *session, bool is_current, const char *foreground_group_id);

extern void edc_session_reset(struct edc_session *session);

extern const char *edc_session_get_name(struct edc_session *session);

extern size_t edc_session_get_message_count(struct edc_session *session);

extern void edc_session_add_group(struct edc_session *session, struct edc_task_group *group);
extern void edc_session_remove_group(struct edc_session *session, struct edc_task_group *group);
extern struct edc_task_group *edc_session_find_group(struct edc_session *session, int64_t group_id);

/* The SYSTEM group, or NULL when there is none: it is created on demand and removed when its last
 * system task is reclaimed, so it may be absent at any moment. */
extern struct edc_task_group *edc_session_find_system_group(struct edc_session *session);

extern struct edc_task *edc_session_find_task(struct edc_session *session, int64_t task_id);

extern void edc_session_set_active_task(struct edc_session *session, struct edc_task *task);
extern struct edc_task *edc_session_get_active_task(struct edc_session *session);

struct edc_scheduler;

/* Only a session whose state was loaded this run may be saved (session->state_loaded): an unloaded
 * one is an id/name shell built from the sessions table, and writing it would clobber the newer
 * rows -- groups, tasks, and the bound working directory. */
extern bool edc_session_save_state(struct edc_session *session, struct edc_scheduler *sched);

extern bool edc_session_save_state_tagged(struct edc_session *session, struct edc_scheduler *sched,
                                          const char *tag);

extern bool edc_session_load_state(struct edc_session *session, struct edc_scheduler *sched);

#endif
