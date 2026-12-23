/* group_title_reminder: default OFF, explicit true round-trips through config.json. */

#include "edc_config.h"
#include "edc_init_env.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "test_fs_util.h"

static int passed = 0, failed = 0;
#define T_CHECK(cond, msg) do { \
    if (cond) passed++; \
    else { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); failed++; } \
} while (0)

int main(void)
{
#ifdef _WIN32
    _putenv_s("EDGECLAW_MASTER_KEY", "0123456789abcdef0123456789abcdef");
#else
    setenv("EDGECLAW_MASTER_KEY", "0123456789abcdef0123456789abcdef", 1);
#endif

    char home[1024];
    test_tmp_template(home, sizeof(home), "edc_title_remind");
    if (!mkdtemp(home))
    {
        fprintf(stderr, "mkdtemp failed\n");
        return 1;
    }
    T_CHECK(edc_init_env(home, true), "edc_init_env creates config.json");

    struct edc_config *cfg = edc_config_load(home);
    T_CHECK(cfg != NULL, "config loads");
    T_CHECK(cfg && !cfg->group_title_reminder, "group_title_reminder defaults to false");

    char conf_path[sizeof(home) + 16];
    snprintf(conf_path, sizeof(conf_path), "%s/config.json", home);
    /* Insert the key into the generated config, preserving every other required key. */
    {
        char buf[16384];
        FILE *f = fopen(conf_path, "r");
        size_t n = f ? fread(buf, 1, sizeof(buf) - 64, f) : 0;
        if (f) fclose(f);
        if (n > 2 && buf[n - 1] == '}')
        {
            while (n > 0 && (buf[n - 1] == ' ' || buf[n - 1] == '\n')) n--;
            if (n > 0 && buf[n - 1] == '}')
            {
                n--;
                while (n > 0 && (buf[n - 1] == ' ' || buf[n - 1] == '\n')) n--;
                if (n > 0 && buf[n - 1] == ',') n--;
                memcpy(buf + n, ", \"group_title_reminder\": true}\n", 33);
                n += 32;
                buf[n] = '\0';
                f = fopen(conf_path, "w");
                if (f) { fwrite(buf, 1, n, f); fclose(f); }
            }
        }
    }
    cfg = edc_config_load(home);
    T_CHECK(cfg && cfg->group_title_reminder, "explicit true is read back");
    edc_config_free(cfg);

    char cmd[sizeof(conf_path) + 64];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", home);
    test_sh(cmd);
    printf("test_config_group_title_reminder: %d passed, %d failed\n", passed, failed);
    return failed == 0 ? 0 : 1;
}
