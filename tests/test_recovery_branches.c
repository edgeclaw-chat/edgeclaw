/* test_recovery_branches: cover the alternate sides of branches in the recovery planner
 * (NULL outputs, EOF on the y/N prompt, every confirm kind, null plan fields) that the
 * happy-path tests do not reach. These are the lines Codecov counts as partials. */

#include "edc_recovery.h"
#include "edc_compat.h"
#include "edc_file_utils.h"
#include "test_fs_util.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failed = 0;
static int g_passed = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { fprintf(stderr, "    FAIL: %s\n", msg); g_failed++; } \
    else { printf("    ok: %s\n", msg); g_passed++; } \
} while (0)

static char g_home[512];

static void write_file(const char *path, const char *content)
{
    FILE *f = fopen(path, "wb");
    if (f) { fputs(content, f); fclose(f); }
}

/* Feed confirm() a controlled stdin via freopen (portable; stdin is not assignable on MSVC). */
static bool feed(const char *input, edc_recovery_kind kind, const char *reason)
{
    char path[700];
    snprintf(path, sizeof(path), "%s/in.txt", g_home);
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    fputs(input, f);
    fclose(f);
    if (!freopen(path, "r", stdin)) return false;
    return edc_recovery_confirm(kind, reason);
}

static void test_confirm_branches(void)
{
    printf("\n-- confirm: EOF, every kind, NULL reason, whitespace --\n");
    /* EOF (empty file) -> false; covers the !fgets branch. */
    CHECK(!feed("", EDC_RECOVERY_DB, "r"), "EOF -> no");
    /* NULL reason -> the '(unknown reason)' fallback. */
    CHECK(!feed("n\n", EDC_RECOVERY_DB, NULL), "n with NULL reason -> no");
    /* Each kind's 'what' label (DB/CONFIG/KEY/other). */
    CHECK(feed("y\n", EDC_RECOVERY_CONFIG, "r"), "y for CONFIG -> yes");
    CHECK(feed("y\n", EDC_RECOVERY_KEY, "r"), "y for KEY -> yes");
    CHECK(feed("y\n", EDC_RECOVERY_NONE, "r"), "y for NONE -> yes");
    /* Mixed-case and leading tabs. */
    CHECK(feed("Yes\n", EDC_RECOVERY_DB, "r"), "Yes -> yes");
    CHECK(feed("\tY\n", EDC_RECOVERY_DB, "r"), "tab + Y -> yes");
    CHECK(!feed(" x\n", EDC_RECOVERY_DB, "r"), "leading x -> no");
}

static void test_null_out_params(void)
{
    printf("\n-- null out-params across the API --\n");
    /* Every null-app-home / null-out combo, covering set_reason's early return and the
     * `if (out_reason)` guards on both sides. */
    edc_recovery_detect(NULL, NULL);
    edc_recovery_detect("", NULL);
    char *r = NULL;
    edc_recovery_detect(NULL, &r);
    free(r);
    r = NULL;
    edc_recovery_classify_config(NULL, NULL);
    edc_recovery_classify_config(NULL, &r);
    free(r);
    /* detect with NULL out_reason on a damaged DB -> still classifies. */
    char ws[600], db[640];
    snprintf(ws, sizeof(ws), "%s/workspace", g_home);
    snprintf(db, sizeof(db), "%s%cedgeclaw.db", ws,
#ifdef _WIN32
             '\\'
#else
             '/'
#endif
    );
    test_mkdir_p(ws);
    FILE *f = fopen(db, "wb");
    if (f) { unsigned char z[4096] = {0}; fwrite(z, 1, sizeof(z), f); fclose(f); }
    CHECK(edc_recovery_detect(g_home, NULL) == EDC_RECOVERY_DB,
          "detect with NULL out_reason still finds DB damage");

    /* classify_config with NULL out_reason on broken JSON. */
    char cfg[600];
    snprintf(cfg, sizeof(cfg), "%s/config.json", g_home);
    write_file(cfg, "{not json");
    CHECK(edc_recovery_classify_config(g_home, NULL) == EDC_RECOVERY_CONFIG,
          "classify with NULL out_reason still finds CONFIG damage");

    /* prepare with NULL app_home / NULL plan exercises the early guards. */
    struct edc_recovery_plan tmp;
    CHECK(!edc_recovery_prepare(NULL, EDC_RECOVERY_DB, "r", &tmp, NULL),
          "prepare(NULL home) -> false");

    /* prepare with NULL reason -> empty string in plan; NULL out_error. */
    struct edc_recovery_plan plan;
    CHECK(edc_recovery_prepare(g_home, EDC_RECOVERY_DB, NULL, &plan, NULL),
          "prepare with NULL reason and NULL out_error succeeds");
    CHECK(plan.reason && plan.reason[0] == '\0', "NULL reason becomes empty string");
    edc_recovery_plan_free(&plan);
}

static void test_guidance_all_null_fields(void)
{
    printf("\n-- guidance with all-null optional fields --\n");
    struct edc_recovery_plan plan;
    memset(&plan, 0, sizeof(plan));

    plan.kind = EDC_RECOVERY_DB;
    char *g = edc_recovery_guidance(&plan);
    CHECK(g && strstr(g, "(database damaged)") != NULL, "null reason -> fallback text");
    CHECK(g && strstr(g, "(unknown)") != NULL, "null evidence/real_db -> fallback text");
    free(g);

    plan.kind = EDC_RECOVERY_CONFIG;
    g = edc_recovery_guidance(&plan);
    CHECK(g && strstr(g, "(configuration damaged)") != NULL, "config null reason -> fallback");
    CHECK(g && strstr(g, "(your real home)") != NULL, "config null home -> fallback");
    free(g);

    plan.kind = EDC_RECOVERY_KEY;
    g = edc_recovery_guidance(&plan);
    CHECK(g && strstr(g, "setup wizard") != NULL, "KEY kind uses the config guidance branch");
    free(g);
}

int main(void)
{
    const char *base = getenv("TEST_TMPDIR");
    if (!base || !*base) base = getenv("TMPDIR");
    snprintf(g_home, sizeof(g_home), "%s/edc_test_recovery_branches_%" PRId64,
             (base && *base) ? base : "/tmp", (int64_t)getpid());
    test_rm_rf(g_home);
    test_mkdir_p(g_home);

    test_confirm_branches();
    test_null_out_params();
    test_guidance_all_null_fields();

    test_rm_rf(g_home);
    printf("\n=== %d passed, %d failed ===\n", g_passed, g_failed);
    return g_failed > 0 ? 1 : 0;
}
