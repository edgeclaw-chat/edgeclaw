#ifndef EDC_STATE_STORE_H
#define EDC_STATE_STORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct cJSON;
#ifdef __cplusplus
extern "C"
{
#endif

struct edc_config;
struct cJSON;
struct edc_session;
struct edc_scheduler;

/* Session state, persisted in SQLite. THE INVARIANT: only the scheduler actor thread touches the
 * store. SQLite would tolerate more, but the in-memory session tree is not thread-safe and two
 * writers would diverge from it.
 *
 * Migrations run FORWARD, IN THE BINARY: checkpoint the WAL, copy the database aside, prove the
 * copy opens (quick_check), then commit each step together with its version stamp, so a crash can
 * only leave the file at a complete version. A database written by a NEWER build is refused -- the
 * message says "update EdgeClaw", never "delete the file". */

/* Schema version. Bump together with any DDL change. Deliberately a single number: there is
 * nothing to be compatible with. */
#define EDC_DB_VERSION 24

/* Open <workspace>/edgeclaw.db for the lifetime of the process. Refuses, logging why, when: the
 * database, its -wal or -shm is a symlink (the workspace is model-writable); the resolved file is
 * not inside the resolved workspace; another process holds the lock; the filesystem is not local
 * (SQLite locking is unreliable over NFS/SMB); or the file carries a newer EDC_DB_VERSION.
 * Idempotent: a second call on an open store returns true. */
bool edc_state_store_open(struct edc_config *cfg);

/* Read-only health probe, meant to be called BEFORE edc_state_store_open() so a damaged
 * database can be routed to recovery mode without ever opening the real file for writing.
 * Opens db_path with SQLITE_OPEN_READONLY (never CREATE), runs PRAGMA quick_check, and closes.
 * It never creates a file: a missing database is reported as EDC_STORE_MISSING.
 *
 * The classification is deliberately about RECOVERABILITY, not the exact SQLite error:
 *   EDC_STORE_OK       file opens and quick_check == "ok" (healthy, no recovery needed)
 *   EDC_STORE_MISSING  no file at db_path (first run; a fresh DB will be created normally)
 *   EDC_STORE_NOT_DB   header/magic gone -- "file is not a database" (page 1 wiped)
 *   EDC_STORE_CORRUPT  file is a DB but quick_check found corruption
 *   EDC_STORE_LOCKED   another process holds the lock (NOT a recovery case)
 *   EDC_STORE_ERROR    I/O, unknown, or could not be classified
 *
 * On any non-OK/MISSING result, a short human-readable reason is written to err (if given).
 * This function is safe to call while the store is closed; it uses its own short-lived
 * connection and does not touch the process-wide g_db. */
typedef enum
{
    EDC_STORE_OK = 0,
    EDC_STORE_MISSING,
    EDC_STORE_NOT_DB,
    EDC_STORE_CORRUPT,
    EDC_STORE_LOCKED,
    EDC_STORE_ERROR
} edc_store_health;

edc_store_health edc_state_store_probe(const char *db_path, char *err, size_t err_cap);

void edc_state_store_close(void);

bool edc_state_store_is_open(void);

/* The store's own connection, NULL when closed. The store holds the database exclusively, so this
 * is the only way to see the rows as they are on disk now.
 * READ-ONLY BY CONTRACT: do not sqlite3_close() it, do not write through it, do not change its
 * PRAGMAs -- the store owns the schema and the transaction boundaries. */
struct sqlite3 *edc_state_store_handle(void);

const char *edc_state_store_path(void);

struct edc_state_flush_cost
{
    int64_t io_bytes;
    int64_t rows;
};

bool edc_state_store_flush(struct edc_session *session, struct edc_scheduler *sched);

bool edc_state_store_flush_measured(struct edc_session *session, struct edc_scheduler *sched,
                                    struct edc_state_flush_cost *out);

bool edc_state_store_load(struct edc_session *session, struct edc_scheduler *sched);

char *edc_state_store_group_memory_load(int64_t session_id, int64_t group_id,
                                      uint64_t *out_created_at, uint64_t *out_updated_at,
                                      uint64_t *out_covers_to);
bool edc_state_store_group_memory_save(int64_t session_id, int64_t group_id, const char *body,
                                       uint64_t created_at, uint64_t updated_at, uint64_t covers_to);
char *edc_state_store_memo_detail_load(int64_t session_id, const char *entry_id);
bool edc_state_store_memo_detail_save(int64_t session_id, const char *entry_id, const char *detail);

bool edc_state_store_forget(int64_t session_id);

#define EDC_SESSION_ID_PLACEHOLDER (-1)

bool edc_state_ensure_turn(int64_t session_id, int64_t group_id, int64_t task_id,
                           int turn_ord);

/* Positional write: (task_id, turn_ord, msg_ord) is the key, so a replayed append overwrites
 * rather than duplicating. */
bool edc_msg_append(int64_t task_id, int turn_ord, int msg_ord, const struct cJSON *msg,
                    int64_t tokens);

struct cJSON *edc_msg_get(int64_t task_id, int turn_ord, int msg_ord);

int64_t edc_msg_turn_tokens_from(int64_t task_id, int turn_ord, int from);

/* Re-keys a turn's rows. Rebinding the turn without moving the rows would orphan the messages. */
bool edc_msg_turn_move(int64_t old_task, int old_ord, int64_t new_session,
                       int64_t new_group, int64_t new_task, int new_ord);

struct edc_msg_span
{
    struct cJSON **items;
    int n;
};
/* [from, to) in ONE query. A query result, not a cache: free it with cJSON_Delete. */
bool edc_msg_span_load(int64_t task_id, int turn_ord, int from, int to,
                       struct edc_msg_span *out);

char *edc_msg_user_payload_in_span(int64_t task_id, int turn_ord, int from, int to, bool *found);

struct edc_msg_ids
{
    char **ids;
    int64_t *tokens;
    int n;
};
/* Ids and token estimates only -- the rows stay in the store until a request actually sends them,
 * which is the difference between a history costing a pointer per message and one costing the
 * message. */
bool edc_msg_ids_for_turn(int64_t task_id, int turn_ord, int from, int to,
                          struct edc_msg_ids *out);
void edc_msg_ids_free(struct edc_msg_ids *s);

struct cJSON *edc_msg_get_by_id(const char *id);

struct cJSON *edc_msg_load_by_ids(const char *const *ids, int n);

int64_t edc_msg_tokens_by_ids(const char *const *ids, int n);

bool edc_msg_role_by_id(const char *id, char *buf, size_t n);

char *edc_state_store_session_for_task(int64_t task_id);

struct edc_session_row
{
    int64_t session_id;
    char *name;
    uint64_t created_at;
    uint64_t last_active;
    bool is_active;
    /* v23: whether the session occupies a tab. A closed session (0) keeps its data and can be
     * reopened; it is simply not loaded into the in-memory tab strip. */
    bool is_open;
};

bool edc_state_store_list_sessions(struct edc_session_row **out, int *n);
/* Only the rows with is_open=1 (the tabs). Same row shape and same free function. */
bool edc_state_store_list_open_sessions(struct edc_session_row **out, int *n);
void edc_session_rows_free(struct edc_session_row *rows, int n);

/* v23: open (1) or close (0) a session's tab without touching its data. */
bool edc_state_store_set_session_open(int64_t session_id, bool open);

/* Number of persisted messages in a session, straight from the store. The in-memory task tree is
 * empty until a session is opened (state_loaded), so presentation code listing ALL sessions must
 * use this to show a real count for the ones that have never been opened this run. Returns 0 when
 * the store is closed or the id is invalid; the bool says whether the query itself succeeded. */
bool edc_state_store_session_message_count(int64_t session_id, size_t *out_count);

bool edc_state_store_set_active_session(int64_t session_id);

bool edc_state_store_ensure_session(int64_t session_id, const char *name, uint64_t created_at);

bool edc_state_store_delete_session(int64_t session_id);

/* The INSERT allocates the id (INTEGER PRIMARY KEY), in the same transaction as the group_id
 * fill-in: group_id 0 means "this task leads its own group" and becomes the new task id. */
bool edc_state_store_insert_task_new(int64_t session_id, int64_t group_id, int64_t *out_task_id);

bool edc_state_store_insert_session_new(const char *name, int64_t *out_session_id);

bool edc_state_store_has_session(int64_t session_id);

/* Several settings the store relies on are PER-CONNECTION (synchronous, foreign_keys,
 * trusted_schema, busy_timeout); reading them over a second connection reports THAT connection's
 * defaults. These answer for the store's own.
 *
 * |pragma_name| must be a bare identifier ([A-Za-z0-9_]+) -- it is interpolated into the PRAGMA
 * statement, so anything else is refused. Returns -1 when the store is closed or no row came back. */
int edc_state_store_pragma_int(const char *pragma_name);

struct edc_chat_bubble_fields
{
    const char *kind;
    int render_pref;
    const char *task_id;
    const char *header;
    const char *content;
    const char *highlight_lang;
};

struct edc_chat_bubble_row
{
    int64_t seq;
    char *kind;
    int render_pref;
    char *task_id;
    char *header;
    char *content;
    char *highlight_lang;
};

bool edc_chat_bubble_append(const char *session_id, const struct edc_chat_bubble_fields *f,
                            int64_t *out_seq);

bool edc_chat_bubble_append_line(const char *session_id, const char *line, int64_t *out_seq);

bool edc_chat_bubble_page(const char *session_id, int64_t before_seq, int limit,
                          struct edc_chat_bubble_row **out, int *n);
void edc_chat_bubble_rows_free(struct edc_chat_bubble_row *rows, int n);
int64_t edc_chat_bubble_count(const char *session_id);

struct edc_job_row
{
    char *job_id;
    char *name;
    char *message;
    char *channel;
    char *kind;
    char *tz;
    int64_t every_seconds;
    char *cron_expr;
    int64_t next_run_at;
    int once;
    /* Where a fired job's task should land. Captured at creation time; both default to
     * "no pin" (empty label / id 0), which means the active session's foreground group.
     * session_id is an opaque label resolved through edc_session_store_resolve_session;
     * group_id is a group id WITHIN that session (0 = no specific group). */
    char *session_id;
    int64_t group_id;
};

/* Scheduled jobs live in the `jobs` table (no longer workspace/jobs.json). */
bool edc_state_store_job_add(const struct edc_job_row *job);

bool edc_state_store_job_list(struct edc_job_row **out, int *n);
void edc_job_rows_free(struct edc_job_row *rows, int n);

bool edc_state_store_job_remove(const char *job_id);

bool edc_state_store_job_clear(void);

struct cJSON *edc_state_store_jobs_json(void);
bool edc_state_store_jobs_replace(const struct cJSON *db);

bool edc_state_store_job_set_next_run(const char *job_id, int64_t next_run_at);

/* ── key bindings (v24) ────────────────────────────────────────────────────────
 * The single source of truth for default chords lives here in the store layer so the v24
 * migration (which seeds the table) and the TUI keymap (which reads it) share one table. */
struct edc_keybinding_row
{
    char *action_id;
    char *chord;     /* canonical, vim-style: "<C-PageDown>", "<A-1>", "<Esc>", "<CR>" */
    char *scope;     /* normal | palette | history | modal */
    bool enabled;
    bool is_default;
};

/* The built-in defaults. |out| points at static, borrowed strings -- never free them. */
struct edc_keybinding_default
{
    const char *action_id;
    const char *chord;
    const char *scope;
    const char *help; /* short human description, from which /keymap list is generated */
};
extern const struct edc_keybinding_default *edc_keybinding_defaults(int *count);

bool edc_state_store_keybinding_list(struct edc_keybinding_row **out, int *n);
void edc_keybinding_rows_free(struct edc_keybinding_row *rows, int n);
/* Insert a user override (is_default=0). Fails on a (scope,chord) collision -- the DB
 * UNIQUE index is the authority. */
bool edc_state_store_keybinding_set(const char *action_id, const char *chord, const char *scope, bool enabled);
/* Restore one action (or ALL when action_id is NULL) to its default chord; returns how many
 * rows were changed (or -1 on failure). */
int edc_state_store_keybinding_reset(const char *action_id);

#ifdef __cplusplus
}
#endif

#endif
