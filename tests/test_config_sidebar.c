/* The task sidebar layout: defaults and its round-trip through config.json.
 *
 * Mirrors test_config_shell_syntax. edc_init_env creates config.json; the setters
 * mutate it; edc_config_load reads it back the way a restart does. */

#include "edc_config.h"
#include "edc_init_env.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "test_fs_util.h"

static int passed = 0;
static int failed = 0;

#define T_CHECK(cond, msg)                                                                                             \
    do                                                                                                                 \
    {                                                                                                                  \
        if (cond)                                                                                                      \
            passed++;                                                                                                  \
        else                                                                                                           \
        {                                                                                                              \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);                                              \
            failed++;                                                                                                  \
        }                                                                                                              \
    } while (0)

int main(void)
{
#ifdef _WIN32
    _putenv_s("EDGECLAW_MASTER_KEY", "0123456789abcdef0123456789abcdef");
#else
    setenv("EDGECLAW_MASTER_KEY", "0123456789abcdef0123456789abcdef", 1);
#endif

    char home[1024];
    test_tmp_template(home, sizeof(home), "edc_sidebar");
    if (!mkdtemp(home))
    {
        fprintf(stderr, "mkdtemp failed\n");
        return 1;
    }

    T_CHECK(edc_init_env(home, true), "edc_init_env creates config.json");

    /* A fresh config keeps the historic layout: visible on the right. The key is
     * not materialized, so this also proves the absent-key default. */
    struct edc_config *cfg = edc_config_load(home);
    T_CHECK(cfg != NULL, "config loads");
    T_CHECK(cfg && cfg->sidebar_visible, "fresh config => sidebar visible (default)");
    T_CHECK(cfg && !cfg->sidebar_on_left, "fresh config => sidebar on right (default)");
    edc_config_free(cfg);

    /* Hide it: persists AND updates the live config; bumps rev. */
    cfg = edc_config_load(home);
    T_CHECK(cfg && edc_config_set_sidebar_visible(cfg, false), "set_sidebar_visible(false) succeeds");
    T_CHECK(cfg && !cfg->sidebar_visible, "live config updated to hidden");
    T_CHECK(cfg && cfg->sidebar_rev == 1, "visible write bumped rev");
    T_CHECK(cfg && cfg->llm_api_conf.api_url && cfg->llm_api_conf.api_url[0] != '\0',
            "other keys survive the edit");
    edc_config_free(cfg);

    cfg = edc_config_load(home);
    T_CHECK(cfg && !cfg->sidebar_visible, "reload => still hidden");
    edc_config_free(cfg);

    /* Move it left: persists the side, keeps visible:false (sibling key preserved). */
    cfg = edc_config_load(home);
    T_CHECK(cfg && edc_config_set_sidebar_side(cfg, true), "set_sidebar_side(left) succeeds");
    T_CHECK(cfg && cfg->sidebar_on_left, "live config updated to left");
    T_CHECK(cfg && cfg->sidebar_rev == 1, "rev starts fresh on reload, bumped once");
    edc_config_free(cfg);

    cfg = edc_config_load(home);
    T_CHECK(cfg && cfg->sidebar_on_left, "reload => still on left");
    T_CHECK(cfg && !cfg->sidebar_visible, "reload => still hidden (sibling key kept)");
    edc_config_free(cfg);

    /* Restore both. */
    cfg = edc_config_load(home);
    T_CHECK(cfg && edc_config_set_sidebar_visible(cfg, true), "set_sidebar_visible(true) succeeds");
    T_CHECK(cfg && edc_config_set_sidebar_side(cfg, false), "set_sidebar_side(right) succeeds");
    T_CHECK(cfg && cfg->sidebar_rev == 2, "two writes bumped rev twice");
    edc_config_free(cfg);

    cfg = edc_config_load(home);
    T_CHECK(cfg && cfg->sidebar_visible && !cfg->sidebar_on_left, "reload => back to visible/right");
    edc_config_free(cfg);

    printf("%d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
