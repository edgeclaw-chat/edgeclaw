#ifndef EDC_RECOVERY_H
#define EDC_RECOVERY_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* What failed at startup, and therefore what kind of recovery session to open.
 * None  -> nothing is damaged; start normally.
 * DB    -> edgeclaw.db is missing its header / fails quick_check.
 * Config-> config.json is missing/unreadable or not valid JSON.
 * Key   -> config.json is readable but its stored API key cannot be decrypted. */
typedef enum
{
    EDC_RECOVERY_NONE = 0,
    EDC_RECOVERY_DB,
    EDC_RECOVERY_CONFIG,
    EDC_RECOVERY_KEY
} edc_recovery_kind;

/* A fully prepared recovery plan. All paths are freshly allocated strings owned by the
 * plan; free with edc_recovery_plan_free(). */
struct edc_recovery_plan
{
    edc_recovery_kind kind;

    /* The authoritative app home the normal launch would have used, e.g. ~/.edgeclaw. */
    char *real_home;
    /* The DB inside the real home's workspace, e.g. ~/.edgeclaw/workspace/edgeclaw.db. */
    char *real_db;

    /* The scratch app home to launch the recovery session under (set EDGECLAW_HOME to this).
     * Laid out as <real_home>/.recovery/<timestamp>/home. */
    char *scratch_home;
    /* Where an untouched, byte-for-byte copy of the damaged DB is kept for the agent to
     * salvage from. <scratch_parent>/evidence/. The real DB is never written. */
    char *evidence_dir;

    /* Human-readable reason for the failure, for the y/N prompt and the guidance text. */
    char *reason;
};

/* Detect whether any recoverable damage is present. Pure/read-only: it only stats and opens
 * files, never writes. out_reason (if given) receives a short human-readable reason.
 *
 * Detection order is DB -> CONFIG -> KEY. A healthy install yields EDC_RECOVERY_NONE. */
/* Resolve the app home as a plain malloc'd C string (the normal resolver's sds value, copied).
 * Lets C++ launchers obtain the home without including the C-only sds.h. Caller frees(). */
char *edc_recovery_app_home(void);

edc_recovery_kind edc_recovery_detect(const char *app_home, char **out_reason);

/* Classify a config/key failure AFTER the normal startup attempt has returned NULL (so the
 * secret module's state is authoritative). Reads config.json's bytes only; no KDF. Returns
 * EDC_RECOVERY_NONE when config.json is fine, meaning the failure had another cause. */
edc_recovery_kind edc_recovery_classify_config(const char *app_home, char **out_reason);

/* Classify a FAILED startup the way the launcher actually needs to: unlike
 * edc_recovery_classify_config (which only reads config.json bytes and cannot tell why startup
 * failed), this also probes the session DB. A locked DB (a second running instance) or a
 * damaged DB is NOT a config/key problem, so it returns EDC_RECOVERY_NONE with a reason that
 * names the real cause -- otherwise a perfectly good encrypted config would be misreported as
 * "the stored API key could not be decrypted" and the user sent into a needless recovery
 * wizard. Use this from the launcher after a construction failure; keep classify_config for
 * byte-level config/key tests. */
edc_recovery_kind edc_recovery_classify_startup_failure(const char *app_home, char **out_reason);

/* Build the scratch tree for a detected failure and fill plan. Copies the damaged DB and any
 * siblings (-wal/-shm and versioned backups) into plan.evidence_dir as READ-ONLY evidence; the
 * real files are never modified. Creates a fresh scratch home; for CONFIG/KEY failures the
 * scratch home gets a default, onboarded=false config so the setup wizard opens.
 *
 * Returns false (with plan left empty) if scratch could not be prepared. */
bool edc_recovery_prepare(const char *app_home, edc_recovery_kind kind,
                          const char *reason, struct edc_recovery_plan *plan, char **out_error);

/* A guidance message suitable for injecting as the first user turn of the recovery session.
 * Caller owns the returned string (free()). */
char *edc_recovery_guidance(const struct edc_recovery_plan *plan);

void edc_recovery_plan_free(struct edc_recovery_plan *plan);

/* Print the y/N prompt on stderr and read one line from stdin. Returns true only when the user
 * answers y/yes (case-insensitive). Used by the launcher before entering recovery mode. */
bool edc_recovery_confirm(edc_recovery_kind kind, const char *reason);

#ifdef __cplusplus
}
#endif

#endif /* EDC_RECOVERY_H */
