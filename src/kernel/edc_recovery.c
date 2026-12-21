/* edc_recovery: detect and stage a recovery session for a damaged startup.
 *
 * The core rule, never to be broken: the REAL home, config, key and database are evidence.
 * This module only ever reads them and copies them to a scratch tree. Everything the recovery
 * session touches -- config, key, workspace, DB, logs -- lives under the scratch home, which
 * the launcher installs via EDGECLAW_HOME (NOT $HOME, so shell tools keep the user's real home).
 */

#include "edc_recovery.h"
#include "edc_state_store.h"
#include "edc_compat.h" /* S_ISREG shim on MSVC (config/key evidence checks) */
#include "edc_config.h"
#include "edc_file_utils.h"
#include "edc_path.h"
#include "edc_error.h"
#include "edc_secret.h"
#include "cJSON.h"
#include "log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifdef _WIN32
#include <direct.h>
#else
#include <unistd.h>
#endif

static char *dupstr(const char *s)
{
    if (!s)
        return NULL;
    size_t n = strlen(s) + 1;
    char *out = (char *)malloc(n);
    if (out)
        memcpy(out, s, n);
    return out;
}

static char *join2(const char *a, const char *b)
{
    sds s = edc_path_join(a, b, NULL);
    char *out = s ? dupstr(s) : NULL;
    sdsfree(s);
    return out;
}

static void set_reason(char **out, const char *fmt, ...)
{
    if (!out)
        return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    free(*out);
    *out = dupstr(buf);
}

/* Detect a damaged startup database. This runs BEFORE the app is constructed, so the DB can be
 * routed to recovery without ever being opened for writing. Only DB damage is decided here:
 * config/key failures are detected by the launcher AFTER a normal construction attempt fails
 * (at that point the secret module state is authoritative and no KDF logic need be duplicated).
 *
 * MISSING / OK / LOCKED / ERROR are all non-recovery: a missing DB is a normal first run, LOCKED
 * means another agent owns the workspace, and ERROR is reported by the normal startup path. */
char *edc_recovery_app_home(void)
{
    sds home = edc_config_resolve_bc_home();
    char *out = home ? dupstr(home) : NULL;
    sdsfree(home);
    return out;
}

edc_recovery_kind edc_recovery_detect(const char *app_home, char **out_reason)
{
    if (out_reason)
        *out_reason = NULL;
    if (!app_home || !app_home[0])
    {
        set_reason(out_reason, "no app home to inspect");
        return EDC_RECOVERY_NONE;
    }

    char *workspace = join2(app_home, "workspace");
    char *db = workspace ? join2(workspace, "edgeclaw.db") : NULL;
    free(workspace);

    if (!db)
    {
        set_reason(out_reason, "cannot locate the session database");
        return EDC_RECOVERY_NONE;
    }

    char perr[256];
    edc_store_health h = edc_state_store_probe(db, perr, sizeof(perr));
    edc_recovery_kind result = EDC_RECOVERY_NONE;
    if (h == EDC_STORE_NOT_DB || h == EDC_STORE_CORRUPT)
    {
        set_reason(out_reason, "session database damaged: %s", perr);
        result = EDC_RECOVERY_DB;
    }
    free(db);
    return result;
}

/* Classify a config.json that is already known to have made the normal startup fail. Checks
 * ONLY the things that can be decided from the bytes and files, with no KDF involved:
 *   - config.json missing / unreadable / not valid JSON -> CONFIG
 *   - config.json valid but api_key carries an EDGECLAW_ENC: ciphertext and .key_hash is
 *     missing or unreadable -> KEY (a wrong passphrase is reported by the real startup log,
 *     which the launcher prints verbatim; it still routes here as a key problem). */
edc_recovery_kind edc_recovery_classify_config(const char *app_home, char **out_reason)
{
    if (out_reason)
        *out_reason = NULL;
    char *path = join2(app_home, "config.json");
    if (!path)
    {
        set_reason(out_reason, "cannot locate config.json");
        return EDC_RECOVERY_CONFIG;
    }
    FILE *f = fopen(path, "rb");
    if (!f)
    {
        set_reason(out_reason, "config.json is missing or unreadable (%s)", path);
        free(path);
        return EDC_RECOVERY_CONFIG;
    }
    fclose(f);

    /* Parse as JSON using the loader's own behavior threshold: cJSON_Parse_WathoutComments is
     * what edc_config_load uses; a parse failure is exactly why startup returned NULL. */
    sds raw = edc_file_read(path, NULL);
    free(path);
    if (!raw)
    {
        set_reason(out_reason, "config.json could not be read");
        return EDC_RECOVERY_CONFIG;
    }
    cJSON *root = cJSON_Parse(raw);
    sdsfree(raw);
    if (!root)
    {
        set_reason(out_reason, "config.json is not valid JSON");
        return EDC_RECOVERY_CONFIG;
    }

    edc_recovery_kind result = EDC_RECOVERY_NONE;
    cJSON *api = cJSON_GetObjectItemCaseSensitive(root, "api_key");
    const char *key = cJSON_IsString(api) ? cJSON_GetStringValue(api) : NULL;
    /* Ciphertext key with no key record is a definite key failure. A present key record plus a
     * wrong passphrase is also routed here: the launcher shows the precise log line. */
    if (key && strncmp(key, BC_SECRET_PREFIX, strlen(BC_SECRET_PREFIX)) == 0)
    {
        char *keyhash = join2(app_home, ".key_hash");
        struct stat st;
        bool record_ok = keyhash && stat(keyhash, &st) == 0 && S_ISREG(st.st_mode);
        free(keyhash);
        set_reason(out_reason, record_ok
                   ? "the stored API key could not be decrypted (wrong master key / damaged .key_hash)"
                   : "the stored API key is encrypted but .key_hash is missing");
        result = EDC_RECOVERY_KEY;
    }
    cJSON_Delete(root);
    return result;
}

edc_recovery_kind edc_recovery_classify_startup_failure(const char *app_home, char **out_reason)
{
    if (out_reason)
        *out_reason = NULL;

    /* The DB is checked first. A second edgeclaw instance holding the workspace lock (or a
     * damaged DB) is the common reason a construction attempt fails while config.json and the
     * key are perfectly fine. classify_config() only sees bytes and would blame a ciphertext
     * api_key for a failure it did not cause. DB damage itself is handled by the
     * pre-construction DB recovery path, so here we only need to AVOID a false config/key
     * diagnosis. MISSING (first run) and OK/ERROR do not rule out a config/key problem, so
     * those fall through to the byte-level classifier. */
    edc_store_health db_health = EDC_STORE_ERROR;
    char db_err[256] = {0};
    char *workspace = app_home ? join2(app_home, "workspace") : NULL;
    if (workspace)
    {
        char *db = join2(workspace, "edgeclaw.db");
        if (db)
        {
            db_health = edc_state_store_probe(db, db_err, sizeof(db_err));
            free(db);
        }
        free(workspace);
    }
    if (db_health == EDC_STORE_LOCKED || db_health == EDC_STORE_NOT_DB ||
        db_health == EDC_STORE_CORRUPT)
    {
        set_reason(out_reason, "the session database is %s: %s",
                   db_health == EDC_STORE_LOCKED ? "locked by another edgeclaw instance" : "damaged",
                   db_err);
        return EDC_RECOVERY_NONE;
    }

    return edc_recovery_classify_config(app_home, out_reason);
}

/* Copy a regular file byte-for-byte. Source is opened read-only; destination is created fresh.
 * Returns false if the source does not exist or the copy cannot be completed. */
static bool copy_file(const char *src, const char *dst)
{
    FILE *in = fopen(src, "rb");
    if (!in)
        return false;
    FILE *out = fopen(dst, "wb");
    if (!out)
    {
        fclose(in);
        return false;
    }
    char buf[64 * 1024];
    bool ok = true;
    for (;;)
    {
        size_t n = fread(buf, 1, sizeof(buf), in);
        if (n > 0 && fwrite(buf, 1, n, out) != n)
        {
            ok = false;
            break;
        }
        if (n < sizeof(buf))
        {
            if (ferror(in))
                ok = false;
            break;
        }
    }
    if (fflush(out) != 0)
        ok = false;
    if (fclose(out) != 0)
        ok = false;
    fclose(in);
    if (!ok)
        remove(dst);
    return ok;
}

static bool copy_if_exists(const char *src, const char *dst)
{
    struct stat st;
    if (stat(src, &st) != 0 || !S_ISREG(st.st_mode))
        return true; /* nothing to copy is not an error */
    return copy_file(src, dst);
}

bool edc_recovery_prepare(const char *app_home, edc_recovery_kind kind,
                          const char *reason, struct edc_recovery_plan *plan, char **out_error)
{
    if (out_error)
        *out_error = NULL;
    if (!plan)
        return false;
    memset(plan, 0, sizeof(*plan));
    plan->kind = kind;
    plan->reason = dupstr(reason ? reason : "");

    plan->real_home = dupstr(app_home);
    if (!plan->real_home)
        goto fail;

    char *workspace = join2(app_home, "workspace");
    plan->real_db = workspace ? join2(workspace, "edgeclaw.db") : NULL;
    free(workspace);
    if (!plan->real_db)
        goto fail;

    /* <app_home>/.recovery/<timestamp>/ */
    char stamp[64];
    snprintf(stamp, sizeof(stamp), "%lld", (long long)time(NULL));
    char *recovery_root = join2(app_home, ".recovery");
    char *session = join2(recovery_root, stamp);
    char *evidence = join2(session, "evidence");
    char *home = join2(session, "home");

    if (!recovery_root || !session || !evidence || !home)
    {
        free(recovery_root); free(session); free(evidence); free(home);
        goto fail;
    }

    EdcError *err = NULL;
    bool ok = edc_dir_create_with_parents(evidence, 0700, &err) &&
              edc_dir_create_with_parents(home, 0700, &err);
    if (err)
    {
        set_reason(out_error, "cannot create scratch directories: %s", err->message);
        edc_error_free(err);
        free(recovery_root); free(session); free(evidence); free(home);
        goto fail;
    }
    edc_error_free(err);

    plan->evidence_dir = evidence;
    plan->scratch_home = home;
    free(recovery_root);
    free(session);

    /* Evidence: the damaged DB and any siblings, copied byte-for-byte. Reading the damaged
     * DB is safe; the real file is opened only for reading. */
    {
        char *base = join2(plan->evidence_dir, "edgeclaw.db");
        if (!copy_if_exists(plan->real_db, base))
        {
            set_reason(out_error, "could not copy the damaged database for evidence");
            free(base);
            goto fail;
        }
        free(base);

        const char *suffixes[] = {"-wal", "-shm"};
        for (size_t i = 0; i < 2; i++)
        {
            char *src = (char *)malloc(strlen(plan->real_db) + strlen(suffixes[i]) + 1);
            char *dst = (char *)malloc(strlen(plan->evidence_dir) + 32 + strlen(suffixes[i]) + 1);
            if (!src || !dst)
            {
                free(src); free(dst);
                goto fail;
            }
            sprintf(src, "%s%s", plan->real_db, suffixes[i]);
            sprintf(dst, "%s/edgeclaw.db%s", plan->evidence_dir, suffixes[i]);
            (void)copy_if_exists(src, dst);
            free(src);
            free(dst);
        }
    }

    if (kind == EDC_RECOVERY_DB)
    {
        /* The real config/key are intact -- reuse them in the scratch home so the agent has a
         * working LLM connection. The scratch workspace is left empty: a fresh DB is created. */
        const char *names[] = {"config.json", ".key_hash"};
        for (size_t i = 0; i < 2; i++)
        {
            char *src = join2(app_home, names[i]);
            char *dst = join2(home, names[i]);
            (void)copy_if_exists(src, dst);
            free(src);
            free(dst);
        }
    }
    else
    {
        /* CONFIG / KEY damage: the real DB is healthy. Mount a byte-for-byte COPY of it in the
         * scratch workspace so the recovery session sees the full conversation history; the
         * real DB is never opened for writing. A fresh default config (onboarded=false) is
         * materialized by edc_app_new(setup=true), driven by the launcher via EDGECLAW_SETUP. */
        char *scratch_ws = join2(home, "workspace");
        EdcError *werr = NULL;
        bool ws_ok = scratch_ws && edc_dir_create_with_parents(scratch_ws, 0700, &werr);
        if (werr)
            edc_error_free(werr);
        if (ws_ok)
        {
            char *db_copy = join2(scratch_ws, "edgeclaw.db");
            (void)copy_if_exists(plan->real_db, db_copy);
            free(db_copy);
        }
        free(scratch_ws);
    }

    return true;

fail:
    edc_recovery_plan_free(plan);
    return false;
}

char *edc_recovery_guidance(const struct edc_recovery_plan *plan)
{
    if (!plan)
        return dupstr("");

    const char *head =
        "You are in EdgeClaw RECOVERY MODE. The real files under your home are EVIDENCE and are "
        "READ-ONLY: do not write, delete, rename, or overwrite anything there. Work only in the "
        "scratch home (EDGECLAW_HOME).\n\n";

    char *body = NULL;
    if (plan->kind == EDC_RECOVERY_DB)
    {
        body = (char *)malloc(4096);
        if (body)
            snprintf(body, 4096,
                     "Problem: %s\n\n"
                     "An untouched byte-for-byte copy of the damaged database is at:\n  %s\n\n"
                     "Your job: salvage as much as possible FROM THE COPY into a NEW database "
                     "under the scratch home. Suggested approaches:\n"
                     "  1. sqlite3 '<copy>' \".recover\" > salvaged.sql, then build a fresh DB from it.\n"
                     "  2. If only page 1 is wiped: copy the DB, then transplant page 1 from a "
                     "matching-version backup (edgeclaw.db.vN.<timestamp>) onto the copy.\n"
                     "  3. Verify with PRAGMA integrity_check before considering it recovered.\n"
                     "Install a DB-recovery skill if you need more capability.\n"
                     "Do NOT modify the real database at %s.\n",
                     plan->reason ? plan->reason : "(database damaged)",
                     plan->evidence_dir ? plan->evidence_dir : "(unknown)",
                     plan->real_db ? plan->real_db : "(unknown)");
    }
    else
    {
        body = (char *)malloc(2048);
        if (body)
            snprintf(body, 2048,
                     "Problem: %s\n\n"
                     "A fresh configuration has been created in the scratch home and the setup "
                     "wizard will open now. Use it to re-enter your API key and settings. "
                     "Your original config.json / .key_hash under %s are untouched evidence.\n",
                     plan->reason ? plan->reason : "(configuration damaged)",
                     plan->real_home ? plan->real_home : "(your real home)");
    }

    size_t n = strlen(head) + (body ? strlen(body) : 0) + 1;
    char *out = (char *)malloc(n);
    if (out)
    {
        snprintf(out, n, "%s%s", head, body ? body : "");
    }
    free(body);
    return out;
}

void edc_recovery_plan_free(struct edc_recovery_plan *plan)
{
    if (!plan)
        return;
    free(plan->real_home);
    free(plan->real_db);
    free(plan->scratch_home);
    free(plan->evidence_dir);
    free(plan->reason);
    memset(plan, 0, sizeof(*plan));
}

bool edc_recovery_confirm(edc_recovery_kind kind, const char *reason)
{
    const char *what =
        kind == EDC_RECOVERY_DB ? "session database" :
        kind == EDC_RECOVERY_CONFIG ? "configuration" :
        kind == EDC_RECOVERY_KEY ? "stored key" : "data";

    fprintf(stderr,
            "\nedgeclaw: detected damaged %s: %s\n"
            "Your original files will be left untouched and worked on only as copies.\n"
            "Enter recovery mode? [y/N] ",
            what, reason ? reason : "(unknown reason)");
    fflush(stderr);

    char line[64] = {0};
    if (!fgets(line, sizeof(line), stdin))
    {
        fprintf(stderr, "\n");
        return false;
    }
    /* Trim leading whitespace. */
    const char *p = line;
    while (*p == ' ' || *p == '\t')
        p++;
    bool yes = (*p == 'y' || *p == 'Y');
    return yes;
}
