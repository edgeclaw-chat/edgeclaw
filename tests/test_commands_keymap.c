/* test_commands_keymap: the /keymap command family end-to-end.
 *
 * Drives real command lines through edc_commands_handler (same harness as the session command
 * tests) and asserts the reply the user sees. The store CRUD itself is covered by
 * test_keybindings; here we check the command surface: list shows bindings, set/unset/reset
 * work and validate their inputs, and an unknown action is refused.
 */

#include "edc_channel_actor.h"
#include "edc_commands.h"
#include "edc_compat.h"
#include "edc_config.h"
#include "edc_scheduler.h"
#include "edc_session.h"
#include "edc_session_manager.h"
#include "edc_state_store.h"
#include "log.h"
#include "sds.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "test_fs_util.h"
#include "test_ws.h"

volatile sig_atomic_t _run_loop = 1;

static int g_passed = 0, g_failed = 0;
#define CHECK(c, m)                                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(c))                                                                                                      \
        {                                                                                                              \
            printf("    FAIL: %s\n", m);                                                                              \
            g_failed++;                                                                                                \
        }                                                                                                              \
        else                                                                                                           \
            g_passed++;                                                                                                \
    } while (0)
#define HAS(hay, needle) ((hay) != NULL && strstr((hay), (needle)) != NULL)

static uv_mutex_t g_lock;
static uv_cond_t g_cond;
static sds g_all = NULL;
static int g_replies = 0;

static void on_channel_send(void *instance, struct edc_channel_message *msg)
{
    (void)instance;
    if (!msg || !msg->content)
        return;
    uv_mutex_lock(&g_lock);
    if (!g_all)
        g_all = sdsempty();
    g_all = sdscatsds(g_all, msg->content);
    g_all = sdscat(g_all, "\n");
    g_replies++;
    uv_cond_signal(&g_cond);
    uv_mutex_unlock(&g_lock);
}

static bool wait_replies(int want, int timeout_ms)
{
    uv_mutex_lock(&g_lock);
    uint64_t deadline = uv_now(uv_default_loop()) + (uint64_t)timeout_ms;
    while (g_replies < want)
    {
        if (uv_cond_timedwait(&g_cond, &g_lock, 50ULL * 1000000ULL) != 0 && uv_now(uv_default_loop()) >= deadline)
            break;
    }
    const bool ok = g_replies >= want;
    uv_mutex_unlock(&g_lock);
    return ok;
}

static sds all_replies(void)
{
    uv_mutex_lock(&g_lock);
    sds out = g_all ? sdsdup(g_all) : NULL;
    uv_mutex_unlock(&g_lock);
    return out;
}

static void reset_capture(void)
{
    uv_mutex_lock(&g_lock);
    if (g_all)
    {
        sdsfree(g_all);
        g_all = NULL;
    }
    g_replies = 0;
    uv_mutex_unlock(&g_lock);
}

static edc_actor_t *g_chan = NULL;

static sds say(struct edc_config *cfg, struct edc_session_manager *sm, struct edc_scheduler *sched,
               const char *content)
{
    reset_capture();
    struct edc_channel_message *cm =
        edc_channel_message_new(edc_channel_adapter, EDC_CHANNEL_MESSAGE_USER_TYPE, sdsnew(content));
    edc_commands_handler(cfg, sm, sched, (struct edc_reply_to){.channel_actor = g_chan, .type = cm->type}, cm);
    edc_scheduler_schedule(sched);
    if (!wait_replies(1, 5000))
        return NULL;
    return all_replies();
}

int main(void)
{
    edc_test_workspace();
    uv_mutex_init(&g_lock);
    uv_cond_init(&g_cond);

    g_chan = edc_channel_actor_new();
    edc_actor_runner_t *runner = edc_actor_runner_new();
    edc_actor_runner_add(runner, g_chan);
    edc_actor_runner_start(runner);
    edc_channel_adapter_init(g_chan, NULL, on_channel_send);

    char ws[1024];
    test_tmp_template(ws, sizeof(ws), "edc_cmd_keymap");
    if (!mkdtemp(ws))
    {
        perror("mkdtemp");
        return 2;
    }
    struct edc_config *cfg = g_new0(struct edc_config, 1);
    cfg->workspace = sdsnew(ws);
    struct edc_scheduler *sched = edc_scheduler_new(cfg);
    struct edc_session_manager *sm = edc_session_manager_new(cfg);
    if (!sm)
        return 2;
    sched->sessions = sm;

    printf("\n── /keymap list ──\n");
    {
        sds r = say(cfg, sm, sched, "/keymap list");
        CHECK(HAS(r, "## Keymap"), "list shows a markdown header");
        CHECK(HAS(r, "session.next"), "list includes the next-tab action");
        CHECK(HAS(r, "### normal"), "list groups bindings by scope (markdown sections)");
        CHECK(HAS(r, "- `"), "list uses markdown bullets so rows do not collapse into a paragraph");
        sdsfree(r);
        sds r2 = say(cfg, sm, sched, "/keymap list palette");
        CHECK(HAS(r2, "### palette"), "scope filter shows the requested section");
        CHECK(!HAS(r2, "session.next"), "scope filter hides other sections");
        sdsfree(r2);
    }

    printf("\n── /keymap set / unset / reset ──\n");
    {
        sds r = say(cfg, sm, sched, "/keymap set session.next <C-J>");
        CHECK(HAS(r, "session.next") && HAS(r, "<C-J>"), "set reports the new binding");
        sdsfree(r);
    }
    {
        sds r = say(cfg, sm, sched, "/keymap set no-such-action <C-K>");
        CHECK(HAS(r, "unknown action"), "unknown action is refused");
        sdsfree(r);
    }
    {
        sds r = say(cfg, sm, sched, "/keymap set session.next C-J");
        CHECK(HAS(r, "bracketed"), "a chord without brackets is refused");
        sdsfree(r);
    }
    {
        sds r = say(cfg, sm, sched, "/keymap unset session.next");
        CHECK(HAS(r, "restored to default"), "unset restores the default");
        sdsfree(r);
    }
    {
        sds r = say(cfg, sm, sched, "/keymap reset");
        CHECK(HAS(r, "restored all defaults"), "reset restores everything");
        sdsfree(r);
    }
    {
        sds r = say(cfg, sm, sched, "/keymap bogus");
        CHECK(HAS(r, "Unknown"), "unknown subcommand is reported");
        sdsfree(r);
    }

    printf("\n── /keymap argument/scope error branches ──\n");
    {
        sds r = say(cfg, sm, sched, "/keymap list bogus");
        CHECK(HAS(r, "scope must be"), "invalid list scope is refused");
        sdsfree(r);
    }
    {
        sds r = say(cfg, sm, sched, "/keymap set");
        CHECK(HAS(r, "Usage"), "set without args is a usage error");
        sdsfree(r);
    }
    {
        sds r = say(cfg, sm, sched, "/keymap set session.next <C-K> bogus");
        CHECK(HAS(r, "scope must be"), "invalid set scope is refused");
        sdsfree(r);
    }
    {
        sds r = say(cfg, sm, sched, "/keymap unset");
        CHECK(HAS(r, "Usage"), "unset without an action is a usage error");
        sdsfree(r);
    }

    printf("\n── /session tab subcommands: argument and not-found branches ──\n");
    {
        sds r = say(cfg, sm, sched, "/session switch");
        CHECK(HAS(r, "Usage"), "switch without a name is a usage error");
        sdsfree(r);
    }
    {
        sds r = say(cfg, sm, sched, "/session open");
        CHECK(HAS(r, "Usage"), "open without a name is a usage error");
        sdsfree(r);
    }
    {
        sds r = say(cfg, sm, sched, "/session close a b");
        CHECK(HAS(r, "Usage"), "close with two args is a usage error");
        sdsfree(r);
    }
    {
        sds r = say(cfg, sm, sched, "/session switch no-such-session");
        CHECK(HAS(r, "not found") || HAS(r, "Not found"), "switch to unknown session is refused");
        sdsfree(r);
    }
    {
        sds r = say(cfg, sm, sched, "/session open no-such-session");
        CHECK(HAS(r, "not found") || HAS(r, "Not found"), "open of unknown session is refused");
        sdsfree(r);
    }
    {
        sds r = say(cfg, sm, sched, "/session close");
        CHECK(HAS(r, "cannot close the last tab") || HAS(r, "Session tab closed") || HAS(r, "not found"),
              "close of the current session responds");
        sdsfree(r);
    }

    printf("\n%d passed, %d failed\n", g_passed, g_failed);
    edc_actor_runner_free(runner);
    edc_session_manager_free(sm);
    edc_scheduler_free(sched);
    edc_config_free(cfg);
    char cmd[512];
    snprintf(cmd, sizeof cmd, "rm -rf %s", ws);
    (void)system(cmd);
    uv_mutex_destroy(&g_lock);
    uv_cond_destroy(&g_cond);
    return g_failed ? 1 : 0;
}
