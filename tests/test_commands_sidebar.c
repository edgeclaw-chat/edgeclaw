/* tests/test_commands_sidebar.c -- /sidebar on|off|toggle|left|right|status.
 *
 * Drives the real command entry point (edc_commands_handler) through a minimal
 * scheduler, the way test_commands_theme does. Assertions cover both the in-memory
 * config fields and the persisted config.json (the TUI hot-applies from the former;
 * a restart reads the latter).
 */

#include "edc_actor.h"
#include "test_ws.h"
#include "edc_channel_actor.h"
#include "edc_commands.h"
#include "edc_config.h"
#include "edc_file_utils.h"
#include "edc_scheduler.h"
#include "edc_session.h"
#include "edc_session_manager.h"
#include "edc_turn.h"

#include <cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

volatile int _run_loop = 1; /* the symbol edc_commands pulls in */

static int passed = 0, failed = 0;
#define TEST(n) do { printf("  -- %s\n", n); } while (0)
#define CHECK(c, m) do { if (c) { printf("    ok: %s\n", m); passed++; } \
    else { printf("    FAIL: %s\n", m); failed++; } } while (0)

static void install_resolver(struct edc_scheduler *sched, struct edc_session *sess)
{
    sched->ctx = sess;
    struct edc_session_manager *sm = g_new0(struct edc_session_manager, 1);
    sm->sessions = g_new0(struct edc_session *, 1);
    sm->sessions[0] = sess;
    sm->session_count = sess ? 1 : 0;
    sm->active_index = 0;
    sched->sessions = sm; /* not freed: lives as long as the test */
}

static void drive_command(struct edc_config *cfg, struct edc_session_manager *sm,
                          struct edc_scheduler *sched, const char *content)
{
    struct edc_channel_message *cm =
        edc_channel_message_new(edc_channel_adapter, (edc_channel_message_type)EDC_CHANNEL_MESSAGE_USER_TYPE,
                                sdsnew(content));
    edc_commands_handler(cfg, sm, sched, (struct edc_reply_to){.type = cm->type}, cm);
    edc_scheduler_schedule(sched);
}

/* Read the two sidebar keys back out of config.json. -1 when absent. */
static void read_sidebar(const char *home, int *visible, char *side, size_t side_cap)
{
    *visible = -1;
    side[0] = '\0';
    char path[4200];
    snprintf(path, sizeof(path), "%s/config.json", home);
    EdcError *err = NULL;
    sds content = edc_file_read(path, &err);
    if (!content)
    {
        if (err) edc_error_free(err);
        return;
    }
    cJSON *conf = cJSON_Parse(content);
    sdsfree(content);
    if (!conf) return;
    cJSON *sb = cJSON_GetObjectItem(conf, "sidebar");
    if (sb && cJSON_IsObject(sb))
    {
        cJSON *v = cJSON_GetObjectItem(sb, "visible");
        if (v && cJSON_IsBool(v)) *visible = cJSON_IsTrue(v) ? 1 : 0;
        cJSON *s = cJSON_GetObjectItem(sb, "side");
        if (s && cJSON_IsString(s))
        {
            strncpy(side, cJSON_GetStringValue(s), side_cap - 1);
            side[side_cap - 1] = '\0';
        }
    }
    cJSON_Delete(conf);
}

int main(void)
{
    const char *ws = edc_test_workspace();
    (void)ws;

    char home[4096];
    const char *base = getenv("TEST_TMPDIR");
    if (!base || !*base) base = ".";
    if (snprintf(home, sizeof(home), "%s/edc_cmd_sidebar_home", base) >= (int)sizeof(home)) return 1;
    edc_dir_create_with_parents(home, 0700, NULL);

    char cfgpath[4200];
    snprintf(cfgpath, sizeof(cfgpath), "%s/config.json", home);
    {
        FILE *f = fopen(cfgpath, "wb");
        if (f) { fwrite("{}", 1, 2, f); fclose(f); }
    }

    struct edc_config *cfg = g_new0(struct edc_config, 1);
    cfg->edc_home = sdsnew(home);
    cfg->workspace = sdsnew(ws);
    cfg->shell_syntax = true;
    cfg->sidebar_visible = true;   /* loader default */
    cfg->sidebar_on_left = false;  /* loader default */
    struct edc_session_manager *sm = edc_session_manager_new(cfg);
    struct edc_session *sess = edc_session_manager_get_active(sm);
    if (!sess) return 1;
    struct edc_scheduler *sched = edc_scheduler_new(cfg);
    install_resolver(sched, sess);

    int vis = -1;
    char side[32];

    TEST("bare /sidebar and /sidebar status do not change state");
    drive_command(cfg, sm, sched, "/sidebar");
    drive_command(cfg, sm, sched, "/sidebar status");
    CHECK(cfg->sidebar_visible && !cfg->sidebar_on_left && cfg->sidebar_rev == 0,
          "listing leaves defaults and no rev bump");

    TEST("/sidebar off hides the sidebar, persists visible:false, bumps rev");
    drive_command(cfg, sm, sched, "/sidebar off");
    CHECK(!cfg->sidebar_visible && cfg->sidebar_rev == 1, "off hides + bumps rev once");
    read_sidebar(home, &vis, side, sizeof(side));
    CHECK(vis == 0, "config.json records visible:false");

    TEST("/sidebar on restores it and persists visible:true");
    drive_command(cfg, sm, sched, "/sidebar on");
    CHECK(cfg->sidebar_visible && cfg->sidebar_rev == 2, "on shows + bumps rev");
    read_sidebar(home, &vis, side, sizeof(side));
    CHECK(vis == 1, "config.json records visible:true");

    TEST("/sidebar toggle flips each time");
    drive_command(cfg, sm, sched, "/sidebar toggle");
    CHECK(!cfg->sidebar_visible, "first toggle hides");
    drive_command(cfg, sm, sched, "/sidebar toggle");
    CHECK(cfg->sidebar_visible, "second toggle shows");

    TEST("/sidebar left/right moves the pane and persists side");
    drive_command(cfg, sm, sched, "/sidebar left");
    CHECK(cfg->sidebar_on_left, "left sets on_left");
    read_sidebar(home, &vis, side, sizeof(side));
    CHECK(strcmp(side, "left") == 0, "config.json records side:left");
    CHECK(vis == 1, "moving sides preserved visible:true (sibling key kept)");
    drive_command(cfg, sm, sched, "/sidebar right");
    CHECK(!cfg->sidebar_on_left, "right clears on_left");
    read_sidebar(home, &vis, side, sizeof(side));
    CHECK(strcmp(side, "right") == 0, "config.json records side:right");

    TEST("unknown subcommands change nothing");
    int rev = cfg->sidebar_rev;
    drive_command(cfg, sm, sched, "/sidebar frobnicate");
    drive_command(cfg, sm, sched, "/sidebar up");
    CHECK(cfg->sidebar_rev == rev, "invalid subcommands are no-ops");

    printf("test_commands_sidebar: %d passed, %d failed\n", passed, failed);
    edc_test_store_down(NULL);
    return failed ? 1 : 0;
}
