#include "edc_log.h"
#include "edc_compat.h"
#include "edc_config.h"
#include "edc_file_utils.h"
#include "edc_state_probe.h"
#include "log.h"
#include "sds.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <uv.h>

static FILE *g_log_file = NULL;
static char g_current_date[32] = {0};
static char g_log_path[1024] = {0};
static uv_mutex_t g_log_mutex;
static bool g_debug_enabled = false;

static void edc_log_file_callback(log_Event *ev)
{
    uv_mutex_lock(&g_log_mutex);
    FILE *fp = g_log_file;
    if (fp)
    {
        char buf[64];
        buf[strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", ev->time)] = '\0';
        fprintf(fp, "%s %-5s %s:%d: ", buf, log_level_string(ev->level), ev->file, ev->line);
        vfprintf(fp, ev->fmt, ev->ap);
        fprintf(fp, "\n");
        fflush(fp);
    }
    uv_mutex_unlock(&g_log_mutex);
}

static void edc_log_rotate(void)
{
    time_t now = time(NULL);
    struct tm tm_now = {0};
    edc_localtime_r(&now, &tm_now);
    char new_date[32] = {0};
    strftime(new_date, sizeof(new_date), "%Y-%m-%d", &tm_now);

    if (strcmp(new_date, g_current_date) == 0)
        return;

    strncpy(g_current_date, new_date, sizeof(g_current_date) - 1);
    g_current_date[sizeof(g_current_date) - 1] = '\0';

    sds edc_home = edc_config_resolve_bc_home();
    sds log_dir = edc_path_join(edc_home, "log", NULL);
    sdsfree(edc_home);
    edc_dir_create_with_parents(log_dir, 0755, NULL);

    sds filename = sdscatprintf(sdsempty(), "%s%cedgeclaw-%s.log", log_dir, PATH_SEP, new_date);

    uv_mutex_lock(&g_log_mutex);
    FILE *new_file = fopen(filename, "a");
    if (new_file)
    {
        setvbuf(new_file, NULL, _IOLBF, 0);
        snprintf(g_log_path, sizeof(g_log_path), "%s", filename);
        FILE *old = g_log_file;
        g_log_file = new_file;
        if (old)
            fclose(old);
    }
    uv_mutex_unlock(&g_log_mutex);

    sdsfree(filename);
    sdsfree(log_dir);
}

void edc_log_set_debug(bool enable)
{
    g_debug_enabled = enable;
}

bool edc_log_debug_enabled(void)
{
    return g_debug_enabled;
}

void edc_log_init(void)
{
    uv_mutex_init(&g_log_mutex);
    log_set_quiet(true);
#ifdef EDGECLAW_DEBUG
    int level = LOG_TRACE;
#else
    int level = LOG_INFO;
#endif
    /* --debug raises the file callback to DEBUG so verbose dumps reach the log. The callback
     * filters on the level it was registered with, so this must be decided at init time. */
    if (g_debug_enabled && level > LOG_DEBUG)
        level = LOG_DEBUG;
    log_set_level(level);
    edc_log_rotate();
    log_add_callback(edc_log_file_callback, NULL, level);
}

const char *edc_log_path(void)
{
    return g_log_path;
}

void edc_log_close(void)
{
    edc_state_probe_summary();

    uv_mutex_lock(&g_log_mutex);
    if (g_log_file)
    {
        fclose(g_log_file);
        g_log_file = NULL;
    }
    uv_mutex_unlock(&g_log_mutex);
}
