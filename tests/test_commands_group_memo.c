/* `/group memo [id]`: show a group's folded memory (the L1 summary a fold left behind).
 *
 * Group memory is DB-only now (m181 / b861632): the in-memory group holds only a token
 * count, and the text lives in groups.memory, read back through
 * edc_state_store_group_memory_load(). This file pins:
 *   ① 空态: never-folded group says so (and does not pretend a text block is memory);
 *   ② 有内容: by id the stored summary text is shown verbatim, with timestamps, and the
 *      command is READ-ONLY (it never writes the memory back);
 *   ③ 无 id = 前台组; 坏 id / 未知子命令 get a clear reply, never a crash;
 *   ④ the command is documented in the completion palette / help table.
 *
 * The reply-capture harness is copied from test_commands_report.c: a real channel actor on
 * a real actor runner, with the adapter observer installed, so the text asserted on is what
 * actually goes to the channel -- not a stubbed formatter call. */
#include "edc_channel_actor.h"
#include "test_ws.h"
#include "edc_commands.h"
#include "edc_compat.h"
#include "edc_config.h"
#include "edc_scheduler.h"
#include "edc_session.h"
#include "edc_session_manager.h"
#include "edc_state_store.h"
#include "edc_task.h"
#include "edc_task_group.h"
#include "log.h"
#include "sds.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

volatile int _run_loop = 1;

static int passed = 0, failed = 0;
#define TEST(n)                                                                                                        \
    do                                                                                                                 \
    {                                                                                                                  \
        printf("  TEST: %-58s ", n);                                                                                   \
    } while (0)
#define CHECK(c, m)                                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(c))                                                                                                      \
        {                                                                                                              \
            printf("FAIL: %s\n", m);                                                                                   \
            failed++;                                                                                                  \
        }                                                                                                              \
        else                                                                                                           \
        {                                                                                                              \
            printf("PASS\n");                                                                                          \
            passed++;                                                                                                  \
        }                                                                                                              \
    } while (0)
#define HAS(hay, needle) ((hay) != NULL && strstr((hay), (needle)) != NULL)

/* ── reply capture ───────────────────────────────────────────────────────── */
static uv_mutex_t g_lock;
static uv_cond_t g_cond;
static sds g_last = NULL;
static int g_replies = 0;

static void on_channel_send(void *instance, struct edc_channel_message *msg)
{
    (void)instance;
    if (!msg || !msg->content)
        return;
    uv_mutex_lock(&g_lock);
    if (g_last)
        sdsfree(g_last);
    g_last = sdsdup(msg->content);
    g_replies++;
    uv_cond_signal(&g_cond);
    uv_mutex_unlock(&g_lock);
}

static void reset_capture(void)
{
    uv_mutex_lock(&g_lock);
    if (g_last)
    {
        sdsfree(g_last);
        g_last = NULL;
    }
    g_replies = 0;
    uv_mutex_unlock(&g_lock);
}

static bool wait_replies(int want)
{
    bool ok = false;
    uv_mutex_lock(&g_lock);
    while (g_replies < want)
    {
        if (uv_cond_timedwait(&g_cond, &g_lock, 5000000000ULL) != 0)
            break;
    }
    ok = g_replies >= want;
    uv_mutex_unlock(&g_lock);
    return ok;
}

static sds last_reply(void)
{
    sds out = NULL;
    uv_mutex_lock(&g_lock);
    if (g_last)
        out = sdsdup(g_last);
    uv_mutex_unlock(&g_lock);
    return out;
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
    if (!wait_replies(1))
        return NULL;
    return last_reply();
}

static void install_resolver(struct edc_scheduler *sched, struct edc_session *sess)
{
    sched->ctx = sess;
    struct edc_session_manager *sm = g_new0(struct edc_session_manager, 1);
    sm->sessions = g_new0(struct edc_session *, 1);
    sm->sessions[0] = sess;
    sm->session_count = sess ? 1 : 0;
    sm->active_index = 0;
    sched->sessions = sm; /* test-lifetime allocation: not freed */
}

static void mock_send_llm(struct edc_scheduler *sched, struct edc_task *task, void *request_id)
{
    (void)sched;
    (void)task;
    (void)request_id;
}

/* Fixture ids high and descending, like the other command tests: explicit ids raise
 * SQLite's AUTOINCREMENT sequence, so a high fixture id keeps later allocations from
 * colliding with it. */
#define MEMO_FIXTURE_ID_BASE 1000000000000000LL
static int64_t memo_fixture_id(const char *name)
{
    return MEMO_FIXTURE_ID_BASE - edc_test_id(name);
}

static struct edc_task_group *make_group(struct edc_session *sess, const char *name)
{
    int64_t id = memo_fixture_id(name);
    struct edc_task *leader =
        edc_task_new(id, sess->session_id, id, "leader work", edc_channel_adapter);
    struct edc_task_group *g = edc_task_group_new(leader);
    edc_session_add_group(sess, g);
    return g;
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

    struct edc_config *cfg = g_new0(struct edc_config, 1);
    cfg->workspace = sdsnew(edc_test_workspace());
    cfg->context_window = 1024 * 1024; /* no auto-fold: this file never wants a fold task */
    struct edc_scheduler *sched = edc_scheduler_new(cfg);
    struct edc_session *sess = edc_session_new(cfg, edc_test_session_id("sess-groupmemo"), "GroupMemo");
    install_resolver(sched, sess);
    sched->send_llm = mock_send_llm;

    struct edc_task_group *plain = make_group(sess, "gm-plain");
    struct edc_task_group *folded = make_group(sess, "gm-folded");
    edc_scheduler_set_foreground(sess, plain);

    TEST("formatter: NULL group / never-folded group say so clearly");
    {
        sds t = edc_commands_group_memo_text(sess, NULL);
        CHECK(HAS(t, "no such group"), "NULL group说得清楚");
        sdsfree(t);
        t = edc_commands_group_memo_text(sess, plain);
        CHECK(HAS(t, "Group memory") && HAS(t, "never been folded"), "没折过就说没折过");
        CHECK(HAS(t, "/group fold"), "告诉用户去折它");
        sdsfree(t);
    }

    TEST("formatter: 有 memory 从 DB 读出正文 (token count 只是哨兵)");
    {
        const char *body = "## Summary\nbuild uses `-DFOO`; keep the flags.\n";
        CHECK(edc_state_store_group_memory_save(sess->session_id, folded->group_id, body, 100, 200, 150),
              "把 memory 存进 DB");
        folded->memory_tokens = 42; /* folded sentinel; body must come from the store */
        sds t = edc_commands_group_memo_text(sess, folded);
        CHECK(HAS(t, "Group memory") && HAS(t, "Summary") && HAS(t, "-DFOO"), "正文原样展示");
        CHECK(HAS(t, "read-only"), "标明只读");
        sdsfree(t);
    }

    TEST("formatter: token 说折过但 DB 没正文 ⇒ 明说, 不崩");
    {
        struct edc_task_group *empty = make_group(sess, "gm-empty");
        empty->memory_tokens = 7;
        sds t = edc_commands_group_memo_text(sess, empty);
        CHECK(HAS(t, "No memory text is stored"), "空正文说得清楚");
        sdsfree(t);
    }

    TEST("/group memo <id>: 命令回话带正文, 且只读 (不改 DB)");
    {
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "/group memo %s", edc_id_str(folded->group_id));
        sds r = say(cfg, sched->sessions, sched, cmd);
        CHECK(HAS(r, "Group memory") && HAS(r, "-DFOO"), "按 id 展示正文");
        sdsfree(r);
        /* 命令前后 DB 正文不变: 读命令绝不写回 `created_at`。 */
        uint64_t created = 0, updated = 0, covers = 0;
        sds again = edc_state_store_group_memory_load(sess->session_id, folded->group_id,
                                                      &created, &updated, &covers);
        CHECK(again && created == 100 && updated == 200 && covers == 150, "只读: 时间戳没被改写");
        sdsfree(again);
    }

    TEST("/group memo (无 id): 前台组; 未知 id / 多参数 / 未知子命令不崩");
    {
        sds r = say(cfg, sched->sessions, sched, "/group memo");
        CHECK(HAS(r, "Group memory") && HAS(r, "never been folded"), "无 id 看前台组 (没折过)");
        sdsfree(r);

        r = say(cfg, sched->sessions, sched, "/group memo no-such-group");
        CHECK(HAS(r, "not found"), "坏 id 说得清楚, 不偷偷看前台组");
        sdsfree(r);

        r = say(cfg, sched->sessions, sched, "/group memo 1 2");
        CHECK(HAS(r, "Usage"), "多参数 ⇒ usage");
        sdsfree(r);

        r = say(cfg, sched->sessions, sched, "/group members");
        CHECK(HAS(r, "Unknown subcommand") && HAS(r, "memo"), "未知子命令列出 memo");
        sdsfree(r);
    }

    TEST("help: /group memo 出现在命令表与 /help 里");
    {
        sds full = edc_commands_help_text(NULL);
        CHECK(HAS(full, "/group memo [id]"), "full help 列出 /group memo");
        sdsfree(full);
        sds one = edc_commands_help_text("/group memo");
        CHECK(HAS(one, "/group memo [id]") && HAS(one, "database"), "/help /group memo 找到它并带 detail");
        sdsfree(one);
    }

    edc_session_free(sess);
    edc_scheduler_free(sched);
    edc_config_free(cfg);

    printf("\n  %d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
