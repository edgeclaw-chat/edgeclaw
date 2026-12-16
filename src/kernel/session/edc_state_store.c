/* edc_state_store: the SQLite home of session state.
 *
 * Replaces the `session.json` snapshot writer.
 * This file owns the connection, the schema, the startup safety checks and the
 * PRAGMAs; the read/write mapping lives alongside it.
 *
 * Two things here are easy to get wrong and are called out where they happen:
 *  - the PRAGMA set is a deliberate choice, not a copy of somebody's blog post
 *    (synchronous=NORMAL in particular -- see apply_pragmas);
 *  - the startup checks exist because the workspace is a MODEL-WRITABLE directory.
 */

#include "edc_chat_bubble_line.h"
#include "edc_scheduler.h"
#include "edc_state_migrate.h"
#include "edc_state_store.h"
#include "edc_version.h"

#include "edc_config.h"
#include "edc_compat.h"
#include "edc_datetime_utils.h"
#include "edc_error.h"
#include "edc_file_utils.h"
#include "edc_path.h"
#include "edc_session.h"
#include "edc_session_memory.h"
#include "edc_token_estimate.h"
#include "edc_task.h"
#include "edc_task_group.h"
#include "edc_turn.h"
#include "edc_token_estimate.h"
#include "utlist_fix.h"
#include "cJSON.h"
#include "log.h"
#include "sds.h"
#include "sqlite3.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/stat.h>

#if defined(__linux__)
#include <sys/vfs.h>
#endif

#include <uv.h>

/* One workspace per process, so one connection. Deliberately not passed around: threading it
 * through every session/task call site would be noise. */
static sqlite3 *g_db = NULL;
static sds g_db_path = NULL; /* resolved absolute path, owned */
static sds g_ws_dir = NULL;
static sds g_ws_raw = NULL;

/* Identity of the file this connection was opened on. If the file is later removed or replaced
 * (a test wiping its workspace, someone deleting the DB to recreate it), the open handle would keep
 * writing into an unlinked inode and every read would see nothing. Comparing before each use turns
 * that silent split-brain into a reopen. Both are 0 where st_ino is unavailable, and
 * exists_if_same() then falls back to "the path still exists". */
static uint64_t g_db_dev;
static uint64_t g_db_ino;

/* The DDL follows three rules: every structure the runtime needs has a column (no whole-subtree
 * blobs); a value lives EITHER in a column OR in messages.body, never both; and ordering is an
 * explicit `ord`, never rowid. Every timestamp column is INTEGER unix seconds, the same convention
 * the in-memory structs use, with 0 meaning "unknown". */
static const char *const EDC_SCHEMA_SQL =

    "CREATE TABLE IF NOT EXISTS sessions ("
    /* AUTOINCREMENT so an id is never reused: a recycled session id would land a new session on a
     * removed one's directory. */
    "  session_id            INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  name                  TEXT NOT NULL,"
    "  created_at            INTEGER,"
    "  last_active           INTEGER,"
    "  workdir               TEXT NOT NULL DEFAULT '',"
    "  active_task_id        INTEGER, /* tasks.task_id, 0/NULL = none */"
    "  foreground_group_id   INTEGER, /* groups.group_id, 0/NULL = none */"
    "  next_completion_seq   INTEGER NOT NULL DEFAULT 1,"
    "  is_active             INTEGER NOT NULL DEFAULT 0,"
    /* v23: a closed tab keeps its data (is_open=0) but is not loaded as a tab. New sessions
     * are created open; the v23 migration opens only the active one and leaves the rest closed. */
    "  is_open               INTEGER NOT NULL DEFAULT 1,"
    "  memo_next_seq         INTEGER NOT NULL DEFAULT 0,"
    "  memo_next_entry_id    INTEGER NOT NULL DEFAULT 0,"
    "  memo_pruned_before    INTEGER NOT NULL DEFAULT 0,"
    "  project_mcp_decision  TEXT NOT NULL DEFAULT '',"
    "  updated_at            INTEGER NOT NULL"
    ");"
    "CREATE UNIQUE INDEX IF NOT EXISTS sessions_one_active ON sessions(is_active) WHERE is_active=1;"
    "CREATE INDEX IF NOT EXISTS sessions_by_created ON sessions(created_at);"

    "CREATE TABLE IF NOT EXISTS groups ("
    "  session_id         INTEGER NOT NULL REFERENCES sessions(session_id) ON DELETE CASCADE,"
    "  group_id           INTEGER NOT NULL,"
    "  is_orphaned        INTEGER NOT NULL DEFAULT 0,"
    "  is_archived        INTEGER NOT NULL DEFAULT 0,"
    "  archived_at        INTEGER NOT NULL DEFAULT 0,"
    "  idle_since         INTEGER NOT NULL DEFAULT 0,"
    "  kind               TEXT NOT NULL DEFAULT 'user',"
    "  memory             TEXT,"
    "  fold_epoch         INTEGER NOT NULL DEFAULT 0,"
    "  memory_created_at  INTEGER NOT NULL DEFAULT 0,"
    "  memory_updated_at  INTEGER NOT NULL DEFAULT 0,"
    "  memory_covers_to   INTEGER NOT NULL DEFAULT 0,"
    "  fold_corpus_budget INTEGER NOT NULL DEFAULT 0,"
    "  fold_failure_state INTEGER NOT NULL DEFAULT 0,"
    "  fold_held          INTEGER NOT NULL DEFAULT 0,"
    "  extract_summary_budget INTEGER NOT NULL DEFAULT 0,"
    "  title              TEXT NOT NULL DEFAULT '',"
    "  ord                INTEGER NOT NULL DEFAULT 0,"
    "  PRIMARY KEY (session_id, group_id)"
    ");"
    "CREATE INDEX IF NOT EXISTS groups_by_session ON groups(session_id, ord);"

    "CREATE TABLE IF NOT EXISTS group_fold_files ("
    "  session_id INTEGER NOT NULL,"
    "  group_id   INTEGER NOT NULL,"
    "  kind       TEXT NOT NULL,"
    "  ord        INTEGER NOT NULL,"
    "  path       TEXT NOT NULL,"
    "  PRIMARY KEY (session_id, group_id, kind, ord),"
    "  FOREIGN KEY (session_id, group_id) REFERENCES groups(session_id, group_id) ON DELETE CASCADE"
    ");"

    "CREATE TABLE IF NOT EXISTS tasks ("
    /* AUTOINCREMENT for the same reason: a resumed task must not collide with a new one. */
    "  task_id                   INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  session_id                INTEGER NOT NULL REFERENCES sessions(session_id) ON DELETE CASCADE,"
    "  group_id                  INTEGER NOT NULL,"
    "  ord                       INTEGER NOT NULL DEFAULT 0,"
    "  description               TEXT,"
    "  raw_input                 TEXT,"
    "  step                      TEXT,"
    "  life                      TEXT,"
    "  end_state                 TEXT,"
    "  blocked_by                TEXT,"
    "  blocked_end               TEXT,"
    "  fail                      TEXT,"
    "  is_group_leader           INTEGER NOT NULL DEFAULT 0,"
    "  bg                        INTEGER NOT NULL DEFAULT 0,"
    "  tool_only                 INTEGER NOT NULL DEFAULT 0,"
    "  deferred_vars             INTEGER NOT NULL DEFAULT 0,"
    "  memo_kind                 TEXT NOT NULL DEFAULT 'curate',"
    "  sink                      TEXT,"
    "  sink_group_id             INTEGER,"
    "  fold_cut_task             INTEGER,"
    "  fold_cut_turn             INTEGER NOT NULL DEFAULT 0,"
    "  fold_cut_prefix           INTEGER NOT NULL DEFAULT 0,"
    "  memo_cut_task             INTEGER,"
    "  memo_cut_turn             INTEGER NOT NULL DEFAULT 0,"
    "  memo_cut_prefix           INTEGER NOT NULL DEFAULT 0,"
    "  forked_from_task_id       INTEGER REFERENCES tasks(task_id),"
    "  fork_point_completion_seq INTEGER NOT NULL DEFAULT 0,"
    "  output                    TEXT,"
    "  completion_seq            INTEGER NOT NULL DEFAULT 0,"
    "  tokens_prompt             INTEGER NOT NULL DEFAULT 0,"
    "  tokens_completion         INTEGER NOT NULL DEFAULT 0,"
    "  tokens_total              INTEGER NOT NULL DEFAULT 0,"
    "  tokens_cached             INTEGER NOT NULL DEFAULT 0,"
    "  last_total_tokens         INTEGER NOT NULL DEFAULT 0,"
    "  last_fold_epoch           INTEGER NOT NULL DEFAULT 0,"
    "  last_hist_len             INTEGER NOT NULL DEFAULT 0,"
    "  last_turn_len             INTEGER NOT NULL DEFAULT 0,"
    "  memo_seen_seq             INTEGER NOT NULL DEFAULT 0,"
    "  memo_baseline_done        INTEGER NOT NULL DEFAULT 0,"
    "  last_prefix_tokens        INTEGER NOT NULL DEFAULT 0,"
    "  redirect_stdout           TEXT,"
    "  redirect_stderr           TEXT,"
    "  redirect_append           INTEGER NOT NULL DEFAULT 0,"
    "  redirect_stderr_append    INTEGER NOT NULL DEFAULT 0,"
    "  todos                     TEXT,"
    "  todo_sync_gap             INTEGER NOT NULL DEFAULT 0,"
    "  updated_at                INTEGER NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS tasks_by_group ON tasks(session_id, group_id, ord);"
    "CREATE INDEX IF NOT EXISTS tasks_by_fork  ON tasks(forked_from_task_id);"

    "CREATE TABLE IF NOT EXISTS task_deps ("
    "  target_task_id INTEGER NOT NULL REFERENCES tasks(task_id) ON DELETE CASCADE,"
    "  source_task_id INTEGER NOT NULL,"
    "  type           TEXT NOT NULL,"
    "  completed      INTEGER NOT NULL DEFAULT 0,"
    "  cancelled      INTEGER NOT NULL DEFAULT 0,"
    "  injected       INTEGER NOT NULL DEFAULT 0,"
    "  ord            INTEGER NOT NULL DEFAULT 0,"
    "  PRIMARY KEY (target_task_id, source_task_id)"
    ");"
    "CREATE INDEX IF NOT EXISTS task_deps_by_source ON task_deps(source_task_id);"

    "CREATE TABLE IF NOT EXISTS task_tool_calls ("
    "  task_id INTEGER NOT NULL REFERENCES tasks(task_id) ON DELETE CASCADE,"
    "  ord     INTEGER NOT NULL,"
    "  call_id TEXT,"
    "  name    TEXT,"
    "  args    TEXT,"
    "  status  TEXT NOT NULL,"
    "  PRIMARY KEY (task_id, ord)"
    ");"

    "CREATE TABLE IF NOT EXISTS turns ("
    "  task_id       INTEGER NOT NULL REFERENCES tasks(task_id) ON DELETE CASCADE,"
    "  turn_ord      INTEGER NOT NULL,"
    "  folded_prefix INTEGER NOT NULL DEFAULT 0,"
    "  memo_prefix   INTEGER NOT NULL DEFAULT 0,"
    "  is_active     INTEGER NOT NULL DEFAULT 0,"
    "  msg_count     INTEGER NOT NULL DEFAULT 0,"
    "  token_count   INTEGER NOT NULL DEFAULT 0,"
    "  PRIMARY KEY (task_id, turn_ord)"
    ");"

    /* session_id / group_id are DENORMALIZED on purpose: nearly every read asks for one session's
     * or group's messages and this saves a join to tasks. They can drift -- they did -- so every
     * statement that changes task_id must re-derive them (see edc_msg_turn_move). Correct by
     * discipline, not by construction: the price of the join they save. */
    "CREATE TABLE IF NOT EXISTS messages ("
    "  id         TEXT NOT NULL PRIMARY KEY,"
    "  session_id INTEGER NOT NULL,"
    "  group_id   INTEGER NOT NULL,"
    "  task_id    INTEGER NOT NULL,"
    "  turn_ord   INTEGER NOT NULL,"
    "  msg_ord    INTEGER NOT NULL,"
    "  role       TEXT,"
    "  mid        TEXT,"
    "  ts         INTEGER NOT NULL DEFAULT 0,"
    "  render     TEXT,"
    "  synthetic  INTEGER NOT NULL DEFAULT 0,"
    "  payload    TEXT,"
    /* tokens: estimated once at append, so accounting is a SUM over an index range instead of a
     * re-estimate per request. body: only what goes on the wire -- every metadata field above is a
     * column, so no value exists twice. */
    "  tokens     INTEGER NOT NULL DEFAULT 0,"
    "  body       TEXT NOT NULL,"
    "  FOREIGN KEY (task_id, turn_ord) REFERENCES turns(task_id, turn_ord) ON DELETE CASCADE"
    ");"
    "CREATE UNIQUE INDEX IF NOT EXISTS messages_natural ON messages(task_id, turn_ord, msg_ord);"
    "CREATE INDEX IF NOT EXISTS messages_by_mid ON messages(mid) WHERE mid IS NOT NULL;"
    "CREATE INDEX IF NOT EXISTS messages_by_group ON messages(session_id, group_id, task_id, turn_ord, msg_ord);"

    "CREATE TABLE IF NOT EXISTS memo_entries ("
    "  session_id  INTEGER NOT NULL REFERENCES sessions(session_id) ON DELETE CASCADE,"
    "  entry_id    TEXT NOT NULL,"
    "  title       TEXT,"
    "  summary     TEXT,"
    "  detail      TEXT,"
    "  sources     TEXT,"
    "  proposed_by TEXT,"
    "  created_seq INTEGER NOT NULL DEFAULT 0,"
    "  updated_seq INTEGER NOT NULL DEFAULT 0,"
    "  created_at  INTEGER NOT NULL DEFAULT 0,"
    "  updated_at  INTEGER NOT NULL DEFAULT 0,"
    "  superseded  INTEGER NOT NULL DEFAULT 0,"
    "  get_count    INTEGER NOT NULL DEFAULT 0,"
    "  search_count INTEGER NOT NULL DEFAULT 0,"
    "  PRIMARY KEY (session_id, entry_id)"
    ");"

    "CREATE TABLE IF NOT EXISTS memo_events ("
    "  session_id INTEGER NOT NULL REFERENCES sessions(session_id) ON DELETE CASCADE,"
    "  seq        INTEGER NOT NULL,"
    "  ts         INTEGER NOT NULL DEFAULT 0,"
    "  entry_id   TEXT,"
    "  kind       TEXT,"
    "  title      TEXT,"
    "  summary    TEXT,"
    "  changed    INTEGER NOT NULL DEFAULT 0,"
    "  PRIMARY KEY (session_id, seq)"
    ");"

    "CREATE TABLE IF NOT EXISTS chat_bubbles ("
    "  session_id     TEXT NOT NULL,"
    "  seq            INTEGER NOT NULL,"
    "  kind           TEXT NOT NULL,"
    "  render_pref    INTEGER NOT NULL,"
    "  task_id        TEXT NOT NULL,"
    "  header         TEXT NOT NULL,"
    "  content        TEXT NOT NULL,"
    "  highlight_lang TEXT NOT NULL DEFAULT '',"
    "  PRIMARY KEY (session_id, seq)"
    ");"
    "CREATE INDEX IF NOT EXISTS chat_bubbles_by_session ON chat_bubbles(session_id, seq DESC);"

    "CREATE TABLE IF NOT EXISTS jobs ("
    "  job_id         TEXT PRIMARY KEY,"
    "  name           TEXT NOT NULL DEFAULT '',"
    "  message        TEXT NOT NULL DEFAULT '',"
    "  channel        TEXT NOT NULL DEFAULT '',"
    "  kind           TEXT NOT NULL,"
    "  tz             TEXT NOT NULL DEFAULT '',"
    "  every_seconds  INTEGER NOT NULL DEFAULT 0,"
    "  cron_expr      TEXT NOT NULL DEFAULT '',"
    "  next_run_at    INTEGER NOT NULL DEFAULT 0,"
    "  once           INTEGER NOT NULL DEFAULT 0,"
    "  session_id     TEXT NOT NULL DEFAULT '',"
    "  group_id       INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE INDEX IF NOT EXISTS jobs_by_next_run ON jobs(next_run_at);"

    /* v24: user-configurable key bindings. One chord per action within a scope (UNIQUE), so a
     * DB write cannot silently shadow another binding. Defaults are seeded by the migration;
     * is_default marks rows that /keymap reset restores. */
    "CREATE TABLE IF NOT EXISTS keybindings ("
    "  action_id      TEXT PRIMARY KEY,"
    "  chord          TEXT NOT NULL,"
    "  scope          TEXT NOT NULL DEFAULT 'normal',"
    "  enabled        INTEGER NOT NULL DEFAULT 1,"
    "  is_default     INTEGER NOT NULL DEFAULT 1"
    ");"
    "CREATE UNIQUE INDEX IF NOT EXISTS keybindings_scope_chord ON keybindings(scope, chord);";

static const char *const EDC_EXPECTED_TABLES[] = {
    "sessions", "groups", "group_fold_files", "tasks", "task_deps", "task_tool_calls",
    "turns", "messages", "memo_entries", "memo_events", "chat_bubbles", "jobs", "keybindings", NULL};

static bool exec_sql(sqlite3 *db, const char *sql, const char *what)
{
    char *err = NULL;
    const int rc = sqlite3_exec(db, sql, NULL, NULL, &err);
    if (rc != SQLITE_OK)
    {
        log_error("state_store: %s failed: rc=%d %s", what, rc, err ? err : sqlite3_errmsg(db));
        if (err)
            sqlite3_free(err);
        return false;
    }
    if (err)
        sqlite3_free(err);
    return true;
}

/* Evaluate a PRAGMA that yields one text row. Returns a malloc'd copy the caller owns,
 * or NULL. Used to VERIFY a pragma rather than assume sqlite applied it. */
static char *query_text(sqlite3 *db, const char *sql)
{
    sqlite3_stmt *st = NULL;
    char *out = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
        return NULL;
    if (sqlite3_step(st) == SQLITE_ROW)
    {
        const unsigned char *t = sqlite3_column_text(st, 0);
        if (t)
            out = strdup((const char *)t);
    }
    sqlite3_finalize(st);
    return out;
}

static int query_int(sqlite3 *db, const char *sql, int fallback)
{
    sqlite3_stmt *st = NULL;
    int out = fallback;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
        return fallback;
    if (sqlite3_step(st) == SQLITE_ROW)
        out = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    return out;
}

edc_store_health edc_state_store_probe(const char *db_path, char *err, size_t err_cap)
{
    if (err && err_cap)
        err[0] = '\0';
    if (!db_path || !db_path[0])
    {
        if (err && err_cap)
            snprintf(err, err_cap, "no database path given");
        return EDC_STORE_ERROR;
    }

    struct stat st;
    if (stat(db_path, &st) != 0)
    {
        /* ENOENT means "never created yet" -- a normal first run, not damage. */
        if (err && err_cap)
            snprintf(err, err_cap, "no database file at %s", db_path);
        return EDC_STORE_MISSING;
    }

    /* READONLY only: the probe must never create, checkpoint, or otherwise mutate the file
     * it is diagnosing. SQLITE_OPEN_URI is deliberately absent so a path containing '?' is
     * treated literally. */
    sqlite3 *db = NULL;
    int rc = sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY, NULL);
    if (rc != SQLITE_OK)
    {
        const char *msg = db ? sqlite3_errmsg(db) : "out of memory";
        if (err && err_cap)
            snprintf(err, err_cap, "cannot open %s read-only: %s", db_path, msg);
        if (db)
            sqlite3_close(db);
        return EDC_STORE_ERROR;
    }

    sqlite3_stmt *st_check = NULL;
    const char *sql = "PRAGMA quick_check(1)";
    rc = sqlite3_prepare_v2(db, sql, -1, &st_check, NULL);
    if (rc != SQLITE_OK)
    {
        const char *msg = sqlite3_errmsg(db);
        const int code = sqlite3_errcode(db);
        if (err && err_cap)
            snprintf(err, err_cap, "quick_check could not run on %s: %s", db_path, msg);
        sqlite3_finalize(st_check);
        sqlite3_close(db);
        if (code == SQLITE_BUSY || code == SQLITE_LOCKED)
            return EDC_STORE_LOCKED;
        /* "file is not a database" (SQLITE_NOTADB) is the page-1-wiped signature. */
        if (code == SQLITE_NOTADB || strstr(msg, "not a database") != NULL)
            return EDC_STORE_NOT_DB;
        return EDC_STORE_CORRUPT;
    }

    const char *verdict = "ok";
    int step_rc = sqlite3_step(st_check);
    if (step_rc == SQLITE_ROW)
    {
        const unsigned char *text = sqlite3_column_text(st_check, 0);
        if (text)
            verdict = (const char *)text;
    }
    const int code = sqlite3_errcode(db);

    edc_store_health result;
    if (step_rc == SQLITE_ROW && strcmp(verdict, "ok") == 0)
    {
        result = EDC_STORE_OK;
    }
    else if (code == SQLITE_BUSY || code == SQLITE_LOCKED)
    {
        result = EDC_STORE_LOCKED;
        if (err && err_cap)
            snprintf(err, err_cap, "%s is locked by another process", db_path);
    }
    else if (code == SQLITE_NOTADB || strstr(verdict, "not a database") != NULL)
    {
        result = EDC_STORE_NOT_DB;
        if (err && err_cap)
            snprintf(err, err_cap, "%s is not a database (header/page 1 may be damaged)", db_path);
    }
    else
    {
        result = EDC_STORE_CORRUPT;
        if (err && err_cap)
            snprintf(err, err_cap, "%s failed quick_check: %s", db_path, verdict);
    }

    sqlite3_finalize(st_check);
    sqlite3_close(db);
    return result;
}

#if defined(__linux__)
static bool fs_type_is_local(const char *dir, const char **why)
{
    struct statfs sfs;
    if (statfs(dir, &sfs) != 0)
    {
        *why = "cannot stat the workspace filesystem";
        return false;
    }
    switch ((uint64_t)sfs.f_type)
    {
    case 0xEF53:
    case 0x58465342:
    case 0x9123683E:
    case 0x01021994:
    case 0x2FC12FC1:
    case 0xF2F52010:
    case 0x794C7630:
    case 0xCA451A4E:
        return true;
    default:
        *why = "not a local filesystem (SQLite locking is unreliable over network mounts)";
        return false;
    }
}
#else
static bool fs_type_is_local(const char *dir, const char **why)
{
    (void)dir;
    (void)why;
    return true;
}
#endif

/* The workspace is MODEL-WRITABLE, so a symlink there is an escape hatch: this exact hole was
 * exploited once with jobs.json. lstat, not stat -- the link itself is what must be refused. */
static bool refuse_symlink(const char *path, const char *what)
{
    struct stat st;
    if (lstat(path, &st) == 0 && S_ISLNK(st.st_mode))
    {
        log_error("state_store: refusing to start: %s (%s) is a symbolic link", path, what);
        return false;
    }
    return true;
}

static sds resolve_dir(const char *path)
{
    uv_fs_t req;
    sds out = NULL;
    if (uv_fs_realpath(uv_default_loop(), &req, path, NULL) == 0 && req.ptr)
        out = sdsnew((const char *)req.ptr);
    uv_fs_req_cleanup(&req);
    return out;
}

static bool claim_exclusive(sqlite3 *db, const char *path)
{
    if (!exec_sql(db, "PRAGMA locking_mode=EXCLUSIVE", "PRAGMA locking_mode"))
        return false;

    /* Verified, not assumed: a silently ignored pragma would mean no exclusion at all,
     * which is the same class of failure as a silently unhardened SQLite build. */
    char *mode = query_text(db, "PRAGMA locking_mode");
    const bool is_exclusive = mode && strcmp(mode, "exclusive") == 0;
    if (!is_exclusive)
        log_error("state_store: locking_mode is '%s', expected 'exclusive' -- refusing to "
                  "run without the one-process-per-workspace guarantee",
                  mode ? mode : "(none)");
    free(mode);
    if (!is_exclusive)
        return false;

    char *integrity = query_text(db, "PRAGMA quick_check(1)");
    if (integrity && strcmp(integrity, "ok") == 0)
    {
        free(integrity);
        return true;
    }

    const int rc = sqlite3_errcode(db);
    if (rc == SQLITE_BUSY || rc == SQLITE_LOCKED)
        log_error("state_store: another edgeclaw instance is using this workspace (%s is "
                  "locked). Refusing to start -- two processes would overwrite each other's "
                  "session state.",
                  path);
    else
        log_error("state_store: database %s failed quick_check: %s (keep the -wal file for "
                  "salvage)",
                  path, integrity ? integrity : "(no answer)");
    free(integrity);
    return false;
}

/* ── PRAGMAs ────────────────────────────────────────────────────────────────
 * Why each one, because this is the set that decides durability and safety:
 *
 *   journal_mode=WAL          readers and the writer stop blocking each other, and a
 *                             crash recovers by replaying -wal. Verified below, since
 *                             SQLite silently keeps the old mode if the file cannot
 *                             support it.
 *
 *   synchronous=NORMAL        DELIBERATE, and the one setting worth arguing about.
 *                             In WAL mode this means COMMIT does not fsync (sqlite3.c:
 *                             "with synchronous=NORMAL in WAL mode, transaction commit
 *                             is not synced"); all fsyncs move to the checkpoint.
 *                             Measured on this project's data (ext4, LVM, 50 KB/tx):
 *                             NORMAL 0.047 ms vs FULL 6.57 ms per commit -- and 6.57 ms
 *                             alone would break the "P95 < 5 ms" acceptance target.
 *                             What NORMAL keeps: a `kill -9` loses nothing (the data is
 *                             already in the page cache), and a power cut loses recent
 *                             transactions but leaves the DATABASE CONSISTENT.
 *                             What it gives up versus FULL: the last transaction may be
 *                             lost on power loss.
 *                             Compared with the code this replaces -- write + rename with
 *                             NO fsync anywhere in the repo -- that is not a downgrade:
 *                             the old path could leave a TRUNCATED session.json (which
 *                             the loader then quarantined as .broken, i.e. a whole
 *                             session lost), whereas WAL rolls back to the last valid
 *                             commit.
 *
 *   busy_timeout=5000         the scheduler thread must not fail on a transient lock.
 *
 *   locking_mode=EXCLUSIVE    "this database belongs to this connection": the one-process-
 *                             per-workspace guarantee, taken from SQLite instead of a
 *                             second lock of our own (see the Locking note above). Applied
 *                             FIRST in open(), before this set, because the statement that
 *                             takes the lock is also the corruption probe.
 *   foreign_keys=ON           the ON DELETE CASCADE cleanup depends on it, and it is OFF
 *                             by default per connection.
 *   trusted_schema=OFF        the workspace is model-writable: if a model plants a view
 *                             or trigger in this file, schema parsing must not execute
 *                             dangerous expressions.
 *   wal_autocheckpoint=1000   ~4 MB of WAL before an automatic checkpoint; a deep idle
 *                             checkpoint (TRUNCATE) happens on close.
 */
/* A deliberate set, not a copy of somebody's blog post. synchronous=NORMAL in particular: it is
 * safe with WAL and is what makes a flush affordable on every message. */
static bool apply_pragmas(sqlite3 *db)
{
    if (!exec_sql(db, "PRAGMA journal_mode=WAL", "PRAGMA journal_mode"))
        return false;

    if (!exec_sql(db, "PRAGMA cache_size=-8192", "PRAGMA cache_size"))
        return false;

    if (!exec_sql(db, "PRAGMA mmap_size=0", "PRAGMA mmap_size"))
        return false;

    char *mode = query_text(db, "PRAGMA journal_mode");
    const bool is_wal = mode && strcmp(mode, "wal") == 0;
    if (!is_wal)
        log_error("state_store: journal_mode is '%s', expected 'wal' -- the filesystem may "
                  "not support it",
                  mode ? mode : "(none)");
    free(mode);
    if (!is_wal)
        return false;

    return exec_sql(db, "PRAGMA synchronous=NORMAL", "PRAGMA synchronous") &&
           exec_sql(db, "PRAGMA busy_timeout=5000", "PRAGMA busy_timeout") &&
           exec_sql(db, "PRAGMA foreign_keys=ON", "PRAGMA foreign_keys") &&
           exec_sql(db, "PRAGMA trusted_schema=OFF", "PRAGMA trusted_schema") &&
           exec_sql(db, "PRAGMA wal_autocheckpoint=1000", "PRAGMA wal_autocheckpoint");
}

static bool require_expected_tables(sqlite3 *db, const char *when)
{
    for (int i = 0; EDC_EXPECTED_TABLES[i]; i++)
    {
        char sql[128];
        snprintf(sql, sizeof(sql),
                 "SELECT count(*) FROM sqlite_master WHERE type='table' AND name='%s'",
                 EDC_EXPECTED_TABLES[i]);
        if (query_int(db, sql, 0) != 1)
        {
            log_error("state_store: %s left no '%s' table", when, EDC_EXPECTED_TABLES[i]);
            return false;
        }
    }
    return true;
}

/* Re-run the whole idempotent DDL on EVERY open. check_or_create_schema() used to skip this
 * when user_version already matched, which left a hole: a table rebuild (a migration step, a
 * restore, a hand-edited file) can drop secondary indexes without touching user_version, and
 * then no code path ever put them back -- every messages read full-scanned forever (the
 * 12k-row/50MB case burned a core on btree page walks). EDC_SCHEMA_SQL is entirely
 * CREATE TABLE/INDEX IF NOT EXISTS, so replaying it on a healthy database is only a schema
 * lookup; on a damaged one it restores the missing tables and indexes in place. This is
 * deliberately NOT a version bump: the data format did not change, and forcing a migration
 * of an otherwise-valid v22 database would be needless risk. */
static bool ensure_schema_objects(sqlite3 *db)
{
    if (!exec_sql(db, EDC_SCHEMA_SQL, "ensure schema objects"))
        return false;
    return true;
}

static bool check_or_create_schema(sqlite3 *db)
{
    const int version = query_int(db, "PRAGMA user_version", -1);
    if (version < 0)
    {
        log_error("state_store: cannot read PRAGMA user_version");
        return false;
    }

    if (version == EDC_DB_VERSION)
        return ensure_schema_objects(db);

    if (version > EDC_DB_VERSION)
    {
        log_error("state_store: database schema is v%d, but this EdgeClaw (%s) understands "
                  "v%d -- a newer EdgeClaw wrote %s. Update EdgeClaw; this build will not "
                  "touch a schema it cannot read, because writing it back would lose "
                  "whatever the newer version added.",
                  version, edc_version(), EDC_DB_VERSION,
                  g_db_path ? g_db_path : "(the database)");
        return false;
    }

    if (version != 0)
    {
        char err[1024] = {0};
        if (!edc_migrate_run(db, g_db_path, version, err, sizeof err))
        {
            log_error("state_store: %s", err);
            return false;
        }
        if (!require_expected_tables(db, "migration"))
            return false;
        /* A migration can rebuild a table and lose its secondary indexes (the version stamp
         * is the runner's job, not the step's). Put them back before the first query runs. */
        return ensure_schema_objects(db);
    }

    if (!exec_sql(db, EDC_SCHEMA_SQL, "schema creation"))
        return false;
    {
        char stamp[64];
        snprintf(stamp, sizeof(stamp), "PRAGMA user_version=%d", EDC_DB_VERSION);
        if (!exec_sql(db, stamp, "PRAGMA user_version"))
            return false;
    }

    if (!require_expected_tables(db, "schema creation"))
        return false;
    /* Fresh databases need the same default keymap an upgraded database gets from the v24
     * migration. Defined at file scope below; declared here to keep creation self-contained. */
    extern bool edc_seed_keybindings(struct sqlite3 *db);
    if (!edc_seed_keybindings(db))
    {
        log_error("state_store: could not seed the default key bindings");
        return false;
    }

    log_info("state_store: created schema v%d at %s", EDC_DB_VERSION, g_db_path);
    return true;
}

static bool db_file_is_still_ours(void)
{
    if (!g_db_path)
        return false;
    struct stat st;
    if (stat(g_db_path, &st) != 0)
        return false;
#ifndef _WIN32
    if (g_db_ino != 0 || g_db_dev != 0)
        return ((uint64_t)st.st_ino == g_db_ino) &&
               ((uint64_t)st.st_dev == g_db_dev);
#endif
    return true;
}

static sds workspace_of(struct edc_config *cfg)
{
    if (!cfg || !cfg->workspace || sdslen(cfg->workspace) == 0)
        return NULL;
    return resolve_dir(cfg->workspace);
}

bool edc_state_store_open(struct edc_config *cfg)
{
    if (g_db)
    {
        bool reuse = false;
        if (!cfg || !cfg->workspace || sdslen(cfg->workspace) == 0)
        {
            reuse = true;
        }
        else if (g_ws_raw && strcmp(cfg->workspace, g_ws_raw) == 0)
        {
            reuse = db_file_is_still_ours();
        }
        else
        {
            sds want = workspace_of(cfg);
            reuse = want && g_ws_dir && strcmp(want, g_ws_dir) == 0 && db_file_is_still_ours();
            if (want)
                sdsfree(want);
        }
        if (reuse)
            return true;
        log_info("state_store: reopening (workspace changed, or the database file was "
                 "removed or replaced)");
        edc_state_store_close();
    }

    if (!cfg || !cfg->workspace || sdslen(cfg->workspace) == 0)
    {
        log_error("state_store: no workspace configured");
        return false;
    }

    {
        EdcError *mk_err = NULL;
        if (!edc_dir_create_with_parents(cfg->workspace, 0700, &mk_err))
        {
            log_error("state_store: cannot create workspace %s: %s", cfg->workspace,
                      mk_err ? mk_err->message : "?");
            if (mk_err)
                edc_error_free(mk_err);
            return false;
        }
        if (mk_err)
            edc_error_free(mk_err);
        if (!edc_file_restrict_owner(cfg->workspace))
            log_warn("state_store: cannot restrict %s to its owner; the session database may be "
                     "readable by other local users",
                     cfg->workspace);
    }

    sds ws = resolve_dir(cfg->workspace);
    if (!ws)
    {
        log_error("state_store: workspace '%s' is not a directory I can resolve", cfg->workspace);
        return false;
    }

    const char *fs_why = NULL;
    if (!fs_type_is_local(ws, &fs_why))
    {
        log_error("state_store: refusing to start: workspace %s: %s", ws, fs_why);
        sdsfree(ws);
        return false;
    }

    g_db_path = edc_path_join(ws, "edgeclaw.db", NULL);
    if (g_ws_dir)
        sdsfree(g_ws_dir);
    g_ws_dir = sdsdup(ws);
    if (g_ws_raw)
        sdsfree(g_ws_raw);
    g_ws_raw = sdsdup(cfg->workspace);
    sdsfree(ws);

    if (!refuse_symlink(g_db_path, "database"))
        goto fail;
    {
        sds wal = sdscatprintf(sdsempty(), "%s-wal", g_db_path);
        sds shm = sdscatprintf(sdsempty(), "%s-shm", g_db_path);
        const bool ok = refuse_symlink(wal, "write-ahead log") &&
                        refuse_symlink(shm, "shared memory");
        sdsfree(wal);
        sdsfree(shm);
        if (!ok)
            goto fail;
    }

    const int rc = sqlite3_open_v2(g_db_path, &g_db,
                                   SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL);
    if (rc != SQLITE_OK)
    {
        log_error("state_store: cannot open %s: rc=%d %s", g_db_path, rc,
                  g_db ? sqlite3_errmsg(g_db) : "out of memory");
        goto fail;
    }

    if (!edc_file_restrict_owner(g_db_path))
        log_warn("state_store: cannot restrict %s to its owner", g_db_path);

    if (!claim_exclusive(g_db, g_db_path))
        goto fail;

    if (!apply_pragmas(g_db))
        goto fail;

    {
        sds wal = sdscatprintf(sdsempty(), "%s-wal", g_db_path);
        sds shm = sdscatprintf(sdsempty(), "%s-shm", g_db_path);
        edc_file_restrict_owner(wal);
        edc_file_restrict_owner(shm);
        sdsfree(wal);
        sdsfree(shm);
    }

    if (!check_or_create_schema(g_db))
        goto fail;

    {
        struct stat st;
        g_db_dev = 0;
        g_db_ino = 0;
        if (stat(g_db_path, &st) == 0)
        {
#ifndef _WIN32
            g_db_dev = (uint64_t)st.st_dev;
            g_db_ino = (uint64_t)st.st_ino;
#endif
        }
    }

    log_info("state_store: opened %s (schema v%d)", g_db_path, EDC_DB_VERSION);
    return true;

fail:
    if (g_db)
    {
        sqlite3_close(g_db);
        g_db = NULL;
    }
    sdsfree(g_db_path);
    g_db_path = NULL;
    sdsfree(g_ws_dir);
    g_ws_dir = NULL;
    sdsfree(g_ws_raw);
    g_ws_raw = NULL;
    g_db_dev = 0;
    g_db_ino = 0;
    return false;
}

void edc_state_store_close(void)
{
    if (g_db)
    {
        char *err = NULL;
        const int rc = sqlite3_exec(g_db, "PRAGMA wal_checkpoint(TRUNCATE)", NULL, NULL, &err);
        if (rc != SQLITE_OK)
            log_warn("state_store: checkpoint on close failed: %s", err ? err : sqlite3_errmsg(g_db));
        if (err)
            sqlite3_free(err);

        /* PRAGMA optimize runs the analysis the query planner would otherwise skip. */
        sqlite3_exec(g_db, "PRAGMA optimize", NULL, NULL, NULL);

        sqlite3_close(g_db);
        g_db = NULL;
    }

    sdsfree(g_db_path);
    g_db_path = NULL;
    sdsfree(g_ws_dir);
    g_ws_dir = NULL;
    sdsfree(g_ws_raw);
    g_ws_raw = NULL;
    g_db_dev = 0;
    g_db_ino = 0;
}

bool edc_state_store_is_open(void)
{
    return g_db != NULL;
}

const char *edc_state_store_path(void)
{
    return g_db_path;
}

struct sqlite3 *edc_state_store_handle(void)
{
    return g_db;
}

/* A PRAGMA name is interpolated into SQL, so it has to be a bare identifier. Without this
 * the accessor would be a SQL injection point for anyone who can reach it. */
static bool pragma_name_is_bare(const char *name)
{
    if (!name || !*name)
        return false;
    for (const char *p = name; *p; p++)
    {
        const bool ok = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                        (*p >= '0' && *p <= '9') || *p == '_';
        if (!ok)
            return false;
    }
    return true;
}

int edc_state_store_pragma_int(const char *pragma_name)
{
    if (!g_db || !pragma_name_is_bare(pragma_name))
        return -1;
    char sql[128];
    snprintf(sql, sizeof(sql), "PRAGMA %s", pragma_name);
    return query_int(g_db, sql, -1);
}

static void bind_str(sqlite3_stmt *st, int i, const char *s)
{
    if (s && *s)
        sqlite3_bind_text(st, i, s, -1, SQLITE_TRANSIENT);
    else
        sqlite3_bind_null(st, i);
}

static void bind_num(sqlite3_stmt *st, int i, double d)
{
    sqlite3_bind_int64(st, i, (sqlite3_int64)d);
}

static sqlite3_int64 ts_from_display(const char *s)
{
    time_t t = 0;
    if (!s || !*s || !edc_datetime_parse(s, &t))
        return 0;
    return (sqlite3_int64)t;
}

static sds ts_to_display(sqlite3_int64 t)
{
    if (t <= 0)
        return sdsempty();
    return edc_datetime_format((time_t)t);
}

static char *msg_body_text(const cJSON *msg);
static char *msg_payload_text(const cJSON *msg);
static cJSON *msg_from_row(sqlite3_stmt *st, int base);

#define MSG_SELECT_COLS "body,id,role,ts,render,synthetic,payload,mid"

static bool run_stmt(sqlite3 *db, const char *sql, const char *what,
                     void (*binder)(sqlite3_stmt *, void *), void *ctx)
{
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
    {
        log_error("state_store: prepare %s failed: %s", what, sqlite3_errmsg(db));
        return false;
    }
    if (binder)
        binder(st, ctx);
    const int rc = sqlite3_step(st);
    const bool ok = (rc == SQLITE_DONE || rc == SQLITE_ROW);
    if (!ok)
        log_error("state_store: %s failed: rc=%d %s", what, rc, sqlite3_errmsg(db));
    sqlite3_finalize(st);
    return ok;
}

static const char *INSERT_SESSION =
    "INSERT INTO sessions(session_id,name,created_at,last_active,workdir,active_task_id,"
    "foreground_group_id,next_completion_seq,project_mcp_decision,updated_at) VALUES(?,?,?,?,?,?,?,?,?,?) "
    "ON CONFLICT(session_id) DO UPDATE SET name=excluded.name,created_at=excluded.created_at,"
    "last_active=excluded.last_active,workdir=excluded.workdir,active_task_id=excluded.active_task_id,"
    "foreground_group_id=excluded.foreground_group_id,next_completion_seq=excluded.next_completion_seq,"
    "project_mcp_decision=excluded.project_mcp_decision,updated_at=excluded.updated_at";

struct session_bind
{
    const struct edc_session *s;
    int64_t session_id;
};

static void bind_session(sqlite3_stmt *st, void *ctx)
{
    struct session_bind *b = ctx;
    const struct edc_session *s = b->s;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)b->session_id);
    bind_str(st, 2, (s->name && *s->name) ? s->name : "");
    sqlite3_bind_int64(st, 3, (sqlite3_int64)s->created_at);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)s->last_active);
    {
        const char *wd = s->workdir ? s->workdir : "";
        sqlite3_bind_text(st, 5, wd, -1, SQLITE_TRANSIENT);
    }
    if (s->active_task && s->active_task->task_id > 0)
        sqlite3_bind_int64(st, 6, (sqlite3_int64)s->active_task->task_id);
    else
        sqlite3_bind_null(st, 6);
    if (s->foreground_group && s->foreground_group->group_id > 0)
        sqlite3_bind_int64(st, 7, (sqlite3_int64)s->foreground_group->group_id);
    else
        sqlite3_bind_null(st, 7);
    bind_num(st, 8, (double)s->next_completion_seq);
    {
        const char *decision = s->project_mcp_decision ? s->project_mcp_decision : "";
        sqlite3_bind_text(st, 9, decision, -1, SQLITE_TRANSIENT);
    }
    sqlite3_bind_int64(st, 10, (sqlite3_int64)time(NULL));
}

static const char *INSERT_GROUP =
    "INSERT INTO groups(session_id,group_id,is_orphaned,is_archived,archived_at,idle_since,kind,fold_epoch,"
    "memory_created_at,memory_updated_at,memory_covers_to,fold_corpus_budget,"
    "fold_failure_state,fold_held,extract_summary_budget,title,ord) "
    "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?) "
    "ON CONFLICT(session_id,group_id) DO UPDATE SET is_orphaned=excluded.is_orphaned,"
    "is_archived=excluded.is_archived,archived_at=excluded.archived_at,"
    "idle_since=excluded.idle_since,"
    "kind=excluded.kind,"
    "fold_epoch=excluded.fold_epoch,memory_created_at=excluded.memory_created_at,"
    "memory_updated_at=excluded.memory_updated_at,memory_covers_to=excluded.memory_covers_to,"
    "fold_corpus_budget=excluded.fold_corpus_budget,"
    "fold_failure_state=excluded.fold_failure_state,fold_held=excluded.fold_held,"
    "extract_summary_budget=excluded.extract_summary_budget,title=excluded.title,ord=excluded.ord";

struct group_bind
{
    const struct edc_task_group *g;
    int64_t session_id;
    int ord;
};

static void bind_group(sqlite3_stmt *st, void *ctx)
{
    struct group_bind *b = ctx;
    const struct edc_task_group *g = b->g;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)b->session_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)g->group_id);
    sqlite3_bind_int(st, 3, g->is_orphaned ? 1 : 0);
    sqlite3_bind_int(st, 4, g->is_archived ? 1 : 0);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)g->archived_at);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)g->idle_since);
    bind_str(st, 7, edc_task_group_kind_name(g->kind));
    bind_num(st, 8, (double)g->fold_epoch);
    bind_num(st, 9, (double)g->memory_created_at);
    bind_num(st, 10, (double)g->memory_updated_at);
    bind_num(st, 11, (double)g->memory_covers_to);
    bind_num(st, 12, (double)g->fold_corpus_budget);
    sqlite3_bind_int(st, 13, g->fold_failures);
    sqlite3_bind_int(st, 14, g->fold_held ? 1 : 0);
    bind_num(st, 15, (double)g->extract_summary_budget);
    /* title is NOT NULL: bind_str() would bind SQL NULL for an empty string, so bind an
     * explicit zero-length text for untitled groups (same rule as sessions.workdir). */
    if (g->title && *g->title)
        sqlite3_bind_text(st, 16, g->title, -1, SQLITE_TRANSIENT);
    else
        sqlite3_bind_text(st, 16, "", 0, SQLITE_STATIC);
    sqlite3_bind_int(st, 17, b->ord);
}

static const char *INSERT_TASK =
    "INSERT INTO tasks(task_id,session_id,group_id,ord,description,raw_input,step,life,end_state,"
    "blocked_by,blocked_end,fail,is_group_leader,bg,tool_only,deferred_vars,memo_kind,sink,"
    "sink_group_id,fold_cut_task,fold_cut_turn,fold_cut_prefix,memo_cut_task,memo_cut_turn,"
    "memo_cut_prefix,forked_from_task_id,fork_point_completion_seq,output,completion_seq,"
    "tokens_prompt,tokens_completion,tokens_total,tokens_cached,last_total_tokens,last_fold_epoch,"
    "last_hist_len,last_turn_len,memo_seen_seq,memo_baseline_done,last_prefix_tokens,"
    "redirect_stdout,redirect_stderr,"
    "redirect_append,redirect_stderr_append,todos,todo_sync_gap,updated_at) "
    "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?) "
    "ON CONFLICT(task_id) DO UPDATE SET session_id=excluded.session_id,group_id=excluded.group_id,"
    "ord=excluded.ord,description=excluded.description,raw_input=excluded.raw_input,step=excluded.step,"
    "life=excluded.life,end_state=excluded.end_state,blocked_by=excluded.blocked_by,"
    "blocked_end=excluded.blocked_end,fail=excluded.fail,is_group_leader=excluded.is_group_leader,"
    "bg=excluded.bg,tool_only=excluded.tool_only,deferred_vars=excluded.deferred_vars,"
    "memo_kind=excluded.memo_kind,sink=excluded.sink,sink_group_id=excluded.sink_group_id,"
    "fold_cut_task=excluded.fold_cut_task,fold_cut_turn=excluded.fold_cut_turn,"
    "fold_cut_prefix=excluded.fold_cut_prefix,memo_cut_task=excluded.memo_cut_task,"
    "memo_cut_turn=excluded.memo_cut_turn,memo_cut_prefix=excluded.memo_cut_prefix,"
    "forked_from_task_id=excluded.forked_from_task_id,"
    "fork_point_completion_seq=excluded.fork_point_completion_seq,output=excluded.output,"
    "completion_seq=excluded.completion_seq,tokens_prompt=excluded.tokens_prompt,"
    "tokens_completion=excluded.tokens_completion,tokens_total=excluded.tokens_total,"
    "tokens_cached=excluded.tokens_cached,last_total_tokens=excluded.last_total_tokens,"
    "last_fold_epoch=excluded.last_fold_epoch,last_hist_len=excluded.last_hist_len,"
    "last_turn_len=excluded.last_turn_len,memo_seen_seq=excluded.memo_seen_seq,"
    "memo_baseline_done=excluded.memo_baseline_done,"
    "last_prefix_tokens=excluded.last_prefix_tokens,redirect_stdout=excluded.redirect_stdout,"
    "redirect_stderr=excluded.redirect_stderr,redirect_append=excluded.redirect_append,"
    "redirect_stderr_append=excluded.redirect_stderr_append,todos=excluded.todos,"
    "todo_sync_gap=excluded.todo_sync_gap,updated_at=excluded.updated_at";

struct task_bind
{
    const struct edc_task *t;
    int64_t session_id;
    int ord;
};

static void bind_task(sqlite3_stmt *st, void *ctx)
{
    struct task_bind *b = ctx;
    const struct edc_task *t = b->t;
    int i = 1;
    sqlite3_bind_int64(st, i++, (sqlite3_int64)t->task_id);
    sqlite3_bind_int64(st, i++, (sqlite3_int64)b->session_id);
    sqlite3_bind_int64(st, i++, (sqlite3_int64)t->group_id);
    sqlite3_bind_int(st, i++, b->ord);
    bind_str(st, i++, t->description ? t->description : "");
    bind_str(st, i++, t->raw_input);
    bind_str(st, i++, edc_task_step_name(t->step));
    bind_str(st, i++, edc_task_life_name(t->life));
    bind_str(st, i++, edc_task_end_name(t->end));
    bind_str(st, i++, t->blocked_by);
    if (t->end == EDC_END_BLOCKED)
        bind_str(st, i++, edc_task_end_name(t->blocked_end));
    else
        sqlite3_bind_null(st, i++);
    if (t->fail != EDC_FAIL_NONE)
        bind_str(st, i++, edc_task_fail_name(t->fail));
    else
        sqlite3_bind_null(st, i++);
    sqlite3_bind_int(st, i++, t->is_group_leader ? 1 : 0);
    sqlite3_bind_int(st, i++, t->is_background ? 1 : 0);
    sqlite3_bind_int(st, i++, t->tool_only ? 1 : 0);
    sqlite3_bind_int(st, i++, t->has_deferred_vars ? 1 : 0);
    bind_str(st, i++, t->memo_kind == EDC_MEMO_KIND_CURATE ? "curate"
                                                            : edc_task_memo_kind_name(t->memo_kind));
    bind_str(st, i++, edc_task_sink_name(t->sink));
    if (t->sink_group && t->sink_group->group_id > 0)
        sqlite3_bind_int64(st, i++, (sqlite3_int64)t->sink_group->group_id);
    else
        sqlite3_bind_null(st, i++);
    if (t->fold_cut_task_id > 0)
        sqlite3_bind_int64(st, i++, (sqlite3_int64)t->fold_cut_task_id);
    else
        sqlite3_bind_null(st, i++);
    bind_num(st, i++, (double)t->fold_cut_turn);
    bind_num(st, i++, (double)t->fold_cut_prefix);
    if (t->memo_cut_task_id > 0)
        sqlite3_bind_int64(st, i++, (sqlite3_int64)t->memo_cut_task_id);
    else
        sqlite3_bind_null(st, i++);
    bind_num(st, i++, (double)t->memo_cut_turn);
    bind_num(st, i++, (double)t->memo_cut_prefix);
    if (t->forked_from && t->forked_from->task_id > 0)
        sqlite3_bind_int64(st, i++, (sqlite3_int64)t->forked_from->task_id);
    else
        sqlite3_bind_null(st, i++);
    bind_num(st, i++, (double)t->fork_point_completion_seq);
    bind_str(st, i++, t->output);
    bind_num(st, i++, (double)t->completion_seq);
    bind_num(st, i++, (double)t->tokens_prompt);
    bind_num(st, i++, (double)t->tokens_completion);
    bind_num(st, i++, (double)t->tokens_total);
    bind_num(st, i++, (double)t->tokens_cached);
    bind_num(st, i++, (double)t->last_total_tokens);
    bind_num(st, i++, (double)t->last_fold_epoch);
    bind_num(st, i++, (double)t->last_hist_len);
    bind_num(st, i++, (double)t->last_turn_len);
    bind_num(st, i++, (double)t->memo_seen_seq);
    sqlite3_bind_int(st, i++, t->memo_baseline_done ? 1 : 0);
    bind_num(st, i++, (double)t->last_prefix_tokens);
    bind_str(st, i++, t->redirect_stdout);
    bind_str(st, i++, t->redirect_stderr);
    sqlite3_bind_int(st, i++, t->redirect_append ? 1 : 0);
    sqlite3_bind_int(st, i++, t->redirect_stderr_append ? 1 : 0);
    {
        if (t->todos)
        {
            char *txt = cJSON_PrintUnformatted(t->todos);
            bind_str(st, i++, txt);
            cJSON_free(txt);
        }
        else
            sqlite3_bind_null(st, i++);
    }
    bind_num(st, i++, (double)t->todo_sync_gap);
    sqlite3_bind_int64(st, i, (sqlite3_int64)time(NULL));
}

static const char *INSERT_DEP =
    "INSERT OR REPLACE INTO task_deps(target_task_id,source_task_id,type,completed,cancelled,"
    "injected,ord) VALUES(?,?,?,?,?,?,?)";

struct dep_bind
{
    int64_t target;
    const struct edc_task_dep *d;
    int ord;
};

static void bind_dep(sqlite3_stmt *st, void *ctx)
{
    struct dep_bind *b = ctx;
    const struct edc_task_dep *d = b->d;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)b->target);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)(d->source ? d->source->task_id : 0));
    bind_str(st, 3, edc_task_dep_type_name(d->type));
    sqlite3_bind_int(st, 4, d->completed ? 1 : 0);
    sqlite3_bind_int(st, 5, d->cancelled ? 1 : 0);
    sqlite3_bind_int(st, 6, d->injected ? 1 : 0);
    sqlite3_bind_int(st, 7, b->ord);
}

static const char *INSERT_TOOL_CALL =
    "INSERT OR REPLACE INTO task_tool_calls(task_id,ord,call_id,name,args,status) VALUES(?,?,?,?,?,?)";

static void bind_task_id(sqlite3_stmt *st, void *ctx)
{
    sqlite3_bind_int64(st, 1, *(const int64_t *)ctx);
}

struct tool_call_bind
{
    int64_t task_id;
    const struct edc_tool_call_record *rec;
    int ord;
};

static void bind_tool_call(sqlite3_stmt *st, void *ctx)
{
    struct tool_call_bind *b = ctx;
    const struct edc_tool_call_record *r = b->rec;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)b->task_id);
    sqlite3_bind_int(st, 2, b->ord);
    bind_str(st, 3, r->call_id);
    bind_str(st, 4, r->name);
    if (r->args)
    {
        char *txt = cJSON_PrintUnformatted(r->args);
        bind_str(st, 5, txt);
        cJSON_free(txt);
    }
    else
        sqlite3_bind_null(st, 5);
    bind_str(st, 6, r->status == TOOL_CALL_EXECUTING ? "executing" : "pending");
}

static const char *INSERT_TURN =
    "INSERT INTO turns(task_id,turn_ord,folded_prefix,memo_prefix,is_active,msg_count,token_count) "
    "VALUES(?,?,?,?,?,?,?) "
    "ON CONFLICT(task_id,turn_ord) DO UPDATE SET folded_prefix=excluded.folded_prefix,"
    "memo_prefix=excluded.memo_prefix,is_active=excluded.is_active,"
    "msg_count=(SELECT count(*) FROM messages WHERE task_id=excluded.task_id "
    "           AND turn_ord=excluded.turn_ord),"
    "token_count=(SELECT coalesce(sum(tokens),0) FROM messages WHERE task_id=excluded.task_id "
    "             AND turn_ord=excluded.turn_ord)";

struct turn_bind
{
    int64_t task_id;
    int turn_ord;
    const struct edc_turn *turn;
    int is_active;
};

static void bind_turn(sqlite3_stmt *st, void *ctx)
{
    struct turn_bind *b = ctx;
    const struct edc_turn *turn = b->turn;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)b->task_id);
    sqlite3_bind_int(st, 2, b->turn_ord);
    bind_num(st, 3, (double)turn->folded_prefix);
    bind_num(st, 4, (double)turn->memo_prefix);
    sqlite3_bind_int(st, 5, b->is_active);

    sqlite3_bind_int(st, 6, turn->msg_count);
    sqlite3_bind_int64(st, 7, (sqlite3_int64)edc_turn_tokens_from((struct edc_turn *)turn, 0));
}

static bool mark_seen_group(int64_t group_id)
{
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, "INSERT OR IGNORE INTO flush_seen_group(group_id) VALUES(?)", -1, &st,
                           NULL) != SQLITE_OK)
        return false;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)group_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

static bool mark_seen_task(int64_t task_id)
{
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, "INSERT OR IGNORE INTO flush_seen_task(task_id) VALUES(?)", -1, &st,
                           NULL) != SQLITE_OK)
        return false;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)task_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

static bool mark_seen_memo_entry(const char *entry_id)
{
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, "INSERT OR IGNORE INTO flush_seen_memo_entry(entry_id) VALUES(?)", -1, &st,
                           NULL) != SQLITE_OK)
        return false;
    bind_str(st, 1, entry_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

static bool mark_seen_memo_event(uint64_t seq)
{
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, "INSERT OR IGNORE INTO flush_seen_memo_event(seq) VALUES(?)", -1, &st, NULL) !=
        SQLITE_OK)
        return false;
    bind_num(st, 1, (double)seq);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

static bool bind_fold_files(sqlite3 *db, int64_t session_id, int64_t group_id, const char *kind,
                            const struct edc_fold_files *files, size_t count,
                            const char *(*at)(const struct edc_fold_files *, size_t))
{
    if (!count)
        return true;

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
                           "INSERT OR REPLACE INTO group_fold_files(session_id,group_id,kind,ord,path) "
                           "VALUES(?,?,?,?,?)", -1, &st, NULL) != SQLITE_OK)
        return false;

    bool ok = true;
    for (size_t i = 0; i < count; i++)
    {
        const char *path = at(files, i);
        if (!path)
            continue;
        sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)group_id);
        bind_str(st, 3, kind);
        sqlite3_bind_int(st, 4, (int)i);
        bind_str(st, 5, path);
        if (sqlite3_step(st) != SQLITE_DONE)
            ok = false;
        sqlite3_reset(st);
        if (!ok)
            break;
    }
    sqlite3_finalize(st);
    return ok;
}

static bool delete_group_fold_files(int64_t session_id, int64_t group_id)
{
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, "DELETE FROM group_fold_files WHERE session_id=? AND group_id=?", -1, &st,
                           NULL) != SQLITE_OK)
        return false;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)group_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

static bool delete_turns_from(int64_t task_id, int keep)
{
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, "DELETE FROM turns WHERE task_id=? AND turn_ord>=?", -1, &st, NULL) !=
        SQLITE_OK)
        return false;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)task_id);
    sqlite3_bind_int(st, 2, keep);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

static bool delete_stale(int64_t session_id, bool memo_flushed)
{
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db,
                           "DELETE FROM tasks WHERE session_id=? AND task_id NOT IN "
                           "(SELECT task_id FROM flush_seen_task)",
                           -1, &st, NULL) != SQLITE_OK)
        return false;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
    bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok)
        return false;

    st = NULL;
    if (sqlite3_prepare_v2(g_db,
                           "DELETE FROM groups WHERE session_id=? AND group_id NOT IN "
                           "(SELECT group_id FROM flush_seen_group)",
                           -1, &st, NULL) != SQLITE_OK)
        return false;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
    ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok || !memo_flushed)
        return ok;

    st = NULL;
    if (sqlite3_prepare_v2(g_db,
                           "DELETE FROM memo_entries WHERE session_id=? AND entry_id NOT IN "
                           "(SELECT entry_id FROM flush_seen_memo_entry)",
                           -1, &st, NULL) != SQLITE_OK)
        return false;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
    ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok)
        return false;

    st = NULL;
    if (sqlite3_prepare_v2(g_db,
                           "DELETE FROM memo_events WHERE session_id=? AND seq NOT IN "
                           "(SELECT seq FROM flush_seen_memo_event)",
                           -1, &st, NULL) != SQLITE_OK)
        return false;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
    ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

static bool flush_turn(sqlite3 *db, int64_t task_id, int turn_ord, const struct edc_turn *turn,
                      int is_active)
{
    struct turn_bind tb = {task_id, turn_ord, turn, is_active};
    return run_stmt(db, INSERT_TURN, "turn", bind_turn, &tb);
}

static bool flush_task(sqlite3 *db, int64_t session_id, const struct edc_task *t, int ord)
{
    if (!t || t->task_id <= 0)
        return true;

    struct task_bind tb = {t, session_id, ord};
    if (!run_stmt(db, INSERT_TASK, "task", bind_task, &tb))
        return false;
    if (!mark_seen_task(t->task_id))
        return false;

    {
        int i = 0;
        for (const struct edc_task_dep *d = t->deps; d; d = d->next)
        {
            struct dep_bind db_ind = {t->task_id, d, i++};
            if (!run_stmt(db, INSERT_DEP, "dep", bind_dep, &db_ind))
                return false;
        }
    }

    {
        int64_t tid = t->task_id;
        if (!run_stmt(db, "DELETE FROM task_tool_calls WHERE task_id=?", "tool_call clear", bind_task_id, &tid))
            return false;
        int i = 0;
        for (const struct edc_tool_call_record *c = t->tool_calls; c; c = c->next)
        {
            struct tool_call_bind cb = {t->task_id, c, i++};
            if (!run_stmt(db, INSERT_TOOL_CALL, "tool_call", bind_tool_call, &cb))
                return false;
        }
    }

    int turn_ord = 0;
    for (size_t qi = t->turns.head; qi < t->turns.tail; qi++)
    {
        if (!flush_turn(db, t->task_id, turn_ord, t->turns.data[qi], 0))
            return false;
        turn_ord++;
    }
    if (t->active_turn)
    {
        if (!flush_turn(db, t->task_id, turn_ord, t->active_turn, 1))
            return false;
        turn_ord++;
    }

    return delete_turns_from(t->task_id, turn_ord);
}

static bool flush_memo(sqlite3 *db, int64_t session_id, const struct edc_session_memory *memo)
{
    if (!memo)
        return true;

    {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db,
                               "UPDATE sessions SET memo_next_seq=?, memo_next_entry_id=?, "
                               "memo_pruned_before=? WHERE session_id=?", -1, &st, NULL) != SQLITE_OK)
            return false;
        sqlite3_bind_int64(st, 1, (sqlite3_int64)memo->next_seq);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)memo->next_entry_id);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)memo->pruned_before);
        sqlite3_bind_int64(st, 4, (sqlite3_int64)session_id);
        const bool ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
        if (!ok)
            return false;
    }

    for (size_t i = 0; i < memo->event_count; i++)
    {
        const struct edc_memo_event *e = &memo->events[i];
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db,
                               "INSERT OR REPLACE INTO memo_events(session_id,seq,ts,entry_id,"
                               "kind,title,summary,changed) VALUES(?,?,?,?,?,?,?,?)", -1, &st, NULL) != SQLITE_OK)
            return false;
        sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
        bind_num(st, 2, (double)e->seq);
        bind_num(st, 3, (double)e->ts);
        bind_str(st, 4, e->entry_id);
        bind_str(st, 5, edc_memo_event_kind_name(e->kind));
        bind_str(st, 6, e->title);
        bind_str(st, 7, e->summary);
        sqlite3_bind_int64(st, 8, (sqlite3_int64)e->changed);
        const bool ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
        if (!ok)
            return false;
        if (!mark_seen_memo_event(e->seq))
            return false;
    }

    for (size_t i = 0; i < memo->entry_count; i++)
    {
        const struct edc_memo_entry *e = &memo->entries[i];
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db,
                               "INSERT INTO memo_entries(session_id,entry_id,title,"
                               "summary,sources,proposed_by,created_seq,updated_seq,"
                               "created_at,updated_at,superseded,get_count,search_count) "
                               "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?) "
                               "ON CONFLICT(session_id,entry_id) DO UPDATE SET "
                               "title=excluded.title,summary=excluded.summary,"
                               "sources=excluded.sources,proposed_by=excluded.proposed_by,"
                               "created_seq=excluded.created_seq,updated_seq=excluded.updated_seq,"
                               "created_at=excluded.created_at,updated_at=excluded.updated_at,"
                               "superseded=excluded.superseded,get_count=excluded.get_count,"
                               "search_count=excluded.search_count",
                               -1, &st, NULL) != SQLITE_OK)
            return false;
        sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
        bind_str(st, 2, e->id);
        bind_str(st, 3, e->title);
        bind_str(st, 4, e->summary);
        bind_str(st, 5, e->sources);
        bind_str(st, 6, e->proposed_by);
        bind_num(st, 7, (double)e->created_seq);
        bind_num(st, 8, (double)e->updated_seq);
        bind_num(st, 9, (double)e->created_at);
        bind_num(st, 10, (double)e->updated_at);
        sqlite3_bind_int(st, 11, e->superseded ? 1 : 0);
        bind_num(st, 12, (double)e->get_count);
        bind_num(st, 13, (double)e->search_count);
        const bool ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
        if (!ok)
            return false;
        if (!mark_seen_memo_entry(e->id))
            return false;
    }
    return true;
}

static int64_t pages_written_now(int64_t *page_size_out)
{
    int cur = 0, hiwtr = 0;
    if (sqlite3_db_status(g_db, SQLITE_DBSTATUS_CACHE_WRITE, &cur, &hiwtr, 0) != SQLITE_OK)
        return -1;
    sqlite3_stmt *st = NULL;
    int64_t page_size = 0;
    if (sqlite3_prepare_v2(g_db, "PRAGMA page_size", -1, &st, NULL) == SQLITE_OK)
    {
        if (sqlite3_step(st) == SQLITE_ROW)
            page_size = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    if (page_size <= 0)
        return -1;
    if (page_size_out)
        *page_size_out = page_size;
    return (int64_t)cur;
}

bool edc_state_store_flush_measured(struct edc_session *session, struct edc_scheduler *sched,
                                    struct edc_state_flush_cost *out)
{
    if (out)
    {
        out->io_bytes = -1;
        out->rows = -1;
    }

    if (!g_db || !session || session->session_id <= 0)
        return false;

    int64_t page_size = 0;
    const int64_t pages_before = out ? pages_written_now(&page_size) : -1;
    const int rows_before = out ? sqlite3_total_changes(g_db) : 0;

    const int64_t session_id = session->session_id;
    bool ok = false;

    if (!exec_sql(g_db, "BEGIN IMMEDIATE", "flush BEGIN"))
        return false;

    /* Fork chains make tasks reference each other, so their FK checks cannot be
     * satisfied in arbitrary insert order. Deferring them to COMMIT is exactly what that
     * pragma is for; it resets at the end of the transaction. */
    if (!exec_sql(g_db, "PRAGMA defer_foreign_keys=ON", "flush defer_foreign_keys"))
        goto rollback;

    {
        if (!exec_sql(g_db,
                      "CREATE TEMP TABLE IF NOT EXISTS flush_seen_group(group_id INTEGER PRIMARY KEY);"
                      "CREATE TEMP TABLE IF NOT EXISTS flush_seen_task(task_id INTEGER PRIMARY KEY);"
                      "CREATE TEMP TABLE IF NOT EXISTS flush_seen_memo_entry(entry_id TEXT PRIMARY KEY);"
                      "CREATE TEMP TABLE IF NOT EXISTS flush_seen_memo_event(seq INTEGER PRIMARY KEY);"
                      "DELETE FROM flush_seen_group;"
                      "DELETE FROM flush_seen_task;"
                      "DELETE FROM flush_seen_memo_entry;"
                      "DELETE FROM flush_seen_memo_event;",
                      "flush seen-sets"))
            goto rollback;
    }

    {
        struct session_bind sb = {session, session_id};
        if (!run_stmt(g_db, INSERT_SESSION, "session row", bind_session, &sb))
            goto rollback;
    }

    {
        struct edc_task_group *g;
        int ord = 0;
        DL_FOREACH(session->groups, g)
        {
            struct group_bind gb = {g, session_id, ord++};
            if (!run_stmt(g_db, INSERT_GROUP, "group", bind_group, &gb))
                goto rollback;
            if (!mark_seen_group(g->group_id))
                goto rollback;
            if (!delete_group_fold_files(session_id, g->group_id))
                goto rollback;

            if (g->fold_files &&
                !bind_fold_files(g_db, session_id, g->group_id, "modified", g->fold_files,
                                 edc_fold_files_modified_count(g->fold_files),
                                 edc_fold_files_modified_at))
                goto rollback;
            if (g->fold_files &&
                !bind_fold_files(g_db, session_id, g->group_id, "read", g->fold_files,
                                 edc_fold_files_read_count(g->fold_files),
                                 edc_fold_files_read_at))
                goto rollback;
        }
    }

    {
        struct edc_task_group *g;
        int ord = 0;
        DL_FOREACH(session->groups, g)
        {
            struct edc_task *t;
            LL_FOREACH2(g->members, t, group_next)
            {
                if (!flush_task(g_db, session_id, t, ord++))
                    goto rollback;
            }
        }
    }

    const bool memo_flushed = (session->memo != NULL);
    if (!flush_memo(g_db, session_id, session->memo))
        goto rollback;

    if (!delete_stale(session_id, memo_flushed))
        goto rollback;

    if (!exec_sql(g_db, "COMMIT", "flush COMMIT"))
        goto rollback;

    ok = true;
    goto done;

rollback:
    exec_sql(g_db, "ROLLBACK", "flush ROLLBACK");
done:
    if (out)
    {
        const int64_t pages_after = pages_written_now(NULL);
        out->io_bytes = (pages_before >= 0 && pages_after >= 0)
                            ? (pages_after - pages_before) * page_size
                            : -1;
        out->rows = (int64_t)(sqlite3_total_changes(g_db) - rows_before);
    }
    return ok;
}

bool edc_state_store_flush(struct edc_session *session, struct edc_scheduler *sched)
{
    return edc_state_store_flush_measured(session, sched, NULL);
}

static const char *col_str(sqlite3_stmt *st, int i)
{
    return sqlite3_column_type(st, i) == SQLITE_NULL ? NULL : (const char *)sqlite3_column_text(st, i);
}

struct load_task_ctx
{
    cJSON *task;
};

static const char *SELECT_TASK_COLS =
    "task_id,group_id,session_id,description,raw_input,step,life,end_state,blocked_by,"
    "blocked_end,fail,is_group_leader,bg,tool_only,deferred_vars,memo_kind,sink,sink_group_id,"
    "fold_cut_task,fold_cut_turn,fold_cut_prefix,memo_cut_task,memo_cut_turn,memo_cut_prefix,"
    "forked_from_task_id,fork_point_completion_seq,output,completion_seq,tokens_prompt,"
    "tokens_completion,tokens_total,tokens_cached,last_total_tokens,last_fold_epoch,last_hist_len,"
    "last_turn_len,memo_seen_seq,memo_baseline_done,last_prefix_tokens,redirect_stdout,redirect_stderr,redirect_append,"
    "redirect_stderr_append,todos,todo_sync_gap";

static bool session_exists(int64_t session_id)
{
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, "SELECT 1 FROM sessions WHERE session_id=?", -1, &st, NULL) != SQLITE_OK)
        return false;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
    const bool found = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return found;
}

struct load_task_slot
{
    int64_t id;
    struct edc_task *task;
    struct load_task_slot *next;
};

struct load_group_slot
{
    int64_t id;
    struct edc_task_group *group;
    struct load_group_slot *next;
};

#define LOAD_MAP_BUCKETS 128

static unsigned load_map_bucket(int64_t id)
{
    uint64_t x = (uint64_t)id;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return (unsigned)(x % LOAD_MAP_BUCKETS);
}

static void load_task_put(struct load_task_slot **map, int64_t id, struct edc_task *task)
{
    unsigned b = load_map_bucket(id);
    struct load_task_slot *e = calloc(1, sizeof(*e));
    e->id = id;
    e->task = task;
    e->next = map[b];
    map[b] = e;
}

static struct edc_task *load_task_get(struct load_task_slot **map, int64_t id)
{
    if (id <= 0)
        return NULL;
    for (struct load_task_slot *e = map[load_map_bucket(id)]; e; e = e->next)
        if (e->id == id)
            return e->task;
    return NULL;
}

static void load_task_map_free(struct load_task_slot **map)
{
    for (int i = 0; i < LOAD_MAP_BUCKETS; i++)
    {
        struct load_task_slot *e = map[i];
        while (e)
        {
            struct load_task_slot *next = e->next;
            free(e);
            e = next;
        }
    }
}

static void load_group_put(struct load_group_slot **map, int64_t id, struct edc_task_group *group)
{
    unsigned b = load_map_bucket(id);
    struct load_group_slot *e = calloc(1, sizeof(*e));
    e->id = id;
    e->group = group;
    e->next = map[b];
    map[b] = e;
}

static struct edc_task_group *load_group_get(struct load_group_slot **map, int64_t id)
{
    if (id <= 0)
        return NULL;
    for (struct load_group_slot *e = map[load_map_bucket(id)]; e; e = e->next)
        if (e->id == id)
            return e->group;
    return NULL;
}

static void load_group_map_free(struct load_group_slot **map)
{
    for (int i = 0; i < LOAD_MAP_BUCKETS; i++)
    {
        struct load_group_slot *e = map[i];
        while (e)
        {
            struct load_group_slot *next = e->next;
            free(e);
            e = next;
        }
    }
}

static int64_t col_i64(sqlite3_stmt *st, int i)
{
    return sqlite3_column_type(st, i) == SQLITE_NULL ? 0 : sqlite3_column_int64(st, i);
}

static void load_detach_from_groups(struct edc_session *session, struct edc_task *task, int64_t task_id,
                                   struct edc_task_group *only_group)
{
    if (!session || !task)
        return;
    struct edc_task_group *g;
    DL_FOREACH(session->groups, g)
    {
        if (only_group && g != only_group)
            continue;
        struct edc_task *prev = NULL;
        struct edc_task *t = g->members;
        while (t && t != task)
        {
            prev = t;
            t = t->group_next;
        }
        if (t == task)
        {
            if (prev)
                prev->group_next = task->group_next;
            else
                g->members = task->group_next;
            task->group_next = NULL;
            task->group = NULL;
            if (g->member_count > 0)
                g->member_count--;
            log_warn("load: task %" PRId64 " detached from group %" PRId64 " (a task belongs to one group only)",
                     (int64_t)task_id, (int64_t)g->group_id);
        }
    }
}

static void load_reconcile_deps(struct edc_task **tasks, size_t count)
{
    for (size_t i = 0; i < count; i++)
    {
        struct edc_task *task = tasks[i];
        if (!task)
            continue;

        struct edc_task_dep *dep;
        LL_FOREACH(task->deps, dep)
        {
            if (dep->cancelled || dep->completed || !dep->source)
                continue;
            if (edc_task_is_finished(dep->source) && !edc_task_is_completed(dep->source))
            {
                if (edc_task_is_cancelled(dep->source))
                    edc_task_on_dep_cancelled(task, dep->source);
                else
                    edc_task_on_dep_failed(task, dep->source);
            }
            else if (edc_task_is_completed(dep->source) && dep->type == TASK_DEP_UNLESS)
            {
                edc_task_on_dep_completed(task, dep->source);
            }
        }

        size_t total = 0, completed = 0;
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
        if (edc_task_awaits_deps(task) && completed >= total)
            edc_task_mark_ready(task);
    }
}

bool edc_state_store_load(struct edc_session *session, struct edc_scheduler *sched)
{
    if (!g_db || !session || session->session_id <= 0)
        return false;

    const int64_t session_id = session->session_id;
    if (!session_exists(session_id))
        return false;

    session->groups = NULL;
    session->active_task = NULL;
    session->foreground_group = NULL;

    struct load_task_slot *task_map[LOAD_MAP_BUCKETS] = {0};
    struct load_group_slot *group_map[LOAD_MAP_BUCKETS] = {0};
    struct edc_task **tasks = NULL;
    size_t task_count = 0, task_cap = 0;
    int64_t active_task_id = 0;
    int64_t foreground_group_id = 0;
    bool ok = false;

    {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(g_db,
                               "SELECT name,created_at,last_active,workdir,active_task_id,"
                               "foreground_group_id,next_completion_seq,memo_next_seq,"
                               "memo_next_entry_id,memo_pruned_before,project_mcp_decision "
                               "FROM sessions WHERE session_id=?",
                               -1, &st, NULL) != SQLITE_OK)
            goto done;
        sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
        if (sqlite3_step(st) != SQLITE_ROW)
        {
            sqlite3_finalize(st);
            goto done;
        }
        const char *name = col_str(st, 0);
        if (name && *name)
        {
            if (session->name)
                sdsfree(session->name);
            session->name = sdsnew(name);
        }
        session->created_at = (uint64_t)col_i64(st, 1);
        session->last_active = (uint64_t)col_i64(st, 2);
        active_task_id = col_i64(st, 4);
        foreground_group_id = col_i64(st, 5);
        session->next_completion_seq = (uint32_t)col_i64(st, 6);

        const char *workdir = col_str(st, 3);
        if (workdir && *workdir)
        {
            EdcError *werr = NULL;
            if (!edc_session_set_workdir(session, workdir, &werr))
            {
                log_warn("load: session %s cannot restore working directory '%s': %s",
                         edc_id_str(session_id), workdir, werr ? werr->message : "unknown");
                if (werr)
                    edc_error_free(werr);
            }
        }
        else
        {
            sds cwd = edc_cwd();
            EdcError *werr = NULL;
            if (!edc_session_set_workdir(session, cwd, &werr))
            {
                log_warn("load: session %s cannot bind launch directory '%s': %s",
                         edc_id_str(session_id), cwd, werr ? werr->message : "unknown");
                edc_error_free(werr);
            }
            sdsfree(cwd);
        }

        {
            const char *decision = col_str(st, 10);
            if (decision && *decision)
                edc_session_set_project_mcp_decision(session, decision);
        }

        edc_session_memory_free(session->memo);
        session->memo = edc_session_memory_new();
        if (!session->memo)
        {
            sqlite3_finalize(st);
            goto done;
        }
        session->memo->session_id = (int64_t)session_id;
        session->memo->next_seq = (uint64_t)col_i64(st, 7);
        session->memo->next_entry_id = (uint64_t)col_i64(st, 8);
        session->memo->pruned_before = (uint64_t)col_i64(st, 9);
        sqlite3_finalize(st);
    }

    {
        char sql[1024];
        snprintf(sql, sizeof(sql), "SELECT %s FROM tasks WHERE session_id=? ORDER BY task_id",
                 SELECT_TASK_COLS);
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK)
            goto done;
        sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
        while (sqlite3_step(st) == SQLITE_ROW)
        {
            const int64_t task_id = col_i64(st, 0);
            if (task_id <= 0)
                continue;

            const char *desc = col_str(st, 3);
            struct edc_task *task = edc_task_new(task_id, session_id, col_i64(st, 1), desc ? desc : "",
                                                 edc_channel_adapter);
            if (!task)
                continue;

            const char *raw_input = col_str(st, 4);
            if (raw_input && *raw_input)
                task->raw_input = sdsnew(raw_input);

            task->step = edc_task_classify_step(col_str(st, 5));
            task->life = edc_task_classify_life(col_str(st, 6));
            task->sink = edc_task_classify_sink(col_str(st, 16));
            if (task->life == EDC_LIFE_ALIVE)
            {
                if (edc_task_is_memory_sink(task))
                    task->step = EDC_TASKSTEP_READY;
                else
                    task->life = EDC_LIFE_INTERRUPTED;
            }

            task->end = edc_task_classify_end(col_str(st, 7));
            if (task->end == EDC_END_NONE)
            {
                if (task->life == EDC_LIFE_INTERRUPTED)
                    task->end = EDC_END_INTERRUPTED;
                else if (task->life == EDC_LIFE_CANCELLED)
                    task->end = EDC_END_STOPPED;
                else if (task->life == EDC_LIFE_ERROR)
                    task->end = EDC_END_FAILED;
            }
            if (task->end == EDC_END_BLOCKED)
            {
                const char *by = col_str(st, 8);
                if (by && *by)
                    task->blocked_by = strdup(by);
                task->blocked_end = edc_task_classify_end(col_str(st, 9));
            }
            task->fail = edc_task_classify_fail(col_str(st, 10));

            task->is_group_leader = sqlite3_column_int(st, 11) != 0;
            task->is_background = sqlite3_column_int(st, 12) != 0;
            task->tool_only = sqlite3_column_int(st, 13) != 0;
            task->has_deferred_vars = sqlite3_column_int(st, 14) != 0;
            task->memo_kind = edc_task_classify_memo_kind(col_str(st, 15));
            task->fold_cut_task_id = col_i64(st, 18);
            task->fold_cut_turn = (uint32_t)col_i64(st, 19);
            task->fold_cut_prefix = (uint32_t)col_i64(st, 20);
            task->memo_cut_task_id = col_i64(st, 21);
            task->memo_cut_turn = (uint32_t)col_i64(st, 22);
            task->memo_cut_prefix = (uint32_t)col_i64(st, 23);
            task->fork_point_completion_seq = (uint32_t)col_i64(st, 25);
            {
                const char *output = col_str(st, 26);
                if (output)
                    task->output = sdsnew(output);
            }
            task->completion_seq = (uint32_t)col_i64(st, 27);
            task->tokens_prompt = (int64_t)col_i64(st, 28);
            task->tokens_completion = (int64_t)col_i64(st, 29);
            task->tokens_total = (int64_t)col_i64(st, 30);
            task->tokens_cached = (int64_t)col_i64(st, 31);
            task->last_total_tokens = (int64_t)col_i64(st, 32);
            task->last_fold_epoch = (uint32_t)col_i64(st, 33);
            task->last_hist_len = (int)col_i64(st, 34);
            task->last_turn_len = (int)col_i64(st, 35);
            task->memo_seen_seq = (uint64_t)col_i64(st, 36);
            task->memo_baseline_done = sqlite3_column_int(st, 37) != 0;
            task->last_prefix_tokens = (uint64_t)col_i64(st, 38);
            {
                const char *rout = col_str(st, 39);
                if (rout)
                    task->redirect_stdout = sdsnew(rout);
                const char *rerr = col_str(st, 40);
                if (rerr)
                    task->redirect_stderr = sdsnew(rerr);
            }
            task->redirect_append = sqlite3_column_int(st, 41) != 0;
            task->redirect_stderr_append = sqlite3_column_int(st, 42) != 0;
            {
                const char *todos = col_str(st, 43);
                if (todos)
                {
                    cJSON *parsed = cJSON_Parse(todos);
                    if (parsed)
                        task->todos = parsed;
                }
            }
            task->todo_sync_gap = (int)col_i64(st, 44);

            load_task_put(task_map, task_id, task);
            if (task_count == task_cap)
            {
                size_t ncap = task_cap ? task_cap * 2 : 16;
                struct edc_task **grown = realloc(tasks, ncap * sizeof(*grown));
                if (!grown)
                {
                    edc_task_free(task);
                    continue;
                }
                tasks = grown;
                task_cap = ncap;
            }
            tasks[task_count++] = task;
        }
        sqlite3_finalize(st);
    }

    {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(g_db,
                               "SELECT task_id,forked_from_task_id FROM tasks "
                               "WHERE session_id=? AND forked_from_task_id IS NOT NULL",
                               -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
            while (sqlite3_step(st) == SQLITE_ROW)
            {
                struct edc_task *task = load_task_get(task_map, col_i64(st, 0));
                struct edc_task *parent = load_task_get(task_map, col_i64(st, 1));
                if (task && parent)
                    task->forked_from = parent;
            }
        }
        sqlite3_finalize(st);
    }

    {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(g_db, "SELECT group_id,is_orphaned,is_archived,archived_at,idle_since,kind,memory,fold_epoch,"
                                     "memory_created_at,memory_updated_at,memory_covers_to,"
                                     "fold_corpus_budget,fold_failure_state,fold_held,extract_summary_budget,title "
                                     "FROM groups WHERE session_id=? ORDER BY ord",
                               -1, &st, NULL) != SQLITE_OK)
            goto done;
        sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
        while (sqlite3_step(st) == SQLITE_ROW)
        {
            const int64_t group_id = col_i64(st, 0);
            const bool is_orph = sqlite3_column_int(st, 1) != 0;

            struct edc_task *leader = load_task_get(task_map, group_id);
            if (!leader && is_orph)
            {
                sqlite3_stmt *m = NULL;
                if (sqlite3_prepare_v2(g_db,
                                       "SELECT task_id FROM tasks WHERE session_id=? AND group_id=? "
                                       "ORDER BY ord LIMIT 1", -1, &m, NULL) == SQLITE_OK)
                {
                    sqlite3_bind_int64(m, 1, (sqlite3_int64)session_id);
                    sqlite3_bind_int64(m, 2, (sqlite3_int64)group_id);
                    if (sqlite3_step(m) == SQLITE_ROW)
                        leader = load_task_get(task_map, col_i64(m, 0));
                }
                sqlite3_finalize(m);
            }
            if (!leader)
            {
                log_warn("load: group %" PRId64 " has no member to lead it -- skipped",
                         (int64_t)group_id);
                continue;
            }

            load_detach_from_groups(session, leader, leader->task_id, NULL);

            struct edc_task_group *group = edc_task_group_new(leader);
            if (!group)
                continue;

            if (group_id > 0 && group->group_id != group_id)
            {
                group->group_id = group_id;
                struct edc_task *m;
                LL_FOREACH2(group->members, m, group_next)
                    m->group_id = group_id;
            }
            if (is_orph)
                group->is_orphaned = true;
            group->is_archived = sqlite3_column_int(st, 2) != 0;
            group->archived_at = (uint64_t)col_i64(st, 3);
            const time_t saved_idle_since = (time_t)col_i64(st, 4);
            group->kind = edc_task_group_classify_kind(col_str(st, 5));
            {
                const char *mem = col_str(st, 6);
                group->memory_tokens = mem ? edc_token_estimate_text(mem) : 0;
            }
            group->fold_epoch = (uint32_t)col_i64(st, 7);
            group->memory_created_at = (uint64_t)col_i64(st, 8);
            group->memory_updated_at = (uint64_t)col_i64(st, 9);
            group->memory_covers_to = (uint64_t)col_i64(st, 10);
            group->fold_corpus_budget = col_i64(st, 11);
            group->fold_failures = sqlite3_column_int(st, 12);
            group->fold_held = sqlite3_column_int(st, 13) != 0;
            group->extract_summary_budget = col_i64(st, 14);
            {
                const char *title = col_str(st, 15);
                if (title && *title)
                    edc_task_group_set_title(group, title);
            }

            {
                sqlite3_stmt *m = NULL;
                if (sqlite3_prepare_v2(g_db, "SELECT task_id FROM tasks WHERE session_id=? AND "
                                             "group_id=? ORDER BY ord", -1, &m, NULL) == SQLITE_OK)
                {
                    sqlite3_bind_int64(m, 1, (sqlite3_int64)session_id);
                    sqlite3_bind_int64(m, 2, (sqlite3_int64)group_id);
                    while (sqlite3_step(m) == SQLITE_ROW)
                    {
                        const int64_t mid = col_i64(m, 0);
                        if (mid <= 0 || mid == leader->task_id)
                            continue;
                        struct edc_task *mt = load_task_get(task_map, mid);
                        if (!mt)
                            continue;
                        load_detach_from_groups(session, mt, mid, NULL);
                        edc_task_group_add_task(group, mt);
                    }
                }
                sqlite3_finalize(m);
            }

            {
                sqlite3_stmt *f = NULL;
                if (sqlite3_prepare_v2(g_db,
                                       "SELECT kind,path FROM group_fold_files "
                                       "WHERE session_id=? AND group_id=? ORDER BY kind,ord",
                                       -1, &f, NULL) == SQLITE_OK)
                {
                    sqlite3_bind_int64(f, 1, (sqlite3_int64)session_id);
                    sqlite3_bind_int64(f, 2, (sqlite3_int64)group_id);
                    while (sqlite3_step(f) == SQLITE_ROW)
                    {
                        const char *kind = col_str(f, 0);
                        const char *path = col_str(f, 1);
                        if (!kind || !path || !*path)
                            continue;
                        if (!group->fold_files)
                            group->fold_files = edc_fold_files_new();
                        if (strcmp(kind, "modified") == 0)
                            edc_fold_files_add_modified(group->fold_files, path);
                        else if (strcmp(kind, "read") == 0)
                            edc_fold_files_add_read(group->fold_files, path);
                    }
                }
                sqlite3_finalize(f);
            }

            group->idle_since = saved_idle_since;

            edc_session_add_group(session, group);
            load_group_put(group_map, group_id, group);
        }
        sqlite3_finalize(st);
    }

    {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(g_db,
                               "SELECT task_id,sink_group_id FROM tasks "
                               "WHERE session_id=? AND sink_group_id IS NOT NULL", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
            while (sqlite3_step(st) == SQLITE_ROW)
            {
                struct edc_task *task = load_task_get(task_map, col_i64(st, 0));
                if (task)
                    task->sink_group = load_group_get(group_map, col_i64(st, 1));
            }
        }
        sqlite3_finalize(st);
    }

    {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(g_db,
                               "SELECT target_task_id,source_task_id,type,completed,cancelled,injected "
                               "FROM task_deps WHERE target_task_id IN "
                               "(SELECT task_id FROM tasks WHERE session_id=?) ORDER BY target_task_id,ord",
                               -1, &st, NULL) != SQLITE_OK)
            goto done;
        sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
        while (sqlite3_step(st) == SQLITE_ROW)
        {
            const int64_t tid = col_i64(st, 0);
            const int64_t src_id = col_i64(st, 1);
            const edc_task_dep_type dt = edc_task_classify_dep_type(col_str(st, 2));
            const bool completed = sqlite3_column_int(st, 3) != 0;
            const bool cancelled = sqlite3_column_int(st, 4) != 0;
            const bool injected = sqlite3_column_int(st, 5) != 0;

            struct edc_task *target = load_task_get(task_map, tid);
            if (!target)
                continue;
            struct edc_task *source = load_task_get(task_map, src_id);
            if (!source)
            {
                if (sched)
                    edc_scheduler_add_pending_dep(sched, tid, src_id, dt, completed, cancelled, injected);
                continue;
            }

            edc_task_add_dependency(target, source, dt);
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
        sqlite3_finalize(st);
    }

    load_reconcile_deps(tasks, task_count);

    {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(g_db,
                               "SELECT task_id,call_id,name,args,status FROM task_tool_calls "
                               "WHERE task_id IN (SELECT task_id FROM tasks WHERE session_id=?) "
                               "ORDER BY task_id,ord", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
            while (sqlite3_step(st) == SQLITE_ROW)
            {
                struct edc_task *task = load_task_get(task_map, col_i64(st, 0));
                if (!task)
                    continue;
                const char *args = col_str(st, 3);
                cJSON *parsed = args ? cJSON_Parse(args) : NULL;
                struct edc_tool_call_record *rec =
                    edc_task_tool_call_add(task, col_str(st, 1), col_str(st, 2), parsed);
                if (rec)
                {
                    const char *status = col_str(st, 4);
                    rec->status = (status && strcmp(status, "executing") == 0) ? TOOL_CALL_EXECUTING
                                                                              : TOOL_CALL_PENDING;
                }
                if (parsed)
                    cJSON_Delete(parsed);
            }
        }
        sqlite3_finalize(st);
    }

    {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(g_db,
                               "SELECT t.task_id,t.turn_ord,t.folded_prefix,t.memo_prefix,t.is_active,"
                               "t.msg_count FROM turns t JOIN tasks k ON k.task_id=t.task_id "
                               "WHERE k.session_id=? ORDER BY t.task_id,t.turn_ord", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
            while (sqlite3_step(st) == SQLITE_ROW)
            {
                struct edc_task *task = load_task_get(task_map, col_i64(st, 0));
                if (!task)
                    continue;
                const int ord = (int)col_i64(st, 1);
                struct edc_turn *turn = edc_turn_new_for(session_id, task->group_id, task->task_id, ord);
                if (!turn)
                    continue;
                turn->folded_prefix = (int)col_i64(st, 2);
                turn->memo_prefix = (int)col_i64(st, 3);
                turn->msg_count = (int)col_i64(st, 5);

                if (sqlite3_column_int(st, 4) != 0)
                    task->active_turn = turn;
                else
                    edc_task_add_turn(task, turn);
            }
        }
        sqlite3_finalize(st);
    }

    session->active_task = load_task_get(task_map, active_task_id);
    session->foreground_group = load_group_get(group_map, foreground_group_id);

    {
        struct edc_task_group *g;
        DL_FOREACH(session->groups, g)
            edc_task_group_rebuild_history(g);
    }

    {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(g_db, "SELECT seq,ts,entry_id,kind,title,summary,changed FROM memo_events "
                                     "WHERE session_id=? ORDER BY seq", -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
            while (sqlite3_step(st) == SQLITE_ROW)
                edc_session_memory_restore_event(session->memo, (uint64_t)col_i64(st, 0),
                                                 (uint64_t)col_i64(st, 1), col_str(st, 2), col_str(st, 3),
                                                 col_str(st, 4), col_str(st, 5),
                                                 (uint32_t)sqlite3_column_int64(st, 6));
        }
        sqlite3_finalize(st);
    }
    {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(g_db, "SELECT entry_id,title,summary,sources,proposed_by,"
                                     "created_seq,updated_seq,created_at,updated_at,get_count,search_count,superseded "
                                     "FROM memo_entries WHERE session_id=? ORDER BY entry_id",
                               -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
            while (sqlite3_step(st) == SQLITE_ROW)
                edc_session_memory_restore_entry(session->memo, col_str(st, 0), col_str(st, 1),
                                                 col_str(st, 2), col_str(st, 3), col_str(st, 4),
                                                 (uint64_t)col_i64(st, 5), (uint64_t)col_i64(st, 6),
                                                 (uint64_t)col_i64(st, 7), (uint64_t)col_i64(st, 8),
                                                 (uint64_t)col_i64(st, 9),
                                                 (uint64_t)col_i64(st, 10),
                                                 sqlite3_column_int(st, 11) != 0);
        }
        sqlite3_finalize(st);
    }

    ok = true;

done:
    load_task_map_free(task_map);
    load_group_map_free(group_map);
    free(tasks);
    if (!ok)
        log_error("state_store: load failed for %s", edc_id_str(session_id));
    return ok;
}

sds edc_state_store_group_memory_load(int64_t session_id, int64_t group_id,
                                      uint64_t *out_created_at, uint64_t *out_updated_at,
                                      uint64_t *out_covers_to)
{
    if (out_created_at) *out_created_at = 0;
    if (out_updated_at) *out_updated_at = 0;
    if (out_covers_to) *out_covers_to = 0;
    if (!g_db || session_id <= 0 || group_id <= 0)
        return NULL;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, "SELECT memory,memory_created_at,memory_updated_at,memory_covers_to "
                                 "FROM groups WHERE session_id=? AND group_id=?", -1, &st, NULL) != SQLITE_OK)
        return NULL;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)group_id);
    sds out = NULL;
    if (sqlite3_step(st) == SQLITE_ROW)
    {
        const char *mem = col_str(st, 0);
        if (mem && *mem)
            out = sdsnew(mem);
        if (out_created_at) *out_created_at = (uint64_t)col_i64(st, 1);
        if (out_updated_at) *out_updated_at = (uint64_t)col_i64(st, 2);
        if (out_covers_to) *out_covers_to = (uint64_t)col_i64(st, 3);
    }
    sqlite3_finalize(st);
    return out;
}

bool edc_state_store_group_memory_save(int64_t session_id, int64_t group_id, const char *body,
                                       uint64_t created_at, uint64_t updated_at, uint64_t covers_to)
{
    if (!g_db || session_id <= 0 || group_id <= 0 || !body)
        return false;
    {
        sqlite3_stmt *se = NULL;
        if (sqlite3_prepare_v2(g_db, "INSERT OR IGNORE INTO sessions(session_id,name,workdir,updated_at) "
                                     "VALUES(?,'(pending)','',strftime('%s','now'))", -1, &se, NULL) == SQLITE_OK)
        {
            sqlite3_bind_int64(se, 1, (sqlite3_int64)session_id);
            sqlite3_step(se);
            sqlite3_finalize(se);
        }
        sqlite3_stmt *ge = NULL;
        if (sqlite3_prepare_v2(g_db, "INSERT OR IGNORE INTO groups(session_id,group_id) VALUES(?,?)",
                               -1, &ge, NULL) == SQLITE_OK)
        {
            sqlite3_bind_int64(ge, 1, (sqlite3_int64)session_id);
            sqlite3_bind_int64(ge, 2, (sqlite3_int64)group_id);
            sqlite3_step(ge);
            sqlite3_finalize(ge);
        }
    }
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, "UPDATE groups SET memory=?,memory_created_at=?,memory_updated_at=?,"
                                 "memory_covers_to=? WHERE session_id=? AND group_id=?", -1, &st, NULL) != SQLITE_OK)
        return false;
    bind_str(st, 1, body);
    bind_num(st, 2, (double)created_at);
    bind_num(st, 3, (double)updated_at);
    bind_num(st, 4, (double)covers_to);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)session_id);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)group_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

sds edc_state_store_memo_detail_load(int64_t session_id, const char *entry_id)
{
    if (!g_db || session_id <= 0 || !entry_id || !*entry_id)
        return NULL;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, "SELECT detail FROM memo_entries WHERE session_id=? AND entry_id=?",
                           -1, &st, NULL) != SQLITE_OK)
        return NULL;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
    bind_str(st, 2, entry_id);
    sds out = NULL;
    if (sqlite3_step(st) == SQLITE_ROW)
    {
        const char *detail = col_str(st, 0);
        if (detail && *detail)
            out = sdsnew(detail);
    }
    sqlite3_finalize(st);
    return out;
}

bool edc_state_store_memo_detail_save(int64_t session_id, const char *entry_id, const char *detail)
{
    if (!g_db || session_id <= 0 || !entry_id || !*entry_id)
        return false;
    {
        sqlite3_stmt *se = NULL;
        if (sqlite3_prepare_v2(g_db, "INSERT OR IGNORE INTO sessions(session_id,name,workdir,updated_at) "
                                     "VALUES(?,'(pending)','',strftime('%s','now'))", -1, &se, NULL) == SQLITE_OK)
        {
            sqlite3_bind_int64(se, 1, (sqlite3_int64)session_id);
            sqlite3_step(se);
            sqlite3_finalize(se);
        }
        sqlite3_stmt *ee = NULL;
        if (sqlite3_prepare_v2(g_db, "INSERT OR IGNORE INTO memo_entries(session_id,entry_id) VALUES(?,?)",
                               -1, &ee, NULL) == SQLITE_OK)
        {
            sqlite3_bind_int64(ee, 1, (sqlite3_int64)session_id);
            bind_str(ee, 2, entry_id);
            sqlite3_step(ee);
            sqlite3_finalize(ee);
        }
    }
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, "UPDATE memo_entries SET detail=? WHERE session_id=? AND entry_id=?",
                           -1, &st, NULL) != SQLITE_OK)
        return false;
    bind_str(st, 1, detail);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)session_id);
    bind_str(st, 3, entry_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

bool edc_state_store_insert_task_new(int64_t session_id, int64_t group_id, int64_t *out_task_id)
{
    if (out_task_id)
        *out_task_id = 0;
    if (!g_db || session_id <= 0 || !out_task_id)
        return false;

    if (!exec_sql(g_db, "BEGIN IMMEDIATE", "new task BEGIN"))
        return false;

    int64_t id = 0;
    {
        sqlite3_stmt *st = NULL;
        bool ok = false;
        if (sqlite3_prepare_v2(g_db,
                               "INSERT OR IGNORE INTO sessions(session_id,name,workdir,updated_at) "
                               "VALUES(?,?,'',?)",
                               -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
            bind_str(st, 2, edc_id_str(session_id));
            sqlite3_bind_int64(st, 3, (sqlite3_int64)time(NULL));
            ok = sqlite3_step(st) == SQLITE_DONE;
            sqlite3_finalize(st);
        }
        if (!ok)
        {
            exec_sql(g_db, "ROLLBACK", "new task rollback");
            return false;
        }
    }

    {
        sqlite3_stmt *st = NULL;
        bool ok = false;
        if (sqlite3_prepare_v2(g_db,
                               "INSERT INTO tasks(session_id,group_id,updated_at) VALUES(?,0,?)",
                               -1, &st, NULL) == SQLITE_OK)
        {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)time(NULL));
            ok = sqlite3_step(st) == SQLITE_DONE;
            sqlite3_finalize(st);
        }
        if (!ok)
        {
            exec_sql(g_db, "ROLLBACK", "new task rollback");
            return false;
        }
        id = (int64_t)sqlite3_last_insert_rowid(g_db);
    }

    {
        const int64_t want_group = (group_id > 0) ? group_id : id;
        sqlite3_stmt *st = NULL;
        bool ok = false;
        if (sqlite3_prepare_v2(g_db, "UPDATE tasks SET group_id=? WHERE task_id=?", -1, &st, NULL) ==
            SQLITE_OK)
        {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)want_group);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)id);
            ok = sqlite3_step(st) == SQLITE_DONE;
            sqlite3_finalize(st);
        }
        if (!ok)
        {
            exec_sql(g_db, "ROLLBACK", "new task rollback");
            return false;
        }
    }

    if (!exec_sql(g_db, "COMMIT", "new task COMMIT"))
    {
        exec_sql(g_db, "ROLLBACK", "new task rollback");
        return false;
    }
    *out_task_id = id;
    return true;
}

bool edc_state_store_has_session(int64_t session_id)
{
    if (!g_db || session_id <= 0)
        return false;
    return session_exists(session_id);
}

void edc_session_rows_free(struct edc_session_row *rows, int n)
{
    if (!rows)
        return;
    for (int i = 0; i < n; i++)
    {
        free(rows[i].name);
    }
    free(rows);
}

bool edc_state_store_session_message_count(int64_t session_id, size_t *out_count)
{
    if (out_count)
        *out_count = 0;
    if (!g_db || session_id <= 0 || !out_count)
        return false;

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, "SELECT count(*) FROM messages WHERE session_id=?", -1, &st, NULL) != SQLITE_OK)
        return false;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
    const bool ok = sqlite3_step(st) == SQLITE_ROW;
    if (ok)
        *out_count = (size_t)sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return ok;
}

/* Shared row collector for list_sessions / list_open_sessions. |open_only| adds the is_open
 * filter; both shapes are identical so they share edc_session_rows_free. */
static bool list_sessions_impl(struct edc_session_row **out, int *n, bool open_only)
{
    if (out)
        *out = NULL;
    if (n)
        *n = 0;
    if (!g_db)
        return false;

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db,
                           "SELECT session_id, name, coalesce(created_at,0), "
                           "coalesce(last_active,0), is_active, is_open "
                           "FROM sessions" /* WHERE is_open=1 for the tab strip */
                           " ORDER BY created_at, session_id",
                           -1, &st, NULL) != SQLITE_OK)
        return false;

    struct edc_session_row *rows = NULL;
    int cnt = 0, cap = 0;
    bool ok = true;
    while (sqlite3_step(st) == SQLITE_ROW)
    {
        const bool is_open = sqlite3_column_int(st, 5) != 0;
        if (open_only && !is_open)
            continue;
        if (cnt == cap)
        {
            const int ncap = cap ? cap * 2 : 8;
            struct edc_session_row *grown = realloc(rows, (size_t)ncap * sizeof(*grown));
            if (!grown)
            {
                ok = false;
                break;
            }
            rows = grown;
            cap = ncap;
        }
        struct edc_session_row *r = &rows[cnt++];
        const char *id = col_str(st, 0);
        const char *name = col_str(st, 1);
        r->session_id = id ? (int64_t)strtoll(id, NULL, 10) : 0;
        r->name = strdup(name ? name : "");
        r->created_at = (uint64_t)sqlite3_column_int64(st, 2);
        r->last_active = (uint64_t)sqlite3_column_int64(st, 3);
        r->is_active = sqlite3_column_int(st, 4) != 0;
        r->is_open = is_open;
    }
    sqlite3_finalize(st);

    if (!ok)
    {
        edc_session_rows_free(rows, cnt);
        return false;
    }
    if (out)
        *out = rows;
    else
        edc_session_rows_free(rows, cnt);
    if (n)
        *n = cnt;
    return true;
}

bool edc_state_store_list_sessions(struct edc_session_row **out, int *n)
{
    return list_sessions_impl(out, n, false);
}

bool edc_state_store_list_open_sessions(struct edc_session_row **out, int *n)
{
    return list_sessions_impl(out, n, true);
}

bool edc_state_store_set_session_open(int64_t session_id, bool open)
{
    if (!g_db || session_id <= 0)
        return false;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, "UPDATE sessions SET is_open=? WHERE session_id=?", -1, &st, NULL) !=
        SQLITE_OK)
        return false;
    sqlite3_bind_int(st, 1, open ? 1 : 0);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)session_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(g_db) > 0;
    sqlite3_finalize(st);
    return ok;
}

bool edc_state_store_set_active_session(int64_t session_id)
{
    if (!g_db || session_id <= 0)
        return false;

    if (!exec_sql(g_db, "BEGIN IMMEDIATE", "set_active BEGIN"))
        return false;
    if (!exec_sql(g_db, "UPDATE sessions SET is_active=0 WHERE is_active<>0", "set_active clear"))
    {
        exec_sql(g_db, "ROLLBACK", "set_active rollback");
        return false;
    }
    {
        sqlite3_stmt *st = NULL;
        bool ok = false;
        if (sqlite3_prepare_v2(g_db, "UPDATE sessions SET is_active=1 WHERE session_id=?", -1, &st, NULL) ==
            SQLITE_OK)
        {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
            ok = sqlite3_step(st) == SQLITE_DONE && sqlite3_changes(g_db) > 0;
            sqlite3_finalize(st);
        }
        if (!ok)
        {
            exec_sql(g_db, "ROLLBACK", "set_active rollback");
            return false;
        }
    }
    if (!exec_sql(g_db, "COMMIT", "set_active COMMIT"))
    {
        exec_sql(g_db, "ROLLBACK", "set_active rollback");
        return false;
    }
    return true;
}

bool edc_state_store_insert_session_new(const char *name, int64_t *out_session_id)
{
    if (out_session_id)
        *out_session_id = 0;
    if (!g_db || !out_session_id)
        return false;

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db,
                           "INSERT INTO sessions(name,created_at,last_active,workdir,is_open,updated_at) "
                           "VALUES(?,?,?,'',1,?)",
                           -1, &st, NULL) != SQLITE_OK)
        return false;
    const sqlite3_int64 now = (sqlite3_int64)time(NULL);
    bind_str(st, 1, (name && *name) ? name : "");
    sqlite3_bind_int64(st, 2, now);
    sqlite3_bind_int64(st, 3, now);
    sqlite3_bind_int64(st, 4, now);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (!ok)
        return false;
    *out_session_id = (int64_t)sqlite3_last_insert_rowid(g_db);
    return true;
}

bool edc_state_store_ensure_session(int64_t session_id, const char *name, uint64_t created_at)
{
    if (!g_db || session_id <= 0)
        return false;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db,
                           "INSERT OR IGNORE INTO sessions(session_id,name,created_at,last_active,"
                           "workdir,updated_at) VALUES(?,?,?,?,'',?)",
                           -1, &st, NULL) != SQLITE_OK)
        return false;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
    {
        char idbuf[32];
        snprintf(idbuf, sizeof(idbuf), "%" PRId64, session_id);
        bind_str(st, 2, (name && *name) ? name : idbuf);
    }
    sqlite3_bind_int64(st, 3, (sqlite3_int64)created_at);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)created_at);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)time(NULL));
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

bool edc_state_store_delete_session(int64_t session_id)
{
    if (!g_db || session_id <= 0)
        return false;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, "DELETE FROM sessions WHERE session_id=?", -1, &st, NULL) != SQLITE_OK)
        return false;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

static const char *const kStoreOnlyMsgKeys[] = {"id",     "ts",    "render", "mid",
                                                "payload", "synthetic", "role", NULL};

static bool msg_key_is_store_only(const char *k)
{
    if (!k)
        return false;
    for (int i = 0; kStoreOnlyMsgKeys[i]; i++)
        if (strcmp(k, kStoreOnlyMsgKeys[i]) == 0)
            return true;
    return false;
}

static char *msg_body_text(const cJSON *msg)
{
    cJSON *copy = cJSON_Duplicate((cJSON *)msg, 1);
    if (!copy)
        return NULL;
    sds drop = sdsempty();
    const cJSON *child = NULL;
    cJSON_ArrayForEach(child, copy)
    {
        if (msg_key_is_store_only(child->string))
            drop = sdscatprintf(drop, "%s\n", child->string);
    }
    int n = 0;
    char **names = sdssplitlen(drop, (ssize_t)sdslen(drop), "\n", 1, &n);
    for (int i = 0; i < n; i++)
        if (names[i] && *names[i])
            cJSON_DeleteItemFromObject(copy, names[i]);
    sdsfreesplitres(names, n);
    sdsfree(drop);

    char *txt = cJSON_PrintUnformatted(copy);
    cJSON_Delete(copy);
    return txt;
}

static char *msg_payload_text(const cJSON *msg)
{
    cJSON *p = cJSON_GetObjectItem((cJSON *)msg, "payload");
    if (!p)
        return NULL;
    return cJSON_PrintUnformatted(p);
}

static cJSON *msg_from_columns(const char *body, const char *id, const char *role, int64_t ts,
                               const char *render, int64_t synthetic, const char *payload,
                               const char *mid){
    cJSON *msg = body ? cJSON_Parse(body) : NULL;
    if (!msg || !cJSON_IsObject(msg))
    {
        if (msg)
            cJSON_Delete(msg);
        msg = cJSON_CreateObject();
    }

    if (id && *id)
    {
        cJSON_DeleteItemFromObject(msg, "id");
        cJSON_AddStringToObject(msg, "id", id);
    }
    if (role && *role)
    {
        cJSON_DeleteItemFromObject(msg, "role");
        cJSON_AddStringToObject(msg, "role", role);
    }
    if (ts > 0)
    {
        cJSON_DeleteItemFromObject(msg, "ts");
        sds disp = ts_to_display(ts);
        cJSON_AddStringToObject(msg, "ts", disp ? disp : "");
        sdsfree(disp);
    }
    if (render && *render)
    {
        cJSON_DeleteItemFromObject(msg, "render");
        cJSON_AddStringToObject(msg, "render", render);
    }
    if (synthetic)
    {
        cJSON_DeleteItemFromObject(msg, "synthetic");
        cJSON_AddTrueToObject(msg, "synthetic");
    }
    if (mid && *mid)
    {
        cJSON_DeleteItemFromObject(msg, "mid");
        cJSON_AddStringToObject(msg, "mid", mid);
    }
    if (payload && *payload)
    {
        cJSON *p = cJSON_Parse(payload);
        if (p)
        {
            cJSON_DeleteItemFromObject(msg, "payload");
            cJSON_AddItemToObject(msg, "payload", p);
        }
    }
    return msg;
}

static cJSON *msg_from_row(sqlite3_stmt *st, int base)
{
    return msg_from_columns(col_str(st, base + 0), col_str(st, base + 1), col_str(st, base + 2),
                            sqlite3_column_int64(st, base + 3), col_str(st, base + 4),
                            sqlite3_column_int64(st, base + 5), col_str(st, base + 6),
                            col_str(st, base + 7));
}

bool edc_state_ensure_turn(int64_t session_id, int64_t group_id, int64_t task_id,
                           int turn_ord)
{
    if (!g_db || task_id <= 0)
        return false;
    if (session_id <= 0)
        session_id = EDC_SESSION_ID_PLACEHOLDER;

    static const char *const steps[] = {
        "INSERT OR IGNORE INTO sessions(session_id,name,workdir,updated_at) VALUES(?,'','',0)",
        "INSERT OR IGNORE INTO groups(session_id,group_id) VALUES(?,?)",
        "INSERT OR IGNORE INTO tasks(task_id,session_id,group_id,updated_at) VALUES(?,?,?,0)",
        "INSERT OR IGNORE INTO turns(task_id,turn_ord) VALUES(?,?)",
    };

    for (int i = 0; i < 4; i++)
    {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(g_db, steps[i], -1, &st, NULL) != SQLITE_OK)
            return false;
        switch (i)
        {
        case 0:
            sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
            break;
        case 1:
            sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)group_id);
            break;
        case 2:
            sqlite3_bind_int64(st, 1, (sqlite3_int64)task_id);
            sqlite3_bind_int64(st, 2, (sqlite3_int64)session_id);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)group_id);
            break;
        default:
            sqlite3_bind_int64(st, 1, (sqlite3_int64)task_id);
            sqlite3_bind_int(st, 2, turn_ord);
            break;
        }

        const bool ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
        if (!ok)
            return false;
    }
    return true;
}

static void turn_recount(int64_t task_id, int turn_ord)
{
    if (!g_db || task_id <= 0)
        return;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db,
                           "UPDATE turns SET "
                           "  msg_count   = (SELECT count(*) FROM messages WHERE task_id=?1 AND turn_ord=?2), "
                           "  token_count = (SELECT coalesce(sum(tokens),0) FROM messages "
                           "                 WHERE task_id=?1 AND turn_ord=?2) "
                           "WHERE task_id=?1 AND turn_ord=?2",
                           -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)task_id);
    sqlite3_bind_int(st, 2, turn_ord);
    sqlite3_step(st);
    sqlite3_finalize(st);
}

bool edc_msg_append(int64_t task_id, int turn_ord, int msg_ord, const struct cJSON *msg,
                    int64_t tokens)
{
    if (!g_db || task_id <= 0 || !msg || msg_ord < 0)
        return false;

    char *body = msg_body_text(msg);
    if (!body)
        return false;
    char *payload = msg_payload_text(msg);

    const cJSON *role = cJSON_GetObjectItem((cJSON *)msg, "role");
    const cJSON *mid = cJSON_GetObjectItem((cJSON *)msg, "id");
    const cJSON *ts = cJSON_GetObjectItem((cJSON *)msg, "ts");
    const cJSON *render = cJSON_GetObjectItem((cJSON *)msg, "render");
    const cJSON *synthetic = cJSON_GetObjectItem((cJSON *)msg, "synthetic");
    const cJSON *midf = cJSON_GetObjectItem((cJSON *)msg, "mid");

    sqlite3_stmt *st = NULL;
    const char *sql =
        "INSERT OR REPLACE INTO messages(id,session_id,group_id,task_id,turn_ord,msg_ord,"
        "role,mid,ts,render,synthetic,payload,tokens,body) "
        "VALUES(?,"
        " (SELECT session_id FROM tasks WHERE task_id=?2),"
        " (SELECT group_id   FROM tasks WHERE task_id=?2),"
        " ?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12)";
    bool ok = false;
    if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK)
    {
        const char *id = cJSON_GetStringValue((cJSON *)mid);
        sds fallback = NULL;
        if (!id || !*id)
        {
            fallback = sdscatprintf(sdsempty(), "%s#%d.%d", edc_id_str(task_id), turn_ord, msg_ord);
            id = fallback;
        }
        sqlite3_bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)task_id);
        sqlite3_bind_int(st, 3, turn_ord);
        sqlite3_bind_int(st, 4, msg_ord);
        bind_str(st, 5, cJSON_GetStringValue((cJSON *)role));
        bind_str(st, 6, cJSON_GetStringValue((cJSON *)midf));
        sqlite3_bind_int64(st, 7, ts_from_display(cJSON_GetStringValue((cJSON *)ts)));
        bind_str(st, 8, cJSON_GetStringValue((cJSON *)render));
        sqlite3_bind_int(st, 9, (synthetic && cJSON_IsTrue((cJSON *)synthetic)) ? 1 : 0);
        bind_str(st, 10, payload);
        sqlite3_bind_int64(st, 11, (sqlite3_int64)tokens);
        sqlite3_bind_text(st, 12, body, -1, SQLITE_TRANSIENT);
        ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
        if (fallback)
            sdsfree(fallback);
    }
    cJSON_free(body);
    if (payload)
        cJSON_free(payload);
    if (ok)
        turn_recount(task_id, turn_ord);
    return ok;
}

struct cJSON *edc_msg_get(int64_t task_id, int turn_ord, int msg_ord)
{
    if (!g_db || task_id <= 0 || msg_ord < 0)
        return NULL;

    char sql[256];
    snprintf(sql, sizeof(sql),
             "SELECT " MSG_SELECT_COLS
             " FROM messages WHERE task_id=? AND turn_ord=? AND msg_ord=?");
    sqlite3_stmt *st = NULL;
    struct cJSON *out = NULL;
    if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK)
    {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)task_id);
        sqlite3_bind_int(st, 2, turn_ord);
        sqlite3_bind_int(st, 3, msg_ord);
        if (sqlite3_step(st) == SQLITE_ROW)
            out = msg_from_row(st, 0);
        sqlite3_finalize(st);
    }
    return out;
}

int64_t edc_msg_turn_tokens_from(int64_t task_id, int turn_ord, int from)
{
    if (!g_db || task_id <= 0)
        return -1;

    sqlite3_stmt *st = NULL;
    int64_t total = 0;
    if (sqlite3_prepare_v2(g_db,
                           "SELECT coalesce(sum(tokens),0) FROM messages "
                           "WHERE task_id=? AND turn_ord=? AND msg_ord>=?",
                           -1, &st, NULL) == SQLITE_OK)
    {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)task_id);
        sqlite3_bind_int(st, 2, turn_ord);
        sqlite3_bind_int(st, 3, from > 0 ? from : 0);
        if (sqlite3_step(st) == SQLITE_ROW)
            total = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    return total;
}

bool edc_msg_turn_move(int64_t old_task, int old_ord, int64_t new_session,
                       int64_t new_group, int64_t new_task, int new_ord)
{
    if (!g_db || old_task <= 0 || new_task <= 0)
        return false;
    if (old_task == new_task && old_ord == new_ord)
        return true;

    if (!edc_state_ensure_turn(new_session, new_group, new_task, new_ord))
        return false;

    {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(g_db,
                               "UPDATE turns SET folded_prefix=(SELECT folded_prefix FROM turns "
                               "  WHERE task_id=?3 AND turn_ord=?4), "
                               "  memo_prefix=(SELECT memo_prefix FROM turns "
                               "  WHERE task_id=?3 AND turn_ord=?4) "
                               "WHERE task_id=?1 AND turn_ord=?2",
                               -1, &st, NULL) != SQLITE_OK)
            return false;
        sqlite3_bind_int64(st, 1, (sqlite3_int64)new_task);
        sqlite3_bind_int(st, 2, new_ord);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)old_task);
        sqlite3_bind_int(st, 4, old_ord);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }

    {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(g_db,
                               "UPDATE OR REPLACE messages SET task_id=?1, turn_ord=?2, "
                               "  session_id=(SELECT session_id FROM tasks WHERE task_id=?1), "
                               "  group_id=(SELECT group_id FROM tasks WHERE task_id=?1) "
                               "WHERE task_id=?3 AND turn_ord=?4",
                               -1, &st, NULL) != SQLITE_OK)
            return false;
        sqlite3_bind_int64(st, 1, (sqlite3_int64)new_task);
        sqlite3_bind_int(st, 2, new_ord);
        sqlite3_bind_int64(st, 3, (sqlite3_int64)old_task);
        sqlite3_bind_int(st, 4, old_ord);
        const bool ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
        if (!ok)
            return false;
    }

    {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(g_db, "DELETE FROM turns WHERE task_id=? AND turn_ord=?", -1, &st,
                               NULL) != SQLITE_OK)
            return false;
        sqlite3_bind_int64(st, 1, (sqlite3_int64)old_task);
        sqlite3_bind_int(st, 2, old_ord);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    turn_recount(new_task, new_ord);
    return true;
}

bool edc_msg_span_load(int64_t task_id, int turn_ord, int from, int to, struct edc_msg_span *out)
{
    if (!out)
        return false;
    out->items = NULL;
    out->n = 0;

    if (!g_db || task_id <= 0)
        return false;
    if (from < 0)
        from = 0;

    char sql[512];
    snprintf(sql, sizeof(sql),
             (to < 0) ? "SELECT msg_ord," MSG_SELECT_COLS
                        " FROM messages WHERE task_id=? AND turn_ord=? AND msg_ord>=? ORDER BY msg_ord"
                      : "SELECT msg_ord," MSG_SELECT_COLS
                        " FROM messages WHERE task_id=? AND turn_ord=? "
                        "AND msg_ord>=? AND msg_ord<? ORDER BY msg_ord");
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK)
        return false;

    sqlite3_bind_int64(st, 1, (sqlite3_int64)task_id);
    sqlite3_bind_int(st, 2, turn_ord);
    sqlite3_bind_int(st, 3, from);
    if (to >= 0)
        sqlite3_bind_int(st, 4, to);

    int cap = 0;
    int n = 0;
    while (sqlite3_step(st) == SQLITE_ROW)
    {
        const int ord = sqlite3_column_int(st, 0);
        const int want = (ord - from) + 1;
        if (want > cap)
        {
            const int ncap = want * 2;
            struct cJSON **grown = realloc(out->items, (size_t)ncap * sizeof(*grown));
            if (!grown)
                break;
            for (int k = cap; k < ncap; k++)
                grown[k] = NULL;
            out->items = grown;
            cap = ncap;
        }
        const char *body = col_str(st, 1);
        out->items[want - 1] = body ? msg_from_row(st, 1) : NULL;
        if (want > n)
            n = want;
    }
    sqlite3_finalize(st);
    out->n = n;
    return true;
}

char *edc_msg_user_payload_in_span(int64_t task_id, int turn_ord, int from, int to, bool *found)
{
    if (found)
        *found = false;
    if (!g_db || task_id <= 0)
        return NULL;
    if (from < 0)
        from = 0;

    char sql[256];
    snprintf(sql, sizeof(sql),
             (to < 0) ? "SELECT payload FROM messages WHERE task_id=? AND turn_ord=? AND msg_ord>=? "
                        "AND role='user' AND (synthetic=0 OR synthetic IS NULL) "
                        "ORDER BY msg_ord LIMIT 1"
                      : "SELECT payload FROM messages WHERE task_id=? AND turn_ord=? "
                        "AND msg_ord>=? AND msg_ord<? AND role='user' "
                        "AND (synthetic=0 OR synthetic IS NULL) "
                        "ORDER BY msg_ord LIMIT 1");
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK)
        return NULL;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)task_id);
    sqlite3_bind_int(st, 2, turn_ord);
    sqlite3_bind_int(st, 3, from);
    if (to >= 0)
        sqlite3_bind_int(st, 4, to);

    char *out = NULL;
    if (sqlite3_step(st) == SQLITE_ROW)
    {
        if (found)
            *found = true;
        const char *p = col_str(st, 0);
        if (p && *p)
            out = strdup(p);
    }
    sqlite3_finalize(st);
    return out;
}

bool edc_msg_ids_for_turn(int64_t task_id, int turn_ord, int from, int to,
                          struct edc_msg_ids *out)
{
    if (!out)
        return false;
    out->ids = NULL;
    out->tokens = NULL;
    out->n = 0;
    if (!g_db || task_id <= 0)
        return false;
    if (from < 0)
        from = 0;

    char sql[256];
    snprintf(sql, sizeof(sql),
             (to < 0) ? "SELECT id, tokens FROM messages WHERE task_id=? AND turn_ord=? AND msg_ord>=? "
                        "ORDER BY msg_ord"
                      : "SELECT id, tokens FROM messages WHERE task_id=? AND turn_ord=? "
                        "AND msg_ord>=? AND msg_ord<? ORDER BY msg_ord");
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK)
        return false;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)task_id);
    sqlite3_bind_int(st, 2, turn_ord);
    sqlite3_bind_int(st, 3, from);
    if (to >= 0)
        sqlite3_bind_int(st, 4, to);

    int cap = 0;
    while (sqlite3_step(st) == SQLITE_ROW)
    {
        const char *id = col_str(st, 0);
        if (!id || !*id)
            continue;
        if (out->n == cap)
        {
            const int ncap = cap ? cap * 2 : 16;
            char **grown_ids = realloc(out->ids, (size_t)ncap * sizeof(*grown_ids));
            if (!grown_ids)
                break;
            out->ids = grown_ids;
            int64_t *grown_tokens = realloc(out->tokens, (size_t)ncap * sizeof(*grown_tokens));
            if (!grown_tokens)
                break;
            out->tokens = grown_tokens;
            cap = ncap;
        }
        out->ids[out->n] = strdup(id);
        out->tokens[out->n] = sqlite3_column_int64(st, 1);
        out->n++;
    }
    sqlite3_finalize(st);
    return true;
}

void edc_msg_ids_free(struct edc_msg_ids *s)
{
    if (!s)
        return;
    if (s->ids)
    {
        for (int i = 0; i < s->n; i++)
            free(s->ids[i]);
        free(s->ids);
        s->ids = NULL;
    }
    free(s->tokens);
    s->tokens = NULL;
    s->n = 0;
}

struct cJSON *edc_msg_get_by_id(const char *id)
{
    if (!g_db || !id || !*id)
        return NULL;

    char sql[256];
    snprintf(sql, sizeof(sql),
             "SELECT " MSG_SELECT_COLS " FROM messages WHERE id=?");
    sqlite3_stmt *st = NULL;
    struct cJSON *out = NULL;
    if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK)
    {
        sqlite3_bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW)
            out = msg_from_row(st, 0);
        sqlite3_finalize(st);
    }
    return out;
}

static bool msg_ids_stage(const char *const *ids, int n)
{
    if (!exec_sql(g_db,
                  "CREATE TEMP TABLE IF NOT EXISTS want_msg(pos INTEGER PRIMARY KEY, msg_id TEXT);"
                  "DELETE FROM want_msg;",
                  "want_msg stage"))
        return false;

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, "INSERT OR IGNORE INTO want_msg(pos,msg_id) VALUES(?,?)", -1, &st, NULL) !=
        SQLITE_OK)
        return false;
    for (int i = 0; i < n; i++)
    {
        if (!ids[i] || !*ids[i])
            continue;
        sqlite3_reset(st);
        sqlite3_bind_int(st, 1, i);
        sqlite3_bind_text(st, 2, ids[i], -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st) != SQLITE_DONE)
        {
            sqlite3_finalize(st);
            return false;
        }
    }
    sqlite3_finalize(st);
    return true;
}

struct cJSON *edc_msg_load_by_ids(const char *const *ids, int n)
{
    if (!g_db || !ids || n <= 0)
        return NULL;
    if (!msg_ids_stage(ids, n))
        return NULL;

    char sql[512];
    snprintf(sql, sizeof(sql),
             "SELECT " MSG_SELECT_COLS
             " FROM want_msg w JOIN messages m ON m.id=w.msg_id ORDER BY w.pos");
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK)
        return NULL;

    cJSON *arr = cJSON_CreateArray();
    while (sqlite3_step(st) == SQLITE_ROW)
    {
        cJSON *msg = msg_from_row(st, 0);
        if (msg)
            cJSON_AddItemToArray(arr, msg);
    }
    sqlite3_finalize(st);
    return arr;
}

bool edc_msg_role_by_id(const char *id, char *buf, size_t n)
{
    if (buf && n)
        buf[0] = '\0';
    if (!g_db || !id || !*id || !buf || n == 0)
        return false;

    sqlite3_stmt *st = NULL;
    bool found = false;
    if (sqlite3_prepare_v2(g_db, "SELECT role FROM messages WHERE id=?", -1, &st, NULL) == SQLITE_OK)
    {
        sqlite3_bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW)
        {
            const char *role = col_str(st, 0);
            snprintf(buf, n, "%s", role ? role : "");
            found = true;
        }
        sqlite3_finalize(st);
    }
    return found;
}

int64_t edc_msg_tokens_by_ids(const char *const *ids, int n)
{
    if (!g_db)
        return -1;
    if (!ids || n <= 0)
        return 0;

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, "SELECT tokens FROM messages WHERE id=?", -1, &st, NULL) != SQLITE_OK)
        return -1;

    int64_t total = 0;
    for (int i = 0; i < n; i++)
    {
        if (!ids[i] || !*ids[i])
            continue;
        sqlite3_reset(st);
        sqlite3_clear_bindings(st);
        sqlite3_bind_text(st, 1, ids[i], -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW)
            total += sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    return total;
}

bool edc_state_store_forget(int64_t session_id)
{
    if (!g_db || session_id <= 0)
        return false;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, "DELETE FROM sessions WHERE session_id=?", -1, &st, NULL) != SQLITE_OK)
        return false;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)session_id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

char *edc_state_store_session_for_task(int64_t task_id)
{
    if (!g_db || task_id <= 0)
        return NULL;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, "SELECT session_id FROM tasks WHERE task_id=?", -1, &st, NULL) != SQLITE_OK)
        return NULL;
    sqlite3_bind_int64(st, 1, (sqlite3_int64)task_id);
    char *out = NULL;
    if (sqlite3_step(st) == SQLITE_ROW)
    {
        const char *sid = col_str(st, 0);
        if (sid)
            out = strdup(sid);
    }
    sqlite3_finalize(st);
    return out;
}

bool edc_chat_bubble_append(const char *session_id, const struct edc_chat_bubble_fields *f,
                            int64_t *out_seq)
{
    if (!g_db || !session_id || !*session_id || !f || !f->kind)
        return false;
    if (out_seq)
        *out_seq = 0;

    sqlite3_stmt *st = NULL;
    int64_t seq = 0;
    if (sqlite3_prepare_v2(g_db,
                           "SELECT coalesce(max(seq),0)+1 FROM chat_bubbles WHERE session_id=?",
                           -1, &st, NULL) != SQLITE_OK)
        return false;
    sqlite3_bind_text(st, 1, session_id, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) == SQLITE_ROW)
        seq = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    if (seq <= 0)
        return false;

    if (sqlite3_prepare_v2(g_db,
                           "INSERT INTO chat_bubbles(session_id,seq,kind,render_pref,task_id,header,content,highlight_lang)"
                           " VALUES(?,?,?,?,?,?,?,?)",
                           -1, &st, NULL) != SQLITE_OK)
        return false;
    sqlite3_bind_text(st, 1, session_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)seq);
    sqlite3_bind_text(st, 3, f->kind, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 4, f->render_pref);
    sqlite3_bind_text(st, 5, f->task_id ? f->task_id : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 6, f->header ? f->header : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 7, f->content ? f->content : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 8, f->highlight_lang ? f->highlight_lang : "", -1, SQLITE_TRANSIENT);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    if (ok && out_seq)
        *out_seq = seq;
    return ok;
}

bool edc_chat_bubble_append_line(const char *session_id, const char *line, int64_t *out_seq)
{
    if (!line)
        return false;
    char *kind = NULL, *task_id = NULL, *header = NULL, *content = NULL, *lang = NULL;
    int pref = 0;
    if (!edc_chat_bubble_decode_line(line, &kind, &pref, &task_id, &header, &content, &lang))
        return false;
    struct edc_chat_bubble_fields f = {
        .kind = kind, .render_pref = pref, .task_id = task_id,
        .header = header, .content = content, .highlight_lang = lang ? lang : "",
    };
    const bool ok = edc_chat_bubble_append(session_id, &f, out_seq);
    free(kind); free(task_id); free(header); free(content); free(lang);
    return ok;
}

bool edc_chat_bubble_page(const char *session_id, int64_t before_seq, int limit,
                          struct edc_chat_bubble_row **out, int *n)
{
    if (!out || !n)
        return false;
    *out = NULL;
    *n = 0;
    if (!g_db || !session_id || !*session_id || limit <= 0)
        return false;

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db,
                           "SELECT seq,kind,render_pref,task_id,header,content,highlight_lang "
                           "FROM chat_bubbles WHERE session_id=? AND seq<? ORDER BY seq DESC LIMIT ?",
                           -1, &st, NULL) != SQLITE_OK)
        return false;
    sqlite3_bind_text(st, 1, session_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)before_seq);
    sqlite3_bind_int(st, 3, limit);

    int cap = 0;
    int loaded = 0;
    bool ok = true;
    int step_rc;
    while ((step_rc = sqlite3_step(st)) == SQLITE_ROW)
    {
        if (loaded == cap)
        {
            cap = cap ? cap * 2 : 32;
            struct edc_chat_bubble_row *grown =
                (struct edc_chat_bubble_row *)realloc(*out, (size_t)cap * sizeof(**out));
            if (!grown) { ok = false; break; }
            *out = grown;
        }
        struct edc_chat_bubble_row *r = &(*out)[loaded];
        memset(r, 0, sizeof(*r));
        r->seq = sqlite3_column_int64(st, 0);
        r->render_pref = sqlite3_column_int(st, 2);
        const int text_cols[5] = {1, 3, 4, 5, 6};
        char **dst[5] = {&r->kind, &r->task_id, &r->header, &r->content, &r->highlight_lang};
        for (int ci = 0; ci < 5; ci++) {
            const char *t = (const char *)sqlite3_column_text(st, text_cols[ci]);
            *dst[ci] = strdup(t ? t : "");
            if (!*dst[ci]) { ok = false; break; }
        }
        if (!ok) break;
        loaded++;
    }
    if (ok && step_rc != SQLITE_DONE)
        ok = false;
    sqlite3_finalize(st);
    if (!ok) {
        edc_chat_bubble_rows_free(*out, loaded);
        *out = NULL; *n = 0;
        return false;
    }
    *n = loaded;
    for (int i = 0, j = *n - 1; i < j; i++, j--) {
        struct edc_chat_bubble_row tmp = (*out)[i];
        (*out)[i] = (*out)[j];
        (*out)[j] = tmp;
    }
    return true;
}

void edc_chat_bubble_rows_free(struct edc_chat_bubble_row *rows, int n)
{
    if (!rows)
        return;
    for (int i = 0; i < n; i++) {
        free(rows[i].kind);
        free(rows[i].task_id);
        free(rows[i].header);
        free(rows[i].content);
        free(rows[i].highlight_lang);
    }
    free(rows);
}

int64_t edc_chat_bubble_count(const char *session_id)
{
    if (!g_db || !session_id || !*session_id)
        return -1;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, "SELECT count(*) FROM chat_bubbles WHERE session_id=?",
                           -1, &st, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_text(st, 1, session_id, -1, SQLITE_TRANSIENT);
    int64_t out = -1;
    if (sqlite3_step(st) == SQLITE_ROW)
        out = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return out;
}

bool edc_state_store_job_add(const struct edc_job_row *job)
{
    if (!g_db || !job || !job->job_id || !*job->job_id || !job->kind || !*job->kind)
        return false;
    sqlite3_stmt *st = NULL;
    static const char *SQL =
        "INSERT OR REPLACE INTO jobs(job_id,name,message,channel,kind,tz,every_seconds,"
        "cron_expr,next_run_at,once,session_id,group_id) VALUES(?,?,?,?,?,?,?,?,?,?,?,?)";
    if (sqlite3_prepare_v2(g_db, SQL, -1, &st, NULL) != SQLITE_OK)
        return false;
    bind_str(st, 1, job->job_id);
    bind_str(st, 2, job->name ? job->name : "");
    bind_str(st, 3, job->message ? job->message : "");
    bind_str(st, 4, job->channel ? job->channel : "");
    bind_str(st, 5, job->kind);
    bind_str(st, 6, job->tz ? job->tz : "");
    sqlite3_bind_int64(st, 7, job->every_seconds);
    bind_str(st, 8, job->cron_expr ? job->cron_expr : "");
    sqlite3_bind_int64(st, 9, job->next_run_at);
    sqlite3_bind_int(st, 10, job->once ? 1 : 0);
    bind_str(st, 11, job->session_id ? job->session_id : "");
    sqlite3_bind_int64(st, 12, job->group_id);
    bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

static char *job_dup_col(sqlite3_stmt *st, int i)
{
    const char *s = col_str(st, i);
    return s ? strdup(s) : strdup("");
}

void edc_job_rows_free(struct edc_job_row *rows, int n)
{
    if (!rows)
        return;
    for (int i = 0; i < n; i++)
    {
        free(rows[i].job_id);
        free(rows[i].name);
        free(rows[i].message);
        free(rows[i].channel);
        free(rows[i].kind);
        free(rows[i].tz);
        free(rows[i].cron_expr);
        free(rows[i].session_id);
    }
    free(rows);
}

bool edc_state_store_job_list(struct edc_job_row **out, int *n)
{
    if (!g_db || !out || !n)
        return false;
    *out = NULL;
    *n = 0;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db,
                           "SELECT job_id,name,message,channel,kind,tz,every_seconds,"
                           "cron_expr,next_run_at,once,session_id,group_id FROM jobs ORDER BY job_id",
                           -1, &st, NULL) != SQLITE_OK)
        return false;
    int cap = 0;
    struct edc_job_row *rows = NULL;
    int count = 0;
    while (sqlite3_step(st) == SQLITE_ROW)
    {
        if (count == cap)
        {
            cap = cap ? cap * 2 : 8;
            struct edc_job_row *grown = realloc(rows, (size_t)cap * sizeof(*rows));
            if (!grown)
                break;
            rows = grown;
        }
        struct edc_job_row *r = &rows[count];
        memset(r, 0, sizeof(*r));
        r->job_id = job_dup_col(st, 0);
        r->name = job_dup_col(st, 1);
        r->message = job_dup_col(st, 2);
        r->channel = job_dup_col(st, 3);
        r->kind = job_dup_col(st, 4);
        r->tz = job_dup_col(st, 5);
        r->every_seconds = sqlite3_column_int64(st, 6);
        r->cron_expr = job_dup_col(st, 7);
        r->next_run_at = sqlite3_column_int64(st, 8);
        r->once = sqlite3_column_int(st, 9);
        r->session_id = job_dup_col(st, 10);
        r->group_id = sqlite3_column_int64(st, 11);
        count++;
    }
    sqlite3_finalize(st);
    if (!rows && count == 0)
        return true;
    *out = rows;
    *n = count;
    return true;
}

bool edc_state_store_job_remove(const char *job_id)
{
    if (!g_db || !job_id || !*job_id)
        return false;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, "DELETE FROM jobs WHERE job_id=?", -1, &st, NULL) != SQLITE_OK)
        return false;
    bind_str(st, 1, job_id);
    bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok && sqlite3_changes(g_db) > 0;
}

bool edc_state_store_job_set_next_run(const char *job_id, int64_t next_run_at)
{
    if (!g_db || !job_id || !*job_id)
        return false;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db, "UPDATE jobs SET next_run_at=? WHERE job_id=?", -1, &st, NULL) != SQLITE_OK)
        return false;
    sqlite3_bind_int64(st, 1, next_run_at);
    bind_str(st, 2, job_id);
    bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

bool edc_state_store_job_clear(void)
{
    if (!g_db)
        return false;
    return exec_sql(g_db, "DELETE FROM jobs", "clear jobs");
}

struct cJSON *edc_state_store_jobs_json(void)
{
    cJSON *db = cJSON_CreateObject();
    cJSON *jobs = cJSON_AddArrayToObject(db, "jobs");
    struct edc_job_row *rows = NULL;
    int n = 0;
    if (!edc_state_store_job_list(&rows, &n))
    {
        cJSON_Delete(db);
        return NULL;
    }
    for (int i = 0; i < n; i++)
    {
        const struct edc_job_row *r = &rows[i];
        cJSON *job = cJSON_CreateObject();
        cJSON_AddStringToObject(job, "job_id", r->job_id);
        cJSON_AddStringToObject(job, "name", r->name);
        cJSON_AddStringToObject(job, "message", r->message);
        cJSON_AddStringToObject(job, "session_id", r->session_id ? r->session_id : "");
        if (r->group_id > 0)
            cJSON_AddNumberToObject(job, "group_id", (double)r->group_id);
        if (r->channel && *r->channel)
        {
            cJSON *ch = cJSON_Parse(r->channel);
            cJSON_AddItemToObject(job, "channel", ch ? ch : cJSON_CreateNull());
        }
        else
            cJSON_AddNullToObject(job, "channel");
        cJSON *schedule = cJSON_AddObjectToObject(job, "schedule");
        cJSON_AddStringToObject(schedule, "kind", r->kind);
        cJSON_AddStringToObject(schedule, "tz", r->tz);
        cJSON_AddStringToObject(schedule, "cron_expr", r->cron_expr);
        if (strcmp(r->kind, "every") == 0)
            cJSON_AddNumberToObject(schedule, "every_seconds", r->every_seconds);
        cJSON_AddNumberToObject(schedule, "next_run_at_unix_ts", r->next_run_at);
        cJSON_AddBoolToObject(schedule, "once", r->once ? 1 : 0);
        cJSON_AddItemToArray(jobs, job);
    }
    edc_job_rows_free(rows, n);
    return db;
}

bool edc_state_store_jobs_replace(const struct cJSON *db)
{
    if (!db)
        return false;
    const cJSON *jobs = cJSON_GetObjectItem((cJSON *)db, "jobs");
    if (!jobs || !cJSON_IsArray(jobs))
        return false;
    if (!edc_state_store_job_clear())
        return false;
    int n = cJSON_GetArraySize(jobs);
    for (int i = 0; i < n; i++)
    {
        const cJSON *j = cJSON_GetArrayItem(jobs, i);
        const cJSON *s = cJSON_GetObjectItem((cJSON *)j, "schedule");
        struct edc_job_row r = {0};
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItem((cJSON *)j, "job_id"));
        if (!id || !*id)
            continue;
        r.job_id = (char *)id;
        r.name = (char *)cJSON_GetStringValue(cJSON_GetObjectItem((cJSON *)j, "name"));
        r.message = (char *)cJSON_GetStringValue(cJSON_GetObjectItem((cJSON *)j, "message"));
        r.session_id = (char *)cJSON_GetStringValue(cJSON_GetObjectItem((cJSON *)j, "session_id"));
        const cJSON *gid = cJSON_GetObjectItem((cJSON *)j, "group_id");
        r.group_id = (gid && cJSON_IsNumber(gid)) ? (int64_t)gid->valuedouble : 0;
        const cJSON *ch = cJSON_GetObjectItem((cJSON *)j, "channel");
        char *ch_text = ch ? cJSON_PrintUnformatted(ch) : NULL;
        r.channel = ch_text;
        const char *kind = s ? cJSON_GetStringValue(cJSON_GetObjectItem((cJSON *)s, "kind")) : NULL;
        r.kind = (char *)(kind ? kind : "at");
        r.tz = (char *)cJSON_GetStringValue(cJSON_GetObjectItem((cJSON *)s, "tz"));
        r.cron_expr = (char *)cJSON_GetStringValue(cJSON_GetObjectItem((cJSON *)s, "cron_expr"));
        const cJSON *ev = s ? cJSON_GetObjectItem((cJSON *)s, "every_seconds") : NULL;
        r.every_seconds = (ev && cJSON_IsNumber(ev)) ? (int64_t)ev->valuedouble : 0;
        const cJSON *ts = s ? cJSON_GetObjectItem((cJSON *)s, "next_run_at_unix_ts") : NULL;
        r.next_run_at = (ts && cJSON_IsNumber(ts)) ? (int64_t)ts->valuedouble : 0;
        const cJSON *once = s ? cJSON_GetObjectItem((cJSON *)s, "once") : NULL;
        r.once = (once && cJSON_IsTrue(once)) ? 1 : 0;
        bool ok = edc_state_store_job_add(&r);
        cJSON_free(ch_text);
        if (!ok)
            return false;
    }
    return true;
}

/* ── key bindings (v24) ───────────────────────────────────────────────────────── */

/* The built-in defaults. Chords are vim-style canonical names; the TUI's Normalize() maps
 * terminal events to these. Kept here (C) so the v24 migration seeds exactly what the C++
 * keymap layer expects. Order is stable; index is not persisted, action_id is the key. */
static const struct edc_keybinding_default EDC_KEYBINDING_DEFAULTS[] = {
    /* window-level actions (scope=normal) */
    {"submit",              "<CR>",          "normal",  "Send the current input"},
    {"stop_task",           "<Esc>",         "normal",  "Stop the foreground task"},
    {"help",                "<C-H>",         "normal",  "Show the keybinding help"},
    {"session.next",        "<C-PageDown>",  "normal",  "Next session tab"},
    {"session.prev",        "<C-PageUp>",    "normal",  "Previous session tab"},
    {"session.new",         "<C-N>",         "normal",  "Create a new session tab"},
    {"session.close",       "<C-W>",         "normal",  "Close the current tab (keeps data)"},
    {"session.jump_1",      "<C-1>",         "normal",  "Jump to session tab 1"},
    {"session.jump_2",      "<C-2>",         "normal",  "Jump to session tab 2"},
    {"session.jump_3",      "<C-3>",         "normal",  "Jump to session tab 3"},
    {"session.jump_4",      "<C-4>",         "normal",  "Jump to session tab 4"},
    {"session.jump_5",      "<C-5>",         "normal",  "Jump to session tab 5"},
    {"session.jump_6",      "<C-6>",         "normal",  "Jump to session tab 6"},
    {"session.jump_7",      "<C-7>",         "normal",  "Jump to session tab 7"},
    {"session.jump_8",      "<C-8>",         "normal",  "Jump to session tab 8"},
    {"session.jump_9",      "<C-9>",         "normal",  "Jump to session tab 9"},
    /* input-class actions, registered in the keymap but forwarded to EdcInput semantics */
    {"input.backspace",     "<BS>",          "normal",  "Delete the character before the caret"},
    {"input.delete",        "<Del>",         "normal",  "Delete the character under the caret"},
    {"input.left",          "<Left>",        "normal",  "Move the caret left"},
    {"input.right",         "<Right>",       "normal",  "Move the caret right"},
    {"input.up",            "<Up>",          "normal",  "Recall older history / move up"},
    {"input.down",          "<Down>",        "normal",  "Recall newer history / move down"},
    {"input.home",          "<Home>",        "normal",  "Move the caret to line start"},
    {"input.end",           "<End>",         "normal",  "Move the caret to line end"},
    {"input.newline",       "<A-CR>",        "normal",  "Insert a newline (Alt+Enter)"},
    /* completion palette (scope=palette) */
    {"palette.up",          "<Up>",          "palette", "Previous completion row"},
    {"palette.down",        "<Down>",        "palette", "Next completion row"},
    {"palette.accept",      "<Tab>",         "palette", "Accept the completion"},
    {"palette.close",       "<Esc>",         "palette", "Close the completion popup"},
    /* read-only history view (scope=history) */
    {"history.exit",        "<Esc>",         "history", "Leave the history view"},
};

const struct edc_keybinding_default *edc_keybinding_defaults(int *count)
{
    if (count)
        *count = (int)(sizeof(EDC_KEYBINDING_DEFAULTS) / sizeof(EDC_KEYBINDING_DEFAULTS[0]));
    return EDC_KEYBINDING_DEFAULTS;
}

void edc_keybinding_rows_free(struct edc_keybinding_row *rows, int n)
{
    if (!rows)
        return;
    for (int i = 0; i < n; i++)
    {
        free(rows[i].action_id);
        free(rows[i].chord);
        free(rows[i].scope);
    }
    free(rows);
}

bool edc_state_store_keybinding_list(struct edc_keybinding_row **out, int *n)
{
    if (out)
        *out = NULL;
    if (n)
        *n = 0;
    if (!g_db)
        return false;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db,
                           "SELECT action_id, chord, scope, enabled, is_default FROM keybindings "
                           "ORDER BY scope, action_id",
                           -1, &st, NULL) != SQLITE_OK)
        return false;
    struct edc_keybinding_row *rows = NULL;
    int cnt = 0, cap = 0;
    bool ok = true;
    while (sqlite3_step(st) == SQLITE_ROW)
    {
        if (cnt == cap)
        {
            int ncap = cap ? cap * 2 : 16;
            struct edc_keybinding_row *grown = realloc(rows, (size_t)ncap * sizeof(*grown));
            if (!grown)
            {
                ok = false;
                break;
            }
            rows = grown;
            cap = ncap;
        }
        struct edc_keybinding_row *r = &rows[cnt++];
        memset(r, 0, sizeof(*r));
        r->action_id = strdup(col_str(st, 0));
        r->chord = strdup(col_str(st, 1));
        r->scope = strdup(col_str(st, 2));
        r->enabled = sqlite3_column_int(st, 3) != 0;
        r->is_default = sqlite3_column_int(st, 4) != 0;
    }
    sqlite3_finalize(st);
    if (!ok)
    {
        edc_keybinding_rows_free(rows, cnt);
        return false;
    }
    if (out)
        *out = rows;
    else
        edc_keybinding_rows_free(rows, cnt);
    if (n)
        *n = cnt;
    return true;
}

bool edc_state_store_keybinding_set(const char *action_id, const char *chord, const char *scope, bool enabled)
{
    if (!g_db || !action_id || !*action_id || !chord || !*chord || !scope || !*scope)
        return false;
    const char *effective_scope = scope && *scope ? scope : "normal";
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db,
                           "INSERT INTO keybindings(action_id,chord,scope,enabled,is_default) VALUES(?,?,?,?,0) "
                           "ON CONFLICT(action_id) DO UPDATE SET chord=excluded.chord, scope=excluded.scope, "
                           "enabled=excluded.enabled, is_default=0",
                           -1, &st, NULL) != SQLITE_OK)
        return false;
    bind_str(st, 1, action_id);
    bind_str(st, 2, chord);
    bind_str(st, 3, effective_scope);
    sqlite3_bind_int(st, 4, enabled ? 1 : 0);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

/* Seed the built-in defaults into an empty keybindings table. Shared by fresh-database
 * creation and the v24 migration so both produce an identical keymap. */
bool edc_seed_keybindings(struct sqlite3 *db)
{
    if (!db)
        return false;
    int count = 0;
    const struct edc_keybinding_default *defs = edc_keybinding_defaults(&count);
    for (int i = 0; i < count; i++)
    {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db,
                               "INSERT OR IGNORE INTO keybindings(action_id,chord,scope,enabled,is_default) "
                               "VALUES(?,?,?,1,1)",
                               -1, &st, NULL) != SQLITE_OK)
            return false;
        sqlite3_bind_text(st, 1, defs[i].action_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, defs[i].chord, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 3, defs[i].scope, -1, SQLITE_TRANSIENT);
        const int rc = sqlite3_step(st);
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE)
            return false;
    }
    return true;
}

int edc_state_store_keybinding_reset(const char *action_id)
{
    if (!g_db)
        return -1;
    /* An override replaces the default row in place (ON CONFLICT sets is_default=0), so
     * "resetting" means deleting the override row and re-seeding that action's built-in default.
     * seed() uses INSERT OR IGNORE, so rows the user did not touch are left alone. */
    sqlite3_stmt *st = NULL;
    const char *sql = action_id && *action_id
                          ? "DELETE FROM keybindings WHERE action_id=? AND is_default=0"
                          : "DELETE FROM keybindings WHERE is_default=0";
    if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK)
        return -1;
    if (action_id && *action_id)
        bind_str(st, 1, action_id);
    if (sqlite3_step(st) != SQLITE_DONE)
    {
        sqlite3_finalize(st);
        return -1;
    }
    const int changed = sqlite3_changes(g_db);
    sqlite3_finalize(st);
    if (changed > 0 && !edc_seed_keybindings(g_db))
        return -1;
    return changed;
}
