
#include "edc_state_migrate.h"

#include "edc_chat_bubble_line.h"
#include "edc_compat.h"
#include "edc_state_store.h"
#include "edc_version.h"
#include "log.h"
#include "sds.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <sqlite3.h>

#ifdef _WIN32
#include <io.h>
#define edc_unlink _unlink
#else
#include <unistd.h>
#define edc_unlink unlink
#endif

static void set_err(char *err, size_t cap, const char *fmt, ...)
{
    if (!err || cap == 0)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, cap, fmt, ap);
    va_end(ap);
}

static bool run_sql(sqlite3 *db, const char *sql, const char *what, char *err, size_t cap)
{
    char *msg = NULL;
    const int rc = sqlite3_exec(db, sql, NULL, NULL, &msg);
    if (rc != SQLITE_OK)
    {
        set_err(err, cap, "%s failed: %s", what, msg ? msg : sqlite3_errmsg(db));
        sqlite3_free(msg);
        return false;
    }
    sqlite3_free(msg);
    return true;
}

static bool query_one_int(sqlite3 *db, const char *sql, sqlite3_int64 *out, char *err,
                          size_t cap)
{
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
    {
        set_err(err, cap, "prepare failed: %s", sqlite3_errmsg(db));
        return false;
    }
    const int rc = sqlite3_step(st);
    bool ok = false;
    if (rc == SQLITE_ROW)
    {
        *out = sqlite3_column_int64(st, 0);
        ok = true;
    }
    else if (rc != SQLITE_DONE)
    {
        set_err(err, cap, "query failed: %s", sqlite3_errmsg(db));
    }
    sqlite3_finalize(st);
    return ok;
}

static bool query_one_text(sqlite3 *db, const char *sql, char *out, size_t cap, char *err,
                           size_t err_cap)
{
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
    {
        set_err(err, err_cap, "prepare failed: %s", sqlite3_errmsg(db));
        return false;
    }
    const int rc = sqlite3_step(st);
    bool ok = false;
    if (rc == SQLITE_ROW)
    {
        const char *t = (const char *)sqlite3_column_text(st, 0);
        snprintf(out, cap, "%s", t ? t : "");
        ok = true;
    }
    else if (rc != SQLITE_DONE)
    {
        set_err(err, err_cap, "query failed: %s", sqlite3_errmsg(db));
    }
    sqlite3_finalize(st);
    return ok;
}

static bool has_column(sqlite3 *db, const char *table, const char *column)
{
    sds sql = sdscatprintf(sdsempty(), "SELECT count(*) FROM pragma_table_info('%s') "
                                       "WHERE name='%s'",
                           table, column);
    sqlite3_int64 n = 0;
    char err[256];
    const bool ok = query_one_int(db, sql, &n, err, sizeof err);
    sdsfree(sql);
    return ok && n == 1;
}

/* Is |column| declared NOT NULL on |table|? pragma_table_info.notnull is 1 for a
 * NOT NULL column. Returns false when the column is absent or the query fails. */
/* "notnull" is a keyword in SQLite: it must be quoted or the prepare fails with
 * 'near "notnull": syntax error'. False when the column is absent or the query fails. */
static bool column_is_notnull(sqlite3 *db, const char *table, const char *column,
                              char *err, size_t cap)
{
    sds sql = sdscatprintf(sdsempty(), "SELECT \"notnull\" FROM pragma_table_info('%s') "
                                       "WHERE name='%s'",
                           table, column);
    sqlite3_int64 n = 0;
    const bool ok = query_one_int(db, sql, &n, err, cap) && n == 1;
    sdsfree(sql);
    return ok;
}

/* On failure the partial destination is removed: a truncated copy that looks like a backup is
 * worse than no backup, because the next thing to happen is someone trusting it. */
static bool copy_file(const char *src, const char *dst, char *err, size_t cap)
{
    FILE *in = fopen(src, "rb");
    if (!in)
    {
        set_err(err, cap, "cannot open %s: %s", src, strerror(errno));
        return false;
    }
    FILE *out = fopen(dst, "wb");
    if (!out)
    {
        set_err(err, cap, "cannot create %s: %s", dst, strerror(errno));
        fclose(in);
        return false;
    }

    bool ok = true;
    char buf[64 * 1024];
    for (;;)
    {
        const size_t n = fread(buf, 1, sizeof buf, in);
        if (n > 0 && fwrite(buf, 1, n, out) != n)
        {
            set_err(err, cap, "cannot write %s: %s", dst, strerror(errno));
            ok = false;
            break;
        }
        if (n < sizeof buf)
        {
            if (ferror(in))
            {
                set_err(err, cap, "cannot read %s: %s", src, strerror(errno));
                ok = false;
            }
            break;
        }
    }

    if (ok && fflush(out) != 0)
    {
        set_err(err, cap, "cannot flush %s: %s", dst, strerror(errno));
        ok = false;
    }
    if (fclose(out) != 0 && ok)
    {
        set_err(err, cap, "cannot close %s: %s", dst, strerror(errno));
        ok = false;
    }
    fclose(in);

    if (!ok)
        edc_unlink(dst);
    return ok;
}

static bool file_is_healthy_db(const char *path, int *task_rows, char *err, size_t cap)
{
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK)
    {
        set_err(err, cap, "cannot open %s: %s", path, db ? sqlite3_errmsg(db) : "out of memory");
        if (db)
            sqlite3_close(db);
        return false;
    }

    char check[128] = {0};
    char qerr[256] = {0};
    bool ok = query_one_text(db, "PRAGMA quick_check(1)", check, sizeof check, qerr, sizeof qerr);
    if (ok && strcmp(check, "ok") != 0)
    {
        set_err(err, cap, "%s failed quick_check: %s", path, check);
        ok = false;
    }
    if (ok && task_rows)
    {
        sqlite3_int64 n = 0;
        if (query_one_int(db, "SELECT count(*) FROM tasks", &n, qerr, sizeof qerr))
            *task_rows = (int)n;
    }
    sqlite3_close(db);
    return ok;
}

/* Fold the WAL back into the main file, then copy it aside: after TRUNCATE the main file IS the
 * whole database. The siblings are copied when they exist, because a checkpoint can legitimately
 * refuse (a reader holding an old snapshot) and then the -wal is part of the data. */
static bool backup_database(sqlite3 *db, const char *db_path, int from, sds *out_path,
                           char *err, size_t cap)
{
    if (!run_sql(db, "PRAGMA wal_checkpoint(TRUNCATE)", "wal checkpoint", err, cap))
    {
        log_warn("state_store: wal checkpoint before backup failed (%s); copying -wal too", err);
    }

    struct tm tm_now;
    const time_t now = time(NULL);
    char stamp[32] = "unknown";
    if (edc_localtime_r(&now, &tm_now) && strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm_now) == 0)
        snprintf(stamp, sizeof stamp, "unknown");

    sds dst = sdscatprintf(sdsempty(), "%s.v%d.%s", db_path, from, stamp);
    if (!copy_file(db_path, dst, err, cap))
    {
        sdsfree(dst);
        return false;
    }

    const char *suffixes[] = {"-wal", "-shm"};
    for (size_t i = 0; i < sizeof suffixes / sizeof suffixes[0]; i++)
    {
        sds src = sdscatprintf(sdsempty(), "%s%s", db_path, suffixes[i]);
        FILE *probe = fopen(src, "rb");
        const bool present = probe != NULL;
        if (probe)
            fclose(probe);
        if (present)
        {
            sds side = sdscatprintf(sdsempty(), "%s%s", dst, suffixes[i]);
            char side_err[256] = {0};
            if (!copy_file(src, side, side_err, sizeof side_err))
            {
                log_warn("state_store: could not copy %s (%s)", src, side_err);
                edc_unlink(side);
            }
            sdsfree(side);
        }
        sdsfree(src);
    }

    int rows = 0;
    if (!file_is_healthy_db(dst, &rows, err, cap))
    {
        sdsfree(dst);
        return false;
    }

    log_info("state_store: backup written to %s (%d task rows, quick_check ok)", dst, rows);
    if (out_path)
        *out_path = dst;
    else
        sdsfree(dst);
    return true;
}

struct row_baseline
{
    const char *table;
    sqlite3_int64 before;
};

static bool capture_row_counts(sqlite3 *db, struct row_baseline *rows, size_t n, char *err,
                               size_t cap)
{
    for (size_t i = 0; i < n; i++)
    {
        sds sql = sdscatprintf(sdsempty(), "SELECT count(*) FROM %s", rows[i].table);
        char qerr[256] = {0};
        const bool ok = query_one_int(db, sql, &rows[i].before, qerr, sizeof qerr);
        sdsfree(sql);
        if (!ok)
        {
            set_err(err, cap, "cannot count %s: %s", rows[i].table, qerr);
            return false;
        }
    }
    return true;
}

static bool step_v7_to_v8(sqlite3 *db, char *err, size_t cap)
{
    if (!run_sql(db, "ALTER TABLE tasks ADD COLUMN memo_baseline_done INTEGER NOT NULL DEFAULT 0",
                 "add tasks.memo_baseline_done", err, cap))
        return false;
    if (!run_sql(db, "ALTER TABLE memo_events ADD COLUMN changed INTEGER NOT NULL DEFAULT 0",
                 "add memo_events.changed", err, cap))
        return false;
    if (!run_sql(db,
                 "UPDATE tasks SET memo_baseline_done = "
                 "CASE WHEN memo_seen_seq > 0 THEN 1 ELSE 0 END",
                 "backfill memo_baseline_done", err, cap))
        return false;
    return true;
}

static bool verify_v8(sqlite3 *db, char *err, size_t cap)
{
    if (!has_column(db, "tasks", "memo_baseline_done"))
    {
        set_err(err, cap, "v8 is stamped but tasks has no memo_baseline_done column");
        return false;
    }
    if (!has_column(db, "memo_events", "changed"))
    {
        set_err(err, cap, "v8 is stamped but memo_events has no changed column");
        return false;
    }

    sqlite3_int64 n = 0;
    if (!query_one_int(db, "SELECT count(*) FROM tasks "
                           "WHERE memo_baseline_done NOT IN (0, 1)",
                       &n, err, cap))
        return false;
    if (n != 0)
    {
        set_err(err, cap, "%lld tasks have a non-boolean memo_baseline_done", (long long)n);
        return false;
    }

    if (!query_one_int(db, "SELECT count(*) FROM tasks "
                           "WHERE memo_seen_seq > 0 AND memo_baseline_done = 0",
                       &n, err, cap))
        return false;
    if (n != 0)
    {
        set_err(err, cap, "%lld tasks are un-baselined but have memo_seen_seq > 0",
                (long long)n);
        return false;
    }
    return true;
}

static bool step_v8_to_v9(sqlite3 *db, char *err, size_t cap)
{
    if (!run_sql(db,
                 "CREATE TABLE IF NOT EXISTS chat_bubbles ("
                 "  session_id TEXT NOT NULL,"
                 "  seq        INTEGER NOT NULL,"
                 "  line       TEXT NOT NULL,"
                 "  PRIMARY KEY (session_id, seq)"
                 ")",
                 "create chat_bubbles", err, cap))
        return false;
    return run_sql(db,
                   "CREATE INDEX IF NOT EXISTS chat_bubbles_by_session "
                   "ON chat_bubbles(session_id, seq DESC)",
                   "create chat_bubbles_by_session", err, cap);
}

static bool verify_v9(sqlite3 *db, char *err, size_t cap)
{
    sqlite3_int64 n = 0;
    if (!query_one_int(db,
                       "SELECT count(*) FROM sqlite_master "
                       "WHERE type='table' AND name='chat_bubbles'",
                       &n, err, cap))
        return false;
    if (n != 1)
    {
        set_err(err, cap, "v9 is stamped but chat_bubbles is missing");
        return false;
    }
    if (!query_one_int(db,
                       "SELECT count(*) FROM sqlite_master "
                       "WHERE type='index' AND name='chat_bubbles_by_session'",
                       &n, err, cap))
        return false;
    if (n != 1)
    {
        set_err(err, cap, "v9 is stamped but chat_bubbles_by_session is missing");
        return false;
    }
    return true;
}

static bool step_v9_to_v10(sqlite3 *db, char *err, size_t cap)
{
    return run_sql(db,
                   "ALTER TABLE groups ADD COLUMN fold_corpus_budget INTEGER NOT NULL DEFAULT 0",
                   "add groups.fold_corpus_budget", err, cap);
}

static bool verify_v10(sqlite3 *db, char *err, size_t cap)
{
    if (!has_column(db, "groups", "fold_corpus_budget"))
    {
        set_err(err, cap, "v10 is stamped but groups has no fold_corpus_budget column");
        return false;
    }
    sqlite3_int64 n = 0;
    if (!query_one_int(db, "SELECT count(*) FROM groups WHERE fold_corpus_budget != 0", &n, err,
                       cap))
        return false;
    if (n != 0)
    {
        set_err(err, cap, "%lld groups have a non-default fold_corpus_budget after migration",
                (long long)n);
        return false;
    }
    return true;
}

static bool step_v10_to_v11(sqlite3 *db, char *err, size_t cap)
{
    return run_sql(db,
                   "ALTER TABLE groups ADD COLUMN fold_failure_state INTEGER NOT NULL DEFAULT 0",
                   "add groups.fold_failure_state", err, cap) &&
           run_sql(db,
                   "ALTER TABLE groups ADD COLUMN fold_held INTEGER NOT NULL DEFAULT 0",
                   "add groups.fold_held", err, cap);
}

static bool verify_v11(sqlite3 *db, char *err, size_t cap)
{
    if (!has_column(db, "groups", "fold_failure_state") || !has_column(db, "groups", "fold_held"))
    {
        set_err(err, cap, "v11 is stamped but groups is missing a fold-state column");
        return false;
    }
    sqlite3_int64 n = 0;
    if (!query_one_int(db, "SELECT count(*) FROM groups WHERE fold_failure_state != 0 OR fold_held != 0",
                       &n, err, cap))
        return false;
    if (n != 0)
    {
        set_err(err, cap, "%lld groups have a non-default fold state after migration", (long long)n);
        return false;
    }
    return true;
}

static bool step_v11_to_v12(sqlite3 *db, char *err, size_t cap)
{
    return run_sql(db, "ALTER TABLE memo_entries ADD COLUMN read_count INTEGER NOT NULL DEFAULT 0",
                   "add memo_entries.read_count", err, cap);
}

static bool verify_v12(sqlite3 *db, char *err, size_t cap)
{
    if (!has_column(db, "memo_entries", "read_count"))
    {
        set_err(err, cap, "v12 is stamped but memo_entries has no read_count column");
        return false;
    }
    sqlite3_int64 n = 0;
    if (!query_one_int(db, "SELECT count(*) FROM memo_entries WHERE read_count != 0", &n, err, cap))
        return false;
    if (n != 0)
    {
        set_err(err, cap, "%lld entries have a non-default read_count after migration", (long long)n);
        return false;
    }
    return true;
}

static bool step_v12_to_v13(sqlite3 *db, char *err, size_t cap)
{
    return run_sql(db, "ALTER TABLE memo_entries RENAME COLUMN read_count TO get_count",
                   "rename memo_entries.read_count to get_count", err, cap) &&
           run_sql(db, "ALTER TABLE memo_entries ADD COLUMN search_count INTEGER NOT NULL DEFAULT 0",
                   "add memo_entries.search_count", err, cap);
}

static bool verify_v13(sqlite3 *db, char *err, size_t cap)
{
    if (!has_column(db, "memo_entries", "get_count") || !has_column(db, "memo_entries", "search_count"))
    {
        set_err(err, cap, "v13 is stamped but memo_entries is missing a usage-count column");
        return false;
    }
    if (has_column(db, "memo_entries", "read_count"))
    {
        set_err(err, cap, "v13 is stamped but the old read_count column still exists");
        return false;
    }
    sqlite3_int64 n = 0;
    if (!query_one_int(db, "SELECT count(*) FROM memo_entries WHERE search_count != 0", &n, err, cap))
        return false;
    if (n != 0)
    {
        set_err(err, cap, "%lld entries have a non-default search_count after migration", (long long)n);
        return false;
    }
    return true;
}

static bool step_v13_to_v14(sqlite3 *db, char *err, size_t cap)
{
    return run_sql(db, "ALTER TABLE groups ADD COLUMN extract_summary_budget INTEGER NOT NULL DEFAULT 0",
                   "add groups.extract_summary_budget", err, cap);
}

static bool verify_v14(sqlite3 *db, char *err, size_t cap)
{
    if (!has_column(db, "groups", "extract_summary_budget"))
    {
        set_err(err, cap, "v14 is stamped but groups has no extract_summary_budget column");
        return false;
    }
    sqlite3_int64 n = 0;
    if (!query_one_int(db, "SELECT count(*) FROM groups WHERE extract_summary_budget != 0", &n, err, cap))
        return false;
    if (n != 0)
    {
        set_err(err, cap, "%lld groups have a non-default extract_summary_budget after migration",
                (long long)n);
        return false;
    }
    return true;
}

static bool step_v14_to_v15(sqlite3 *db, char *err, size_t cap)
{
    return run_sql(db,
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
                   "  once           INTEGER NOT NULL DEFAULT 0"
                   ");",
                   "create jobs table", err, cap) &&
           run_sql(db, "CREATE INDEX IF NOT EXISTS jobs_by_next_run ON jobs(next_run_at);",
                   "create jobs_by_next_run index", err, cap);
}

static bool verify_v15(sqlite3 *db, char *err, size_t cap)
{
    if (!has_column(db, "jobs", "job_id") || !has_column(db, "jobs", "next_run_at"))
    {
        set_err(err, cap, "v15 is stamped but jobs table is missing or malformed");
        return false;
    }
    sqlite3_int64 n = 0;
    if (!query_one_int(db, "SELECT count(*) FROM sqlite_master WHERE type='table' AND name='jobs'", &n, err, cap))
        return false;
    if (n != 1)
    {
        set_err(err, cap, "v15: expected exactly one jobs table, found %lld", (long long)n);
        return false;
    }
    return true;
}

static bool step_v15_to_v16(sqlite3 *db, char *err, size_t cap)
{
    return run_sql(db, "UPDATE sessions SET workdir='' WHERE workdir IS NULL",
                   "backfill sessions.workdir NULL -> ''", err, cap) &&
           run_sql(db, "ALTER TABLE sessions ALTER COLUMN workdir SET NOT NULL",
                   "make sessions.workdir NOT NULL", err, cap);
}

static bool verify_v16(sqlite3 *db, char *err, size_t cap)
{
    return column_is_notnull(db, "sessions", "workdir", err, cap);
}

static bool step_v16_to_v17(sqlite3 *db, char *err, size_t cap)
{
    return run_sql(db, "ALTER TABLE groups ADD COLUMN is_archived INTEGER NOT NULL DEFAULT 0",
                   "add groups.is_archived", err, cap) &&
           run_sql(db, "ALTER TABLE groups ADD COLUMN archived_at INTEGER NOT NULL DEFAULT 0",
                   "add groups.archived_at", err, cap) &&
           run_sql(db, "ALTER TABLE groups ADD COLUMN idle_since INTEGER NOT NULL DEFAULT 0",
                   "add groups.idle_since", err, cap);
}

static bool verify_v17(sqlite3 *db, char *err, size_t cap)
{
    if (!has_column(db, "groups", "is_archived") || !has_column(db, "groups", "archived_at") ||
        !has_column(db, "groups", "idle_since"))
    {
        set_err(err, cap, "v17 is stamped but groups lacks is_archived / archived_at / idle_since");
        return false;
    }
    sqlite3_int64 n = 0;
    if (!query_one_int(db, "SELECT count(*) FROM groups WHERE is_archived != 0 OR archived_at != 0", &n, err, cap))
        return false;
    if (n != 0)
    {
        set_err(err, cap, "%lld groups have non-default retirement fields after migration", (long long)n);
        return false;
    }
    return true;
}

static bool step_v17_to_v18(sqlite3 *db, char *err, size_t cap)
{
    static const char *const kAdd[] = {
        "ALTER TABLE groups ADD COLUMN is_archived INTEGER NOT NULL DEFAULT 0",
        "ALTER TABLE groups ADD COLUMN archived_at INTEGER NOT NULL DEFAULT 0",
        "ALTER TABLE groups ADD COLUMN idle_since INTEGER NOT NULL DEFAULT 0",
    };
    static const char *const kCols[] = {"is_archived", "archived_at", "idle_since"};
    for (size_t i = 0; i < sizeof kCols / sizeof kCols[0]; i++)
        if (!has_column(db, "groups", kCols[i]) &&
            !run_sql(db, kAdd[i], "add retirement column (v18 repair)", err, cap))
            return false;
    return true;
}

static bool verify_v18(sqlite3 *db, char *err, size_t cap)
{
    static const char *const kCols[] = {"is_archived", "archived_at", "idle_since"};
    for (size_t i = 0; i < sizeof kCols / sizeof kCols[0]; i++)
        if (!has_column(db, "groups", kCols[i]))
        {
            set_err(err, cap, "v18 is stamped but groups still lacks a retirement/idle column");
            return false;
        }
    return true;
}

static bool step_v18_to_v19(sqlite3 *db, char *err, size_t cap)
{
    if (has_column(db, "chat_bubbles", "kind"))
        return true;

    if (!has_column(db, "chat_bubbles", "line"))
        return run_sql(db,
                       "CREATE TABLE IF NOT EXISTS chat_bubbles ("
                       "  session_id TEXT NOT NULL, seq INTEGER NOT NULL, kind TEXT NOT NULL,"
                       "  render_pref INTEGER NOT NULL, task_id TEXT NOT NULL, header TEXT NOT NULL,"
                       "  content TEXT NOT NULL, highlight_lang TEXT NOT NULL DEFAULT '',"
                       "  PRIMARY KEY (session_id, seq))", "create chat_bubbles (v19)", err, cap) &&
               run_sql(db,
                       "CREATE INDEX IF NOT EXISTS chat_bubbles_by_session "
                       "ON chat_bubbles(session_id, seq DESC)", "create chat_bubbles index (v19)", err, cap);

    if (!run_sql(db, "ALTER TABLE chat_bubbles RENAME TO chat_bubbles_v18",
                 "rename chat_bubbles to v18", err, cap) ||
        !run_sql(db,
                 "CREATE TABLE chat_bubbles ("
                 "  session_id TEXT NOT NULL,"
                 "  seq INTEGER NOT NULL,"
                 "  kind TEXT NOT NULL,"
                 "  render_pref INTEGER NOT NULL,"
                 "  task_id TEXT NOT NULL,"
                 "  header TEXT NOT NULL,"
                 "  content TEXT NOT NULL,"
                 "  highlight_lang TEXT NOT NULL DEFAULT '',"
                 "  PRIMARY KEY (session_id, seq))",
                 "create typed chat_bubbles", err, cap))
        return false;

    sqlite3_stmt *rd = NULL;
    sqlite3_stmt *wr = NULL;
    bool ok = false;
    if (sqlite3_prepare_v2(db, "SELECT session_id,seq,line FROM chat_bubbles_v18", -1, &rd, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(db,
                           "INSERT INTO chat_bubbles(session_id,seq,kind,render_pref,task_id,header,content,highlight_lang)"
                           " VALUES(?,?,?,?,?,?,?,?)", -1, &wr, NULL) != SQLITE_OK)
    {
        set_err(err, cap, "prepare chat_bubbles v19 rewrite failed: %s", sqlite3_errmsg(db));
        goto done;
    }
    int rc;
    while ((rc = sqlite3_step(rd)) == SQLITE_ROW)
    {
        const char *sid = (const char *)sqlite3_column_text(rd, 0);
        sqlite3_int64 seq = sqlite3_column_int64(rd, 1);
        const char *line = (const char *)sqlite3_column_text(rd, 2);
        char *kind = NULL, *task_id = NULL, *header = NULL, *content = NULL, *lang = NULL;
        int pref = 0;
        if (!line || !edc_chat_bubble_decode_line(line, &kind, &pref, &task_id, &header, &content, &lang))
        {
            kind = strdup("sys");
            pref = 0; task_id = strdup(""); header = strdup(""); content = strdup("");
        }
        sqlite3_bind_text(wr, 1, sid ? sid : "", -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(wr, 2, seq);
        sqlite3_bind_text(wr, 3, kind, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(wr, 4, pref);
        sqlite3_bind_text(wr, 5, task_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(wr, 6, header, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(wr, 7, content, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(wr, 8, "", -1, SQLITE_TRANSIENT);
        bool ins = sqlite3_step(wr) == SQLITE_DONE;
        sqlite3_reset(wr);
        free(kind); free(task_id); free(header); free(content); free(lang);
        if (!ins)
        {
            set_err(err, cap, "insert typed chat_bubbles row failed: %s", sqlite3_errmsg(db));
            goto done;
        }
    }
    if (rc != SQLITE_DONE)
    {
        set_err(err, cap, "scan chat_bubbles_v18 failed: %s", sqlite3_errmsg(db));
        goto done;
    }
    ok = run_sql(db,
                 "CREATE INDEX IF NOT EXISTS chat_bubbles_by_session "
                 "ON chat_bubbles(session_id, seq DESC)",
                 "recreate chat_bubbles index", err, cap) &&
         run_sql(db, "DROP TABLE chat_bubbles_v18", "drop chat_bubbles_v18", err, cap);

done:
    if (rd) sqlite3_finalize(rd);
    if (wr) sqlite3_finalize(wr);
    return ok;
}

static bool verify_v19(sqlite3 *db, char *err, size_t cap)
{
    static const char *const kCols[] = {"kind", "render_pref", "task_id", "header",
                                        "content", "highlight_lang"};
    for (size_t i = 0; i < sizeof kCols / sizeof kCols[0]; i++)
        if (!has_column(db, "chat_bubbles", kCols[i]))
        {
            set_err(err, cap, "v19 is stamped but chat_bubbles lacks column %s", kCols[i]);
            return false;
        }
    if (has_column(db, "chat_bubbles", "line"))
    {
        set_err(err, cap, "v19 is stamped but the old line column still exists");
        return false;
    }
    return true;
}

static bool step_v19_to_v20(sqlite3 *db, char *err, size_t cap)
{
    /* Scheduled jobs gain a creation-time landing zone: an opaque session label and a
     * group id within it, so a fired job lands where it was created instead of wherever
     * the user happens to be. Defaults pin nothing (= active session, foreground group),
     * which is exactly the pre-v20 behaviour -- existing jobs keep it.
     *
     * A real v19 database always has the jobs table (created back at v15), but the
     * migration tests build minimal fixtures stamped at older versions that skip it, so
     * ensure the table exists before adding the columns. Idempotent via has_column so a
     * half-applied step can be repaired on retry. */
    if (!run_sql(db,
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
                 ");",
                 "ensure jobs table (v20)", err, cap))
        return false;
    if (!has_column(db, "jobs", "session_id") &&
        !run_sql(db, "ALTER TABLE jobs ADD COLUMN session_id TEXT NOT NULL DEFAULT ''",
                 "add jobs.session_id (v20)", err, cap))
        return false;
    if (!has_column(db, "jobs", "group_id") &&
        !run_sql(db, "ALTER TABLE jobs ADD COLUMN group_id INTEGER NOT NULL DEFAULT 0",
                 "add jobs.group_id (v20)", err, cap))
        return false;
    return true;
}

static bool verify_v20(sqlite3 *db, char *err, size_t cap)
{
    if (!has_column(db, "jobs", "session_id") || !has_column(db, "jobs", "group_id"))
    {
        set_err(err, cap, "v20 is stamped but jobs lacks session_id / group_id");
        return false;
    }
    return true;
}

static bool step_v20_to_v21(sqlite3 *db, char *err, size_t cap)
{
    /* Each session remembers its own decision about project-level MCP config. A single TEXT
     * column holds a compact JSON object keyed by tool id; '' means "not decided yet". Idempotent
     * via has_column so a half-applied step can be repaired on retry. */
    if (has_column(db, "sessions", "project_mcp_decision"))
        return true;
    return run_sql(db,
                   "ALTER TABLE sessions ADD COLUMN project_mcp_decision TEXT NOT NULL DEFAULT ''",
                   "add sessions.project_mcp_decision (v21)", err, cap);
}

static bool verify_v21(sqlite3 *db, char *err, size_t cap)
{
    if (!has_column(db, "sessions", "project_mcp_decision"))
    {
        set_err(err, cap, "v21 is stamped but sessions lacks project_mcp_decision");
        return false;
    }
    return true;
}

static bool step_v21_to_v22(sqlite3 *db, char *err, size_t cap)
{
    /* Each group carries a short LLM-generated display title ('' = none yet). Constant default
     * keeps this O(1); idempotent via has_column so a half-applied step can be repaired. */
    if (has_column(db, "groups", "title"))
        return true;
    return run_sql(db, "ALTER TABLE groups ADD COLUMN title TEXT NOT NULL DEFAULT ''",
                   "add groups.title (v22)", err, cap);
}

static bool verify_v22(sqlite3 *db, char *err, size_t cap)
{
    if (!has_column(db, "groups", "title"))
    {
        set_err(err, cap, "v22 is stamped but groups lacks title");
        return false;
    }
    return true;
}

static bool step_v22_to_v23(sqlite3 *db, char *err, size_t cap)
{
    /* v23 gives each session an is_open flag: a tab strip shows only open sessions, while a
     * closed one keeps all its data and can be reopened. The column defaults to 0 (closed), then
     * exactly the active session is opened -- so an upgrade lands with ONE tab, the one the user
     * was looking at, not a screenful of resurrected tabs. Idempotent via has_column so a
     * half-applied step can be repaired on retry: the UPDATE is harmless to re-run (it sets the
     * same active row open again) and never closes a session the user opened meanwhile. */
    if (has_column(db, "sessions", "is_open"))
        return true;
    if (!run_sql(db, "ALTER TABLE sessions ADD COLUMN is_open INTEGER NOT NULL DEFAULT 0",
                 "add sessions.is_open (v23)", err, cap))
        return false;
    /* Synthetic migration fixtures build a minimal sessions table (only session_id/workdir)
     * to test the task-side steps; they have no is_active column. Guard the backfill so those
     * fixtures still migrate -- a real v22 database always has is_active. */
    if (!has_column(db, "sessions", "is_active"))
        return true;
    return run_sql(db, "UPDATE sessions SET is_open=1 WHERE is_active=1",
                   "open active session (v23)", err, cap);
}

static bool verify_v23(sqlite3 *db, char *err, size_t cap)
{
    if (!has_column(db, "sessions", "is_open"))
    {
        set_err(err, cap, "v23 is stamped but sessions lacks is_open");
        return false;
    }
    /* Minimal synthetic fixtures have no is_active; for them the column's presence is all
     * there is to verify (the real-schema case is covered by the dedicated v23 test). */
    if (!has_column(db, "sessions", "is_active"))
        return true;
    sqlite3_int64 active = 0;
    if (!query_one_int(db, "SELECT count(*) FROM sessions WHERE is_active=1", &active, err, cap))
        return false;
    sqlite3_int64 active_and_open = 0;
    if (!query_one_int(db, "SELECT count(*) FROM sessions WHERE is_active=1 AND is_open=1",
                       &active_and_open, err, cap))
        return false;
    /* The active session must be open after migration. Using active-vs-(active AND open)
     * (rather than open-vs-active) means a missing backfill is caught even when there are no
     * other open rows: active=1 but active_and_open=0. */
    if (active_and_open != active)
    {
        set_err(err, cap, "v23: the active session was not opened");
        return false;
    }
    sqlite3_int64 open = 0;
    if (!query_one_int(db, "SELECT count(*) FROM sessions WHERE is_open=1", &open, err, cap))
        return false;
    if (open > active)
    {
        set_err(err, cap, "v23: more sessions are open than are active");
        return false;
    }
    return true;
}

/* Defined in edc_state_store.c; seeds default key bindings from the shared built-in table. */
extern bool edc_seed_keybindings(struct sqlite3 *db);

static bool step_v23_to_v24(sqlite3 *db, char *err, size_t cap)
{
    /* v24: configurable key bindings. Create the table and seed it from the same built-in
     * default table the TUI reads, so an upgraded install has a complete, editable keymap.
     * INSERT OR IGNORE makes a half-applied step repairable on retry. */
    if (!run_sql(db,
                 "CREATE TABLE IF NOT EXISTS keybindings ("
                 "  action_id TEXT PRIMARY KEY,"
                 "  chord TEXT NOT NULL,"
                 "  scope TEXT NOT NULL DEFAULT 'normal',"
                 "  enabled INTEGER NOT NULL DEFAULT 1,"
                 "  is_default INTEGER NOT NULL DEFAULT 1"
                 ");"
                 "CREATE UNIQUE INDEX IF NOT EXISTS keybindings_scope_chord ON keybindings(scope, chord);",
                 "create keybindings table (v24)", err, cap))
        return false;

    if (!edc_seed_keybindings(db))
    {
        set_err(err, cap, "v24: could not seed the default key bindings");
        return false;
    }
    return true;
}

static bool verify_v24(sqlite3 *db, char *err, size_t cap)
{
    sqlite3_int64 n = 0;
    if (!query_one_int(db, "SELECT count(*) FROM keybindings", &n, err, cap))
        return false;
    int expected = 0;
    edc_keybinding_defaults(&expected);
    if (n < expected)
    {
        set_err(err, cap, "v24: keybindings has %lld rows, expected at least %d", (long long)n, expected);
        return false;
    }
    sqlite3_int64 idx = 0;
    if (!query_one_int(db, "SELECT count(*) FROM sqlite_master WHERE type='index' "
                           "AND name='keybindings_scope_chord'", &idx, err, cap))
        return false;
    if (idx != 1)
    {
        set_err(err, cap, "v24: keybindings_scope_chord unique index missing");
        return false;
    }
    return true;
}

/* v25: retire the session.new shortcut and rebind session navigation to keys that do not need
 * PageUp/PageDown. Also drop the never-fireable help binding (Ctrl-H is read as Backspace).
 * Only default rows are touched; a user's own overrides are left alone. session.new must be
 * deleted before session.next takes <C-N>, or the UNIQUE(scope,chord) index rejects the update. */
static bool step_v24_to_v25(sqlite3 *db, char *err, size_t cap)
{
    if (!run_sql(db,
                 "DELETE FROM keybindings WHERE action_id='session.new' AND is_default=1;"
                 "DELETE FROM keybindings WHERE action_id='help' AND is_default=1;"
                 "UPDATE keybindings SET chord='<C-N>' WHERE action_id='session.next' AND is_default=1;"
                 "UPDATE keybindings SET chord='<C-P>' WHERE action_id='session.prev' AND is_default=1;",
                 "rebind session navigation (v25)", err, cap))
        return false;
    return true;
}

static bool verify_v25(sqlite3 *db, char *err, size_t cap)
{
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT chord FROM keybindings WHERE action_id='session.next'", -1, &st, NULL) !=
        SQLITE_OK)
    {
        set_err(err, cap, "v25: cannot read session.next binding");
        return false;
    }
    const int rc = sqlite3_step(st);
    const bool ok = rc == SQLITE_ROW && strcmp((const char *)sqlite3_column_text(st, 0), "<C-N>") == 0;
    sqlite3_finalize(st);
    if (!ok)
    {
        set_err(err, cap, "v25: session.next is not bound to <C-N>");
        return false;
    }
    return true;
}

/* v26: remove the digit jump shortcuts. Ctrl+digit is unusable on terminals that send it as a
 * bare ESC (indistinguishable from Escape); session navigation is served by <C-N>/<C-P>. Only
 * default rows are removed, so a user's own rebind of an action is untouched. */
static bool step_v25_to_v26(sqlite3 *db, char *err, size_t cap)
{
    if (!run_sql(db,
                 "DELETE FROM keybindings WHERE action_id LIKE 'session.jump_%' AND is_default=1;",
                 "remove digit jump shortcuts (v26)", err, cap))
        return false;
    return true;
}

static bool verify_v26(sqlite3 *db, char *err, size_t cap)
{
    sqlite3_int64 n = -1;
    if (!query_one_int(db, "SELECT count(*) FROM keybindings WHERE action_id LIKE 'session.jump_%'", &n, err, cap))
        return false;
    if (n != 0)
    {
        set_err(err, cap, "v26: digit jump shortcuts still present");
        return false;
    }
    return true;
}

static const struct edc_migration EDC_MIGRATIONS[] = {
    {7, step_v7_to_v8, verify_v8},
    {8, step_v8_to_v9, verify_v9},
    {9, step_v9_to_v10, verify_v10},
    {10, step_v10_to_v11, verify_v11},
    {11, step_v11_to_v12, verify_v12},
    {12, step_v12_to_v13, verify_v13},
    {13, step_v13_to_v14, verify_v14},
    {14, step_v14_to_v15, verify_v15},
    {15, step_v15_to_v16, verify_v16},
    {16, step_v16_to_v17, verify_v17},
    {17, step_v17_to_v18, verify_v18},
    {18, step_v18_to_v19, verify_v19},
    {19, step_v19_to_v20, verify_v20},
    {20, step_v20_to_v21, verify_v21},
    {21, step_v21_to_v22, verify_v22},
    {22, step_v22_to_v23, verify_v23},
    {23, step_v23_to_v24, verify_v24},
    {24, step_v24_to_v25, verify_v25},
    {25, step_v25_to_v26, verify_v26},
    {0, NULL, NULL},
};

const struct edc_migration *edc_migrations(void)
{
    return EDC_MIGRATIONS;
}

static const struct edc_migration *find_in(const struct edc_migration *registry, int from)
{
    if (!registry)
        return NULL;
    for (const struct edc_migration *m = registry; m->from != 0; m++)
        if (m->from == from)
            return m;
    return NULL;
}

const struct edc_migration *edc_migration_find(int from)
{
    return find_in(EDC_MIGRATIONS, from);
}

int edc_migration_lowest_version(void)
{
    return EDC_MIGRATIONS[0].from;
}

bool edc_migrate_run(struct sqlite3 *db, const char *db_path, int from, char *err,
                     size_t err_cap)
{
    return edc_migrate_run_with(db, db_path, from, EDC_MIGRATIONS, EDC_DB_VERSION, err,
                                err_cap);
}

bool edc_migrate_run_with(struct sqlite3 *db, const char *db_path, int from,
                          const struct edc_migration *registry, int target, char *err,
                          size_t err_cap)
{
    if (err && err_cap)
        err[0] = '\0';
    if (!db || !db_path)
    {
        set_err(err, err_cap, "no database to migrate");
        return false;
    }
    if (!registry)
    {
        set_err(err, err_cap, "no migration registry");
        return false;
    }
    if (from >= target)
    {
        set_err(err, err_cap,
                "database schema is v%d, but this EdgeClaw (%s) understands v%d -- a newer "
                "EdgeClaw wrote it. Update EdgeClaw rather than downgrading it: an older "
                "binary cannot read a newer schema and writing it back would lose whatever "
                "that version added.",
                from, edc_version(), target);
        return false;
    }
    if (from <= 0)
    {
        set_err(err, err_cap, "cannot migrate from schema v%d (no version stamp)", from);
        return false;
    }

    for (int v = from; v < target; v++)
    {
        if (!find_in(registry, v))
        {
            set_err(err, err_cap,
                    "no migration step from schema v%d: this build upgrades from v%d only. "
                    "Migrate with the python scripts in tools/ first, or use the older "
                    "binary that wrote this database.",
                    v, registry[0].from);
            return false;
        }
    }

    struct row_baseline rows[] = {
        {"sessions", 0}, {"groups", 0}, {"tasks", 0}, {"memo_entries", 0}, {"memo_events", 0},
    };
    const size_t n_rows = sizeof rows / sizeof rows[0];
    if (!capture_row_counts(db, rows, n_rows, err, err_cap))
        return false;

    sds backup = NULL;
    char backup_err[512] = {0};
    if (!backup_database(db, db_path, from, &backup, backup_err, sizeof backup_err))
    {
        set_err(err, err_cap, "refusing to migrate: the backup did not succeed (%s). The "
                              "database is untouched.",
                backup_err);
        return false;
    }

    int v = from;
    for (; v < target; v++)
    {
        const struct edc_migration *m = find_in(registry, v);
        if (!run_sql(db, "BEGIN IMMEDIATE", "begin", err, err_cap))
            goto failed;

        if (!m->step(db, err, err_cap))
        {
            run_sql(db, "ROLLBACK", "rollback", NULL, 0);
            goto failed;
        }

        {
            char stamp[64];
            snprintf(stamp, sizeof stamp, "PRAGMA user_version=%d", v + 1);
            if (!run_sql(db, stamp, "stamp user_version", err, err_cap))
            {
                run_sql(db, "ROLLBACK", "rollback", NULL, 0);
                goto failed;
            }
        }

        if (!run_sql(db, "COMMIT", "commit", err, err_cap))
        {
            run_sql(db, "ROLLBACK", "rollback", NULL, 0);
            goto failed;
        }

        if (m->verify && !m->verify(db, err, err_cap))
            goto failed;

        log_info("state_store: migrated schema v%d → v%d", v, v + 1);
    }

    if (!run_sql(db, "PRAGMA wal_checkpoint(TRUNCATE)", "wal checkpoint", err, err_cap))
        goto failed;

    {
        char qerr[256] = {0};
        for (size_t i = 0; i < n_rows; i++)
        {
            sds sql = sdscatprintf(sdsempty(), "SELECT count(*) FROM %s", rows[i].table);
            sqlite3_int64 now = 0;
            const bool ok = query_one_int(db, sql, &now, qerr, sizeof qerr);
            sdsfree(sql);
            if (!ok)
            {
                set_err(err, err_cap, "cannot recount %s: %s", rows[i].table, qerr);
                goto failed;
            }
            if (now != rows[i].before)
            {
                set_err(err, err_cap, "%s had %lld rows before migration and %lld after",
                        rows[i].table, (long long)rows[i].before, (long long)now);
                goto failed;
            }
        }
    }

    {
        char check[128] = {0};
        char qerr[256] = {0};
        if (!query_one_text(db, "PRAGMA quick_check(1)", check, sizeof check, qerr, sizeof qerr))
        {
            set_err(err, err_cap, "quick_check failed to run: %s", qerr);
            goto failed;
        }
        if (strcmp(check, "ok") != 0)
        {
            set_err(err, err_cap, "quick_check after migration: %s", check);
            goto failed;
        }
    }

    log_info("state_store: schema migrated v%d → v%d (backup: %s)", from, target,
             backup ? backup : "(none)");
    if (backup)
        sdsfree(backup);
    return true;

failed:
    {
        char reason[512];
        snprintf(reason, sizeof reason, "%s",
                 (err && err[0]) ? err : "migration failed");
        set_err(err, err_cap,
                "%s. The database was left at schema v%d; a complete backup is at %s", reason,
                v, backup ? backup : "(none)");
    }
    if (backup)
        sdsfree(backup);
    return false;
}
