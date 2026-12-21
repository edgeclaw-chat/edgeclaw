/* test_log_debug: the --debug log switch.
 *
 * --debug raises the file callback to DEBUG so the LLM actor dumps full request/response bodies.
 * The switch is a plain module-level flag read both at log init (to pick the callback level) and
 * by the actor (to gate the body dumps). This pins the flag's state machine: default off, set,
 * reset, and idempotent repeated sets -- so a stray --debug can never be left on accidentally. */

#include "edc_compat.h"
#include "edc_log.h"
#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int g_failed = 0;
#define CHECK(cond, msg)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(cond))                                                                                                   \
        {                                                                                                              \
            printf("  FAIL: %s (line %d)\n", (msg), __LINE__);                                                         \
            g_failed++;                                                                                                \
        }                                                                                                              \
    } while (0)

int main(void)
{
    printf("\n── debug log switch ──\n");

    /* Fresh process: the switch starts off, so body dumps are never on by default. */
    CHECK(!edc_log_debug_enabled(), "debug is off by default");

    edc_log_set_debug(true);
    CHECK(edc_log_debug_enabled(), "set(true) turns debug on");
    edc_log_set_debug(true);
    CHECK(edc_log_debug_enabled(), "repeated set(true) stays on (idempotent)");

    edc_log_set_debug(false);
    CHECK(!edc_log_debug_enabled(), "set(false) turns debug back off");
    edc_log_set_debug(false);
    CHECK(!edc_log_debug_enabled(), "repeated set(false) stays off (idempotent)");

    /* End-to-end: with --debug set before init, the file callback is registered at DEBUG level,
     * so a log_debug() marker actually reaches the log file. (One init per process: log.c has no
     * callback-removal API, so we cannot flip debug off and re-init in the same process.) */
    char tmpl[] = "/tmp/edc-log-debug-XXXXXX";
    char *home = mkdtemp(tmpl);
    CHECK(home != NULL, "made a disposable home");
    if (home)
    {
        setenv("EDGECLAW_HOME", home, 1);
        char path[1024];
        char date[32];
        time_t now = time(NULL);
        struct tm tm_now;
        edc_localtime_r(&now, &tm_now);
        strftime(date, sizeof(date), "%Y-%m-%d", &tm_now);
        snprintf(path, sizeof(path), "%s/log/edgeclaw-%s.log", home, date);

        edc_log_set_debug(true);
        edc_log_init();
        const char *marker = "LLM request body: DEBUG-MARKER-7f3a";
        log_debug("%s", marker);
        edc_log_close();

        FILE *fp = fopen(path, "r");
        CHECK(fp != NULL, "log file was created");
        if (fp)
        {
            char line[2048];
            bool found = false;
            while (fgets(line, sizeof(line), fp))
                if (strstr(line, marker) != NULL)
                {
                    found = true;
                    break;
                }
            fclose(fp);
            CHECK(found, "log_debug marker landed in the file with --debug on");
        }
        unsetenv("EDGECLAW_HOME");
        /* Best-effort cleanup of the disposable log dir. */
        char rmcmd[1200];
        snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", home);
        system(rmcmd);
    }

    printf("\nlog debug switch: %s\n", g_failed == 0 ? "PASS" : "FAIL");
    return g_failed == 0 ? 0 : 1;
}
