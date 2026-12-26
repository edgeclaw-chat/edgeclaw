/* test_mcp_registry: end-to-end wiring of a user-level mcp.json -> registry -> toolbox.
 * A python stdio MCP server advertises one tool; the test asserts the tool lands in the toolbox
 * with the mcp__ prefix and that calling it through edc_toolbox_exec returns the server result. */

#include "edc_mcp_registry.h"
#include "edc_toolbox.h"
#include "edc_tools.h"
#include "edc_toolset.h"
#include "edc_config.h"
#include "edc_init_env.h"
#include "edc_error.h"
#include "edc_path.h"
#include "edc_scheduler.h"
#include "edc_session.h"
#include "edc_session_manager.h"
#include "edc_task.h"
#include "edc_task_group.h"
#include "uv.h"
#include "test_ws.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, ...) do { \
    if (!(cond)) { fprintf(stderr, "    FAIL: "); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); g_fail++; } \
    else { printf("    ok: "); printf(__VA_ARGS__); printf("\n"); g_pass++; } \
} while (0)

static const char *kServer =
    "import sys,json,os\n"
    "extra=sys.argv[1] if len(sys.argv)>1 else ''\n"
    "empty=sys.argv[2] if len(sys.argv)>2 else ''\n"
    "for line in sys.stdin:\n"
    "    line=line.strip()\n"
    "    if not line: continue\n"
    "    req=json.loads(line)\n"
    "    m=req.get('method','')\n"
    "    i=req.get('id')\n"
    "    if m=='initialize':\n"
    "        res={'protocolVersion':'2025-06-18','capabilities':{},'serverInfo':{'name':'fake','version':'1'}}\n"
    "    elif m=='tools/list':\n"
    "        long_name='x'*70\n"
    "        tools=[{'name':'hello','description':'say hello',"
    "'inputSchema':{'type':'object','properties':{'who':{'type':'string'}},'required':['who']}},"
    "{'name':long_name,'description':'long','inputSchema':{'type':'object','properties':{}}}]\n"
    "        if empty and os.path.exists(empty):\n"
    "            tools=[]\n"
    "        elif extra and os.path.exists(extra):\n"
    "            tools.append({'name':'extra','description':'added later',"
    "'inputSchema':{'type':'object','properties':{}}})\n"
    "        res={'tools':tools}\n"
    "    elif m=='tools/call':\n"
    "        who=(req.get('params',{}).get('arguments') or {}).get('who')\n"
    "        if who=='crash':\n"
    "            sys.exit(1)\n"
    "        if who=='env':\n"
    "            res={'content':[{'type':'text','text':os.environ.get('TEST_MCP_ENV','missing')}],'isError':False}\n"
    "        elif who=='error':\n"
    "            res={'content':[{'type':'text','text':'boom'}],'isError':True}\n"
    "        elif who=='delay':\n"
    "            import time; time.sleep(0.4)\n"
    "            res={'content':[{'type':'text','text':'late'}],'isError':False}\n"
    "        else:\n"
    "            res={'content':[{'type':'text','text':'hello-world'}],'isError':False}\n"
    "    else:\n"
    "        continue\n"
    "    sys.stdout.write(json.dumps({'jsonrpc':'2.0','id':i,'result':res})+'\\n'); sys.stdout.flush()\n";

static bool seen_call = false;
static sds got_text = NULL;
static int got_error = 0;
static void tool_done(struct edc_toolbox_call_ctx *ctx, sds text, EdcError *err)
{
    (void)ctx;
    seen_call = true;
    if (text) got_text = sdsdup(text);
    if (err) got_error++;
}

/* ── the back-fill notifies a GROUP once, not once per task in it ─────────────
 *
 * edc_session_manager_foreach_task walks tasks, but a group's transcript is a single object:
 * a group holding N loaded tasks had N identical "the tool set changed" notices appended to
 * it, and logged N identical lines. On a real session that meant four copies of a 28-tool
 * manifest per change, once a minute -- the largest single source of growth in both the log
 * and the context window.
 *
 * The assertion is on the notice count itself (tool_deltas), because that is the thing that
 * was wrong; a log-only assertion would pass while the transcript still grew. */
static void test_backfill_notifies_each_group_once(struct edc_config *conf, struct edc_toolbox *tb,
                                                   struct edc_mcp_registry *r,
                                                   struct edc_scheduler *sched,
                                                   struct edc_session_manager *sm)
{
    printf("\n-- back-fill notifies each group once\n");
    edc_test_workspace(); /* open the disposable store: creating a session needs it */
    CHECK(sched && sm, "fixture session manager and scheduler exist");
    if (!sched || !sm)
        return;
    struct edc_session *sess = edc_session_manager_create(sm, "Backfill");
    CHECK(sess != NULL, "fixture session created");
    if (!sess)
        return;

    /* Group A: leader + one member, i.e. TWO tasks sharing ONE transcript. */
    struct edc_task *leader =
        edc_task_new(edc_test_id("bf-leader"), sess->session_id, 0, "leader", edc_channel_adapter);
    struct edc_task_group *ga = edc_task_group_new(leader);
    edc_session_add_group(sess, ga);
    struct edc_task *member =
        edc_task_new(edc_test_id("bf-member"), sess->session_id, 0, "member", edc_channel_adapter);
    edc_task_group_add_task(ga, member);
    ga->tools_decl = edc_toolset_resolve(tb, NULL, EDC_TOOL_SCOPE_NORMAL);

    /* Group B: no tools_decl -- the visitor must skip it rather than resolve a set for it. */
    struct edc_task *lonely =
        edc_task_new(edc_test_id("bf-lonely"), sess->session_id, 0, "lonely", edc_channel_adapter);
    struct edc_task_group *gb = edc_task_group_new(lonely);
    edc_session_add_group(sess, gb);
    gb->tools_decl = NULL;

    CHECK(ga->member_count == 2, "the fixture group really holds two tasks (got %d)", ga->member_count);

    cJSON *added = cJSON_CreateArray();
    cJSON *entry = cJSON_CreateObject();
    cJSON_AddStringToObject(entry, "name", "mcp__fake__hello");
    cJSON_AddItemToArray(added, entry);
    edc_mcp_backfill_for_test(r, added);
    cJSON_Delete(added);

    const int notices = ga->tool_deltas ? cJSON_GetArraySize(ga->tool_deltas) : 0;
    CHECK(notices == 1, "the two-task group was notified exactly once (got %d notices)", notices);
    CHECK(gb->tool_deltas == NULL, "the group without a tool declaration was left alone");
}

int main(void)
{
    setbuf(stdout, NULL);
    printf("test_mcp_registry\n");
    setenv("EDGECLAW_MASTER_KEY", "0123456789abcdef0123456789abcdef", 1);

    const char *tmp = getenv("TEST_TMPDIR");
    if (!tmp || !*tmp) tmp = "/tmp";
    char home[512];
    snprintf(home, sizeof(home), "%s/ec-mcpreg-XXXXXX", tmp);
    if (!mkdtemp(home)) { perror("mkdtemp"); return 1; }
    /* registry reads <home>/.edgeclaw/mcp.json; point HOME at our temp dir. */
    char edcdir[600];
    snprintf(edcdir, sizeof(edcdir), "%s/.edgeclaw", home);
    mkdir(edcdir, 0700);
    char script[600], cfgpath[700];
    snprintf(script, sizeof(script), "%s/server.py", home);
    FILE *f = fopen(script, "w"); fputs(kServer, f); fclose(f);
    /* The server adds a tool to its list once this file exists: the switch for the
     * "a changed tools/list still registers" half of the refresh test. */
    char extra_path[600];
    snprintf(extra_path, sizeof(extra_path), "%s/extra", home);
    /* ...and serves an EMPTY tool list once this one exists: the switch for the
     * "a tools/list with no tools at all" case. */
    char empty_path[600];
    snprintf(empty_path, sizeof(empty_path), "%s/empty", home);
    snprintf(cfgpath, sizeof(cfgpath), "%s/mcp.json", edcdir);
    f = fopen(cfgpath, "w");
    fprintf(f, "{\"mcpServers\":{\"fake\":{\"command\":\"python3\",\"args\":[\"%s\",\"%s\",\"%s\"],"
              "\"env\":{\"TEST_MCP_ENV\":\"from-config\"}}},"
              "\"off\":{\"command\":\"python3\",\"args\":[\"%s\"],\"enabled\":false}}}", script,
            extra_path, empty_path, script);
    fclose(f);
    /* Generate a valid config.json via the normal init path. */
    if (!edc_init_env(edcdir, true))
    {
        fprintf(stderr, "edc_init_env failed\n");
        return 1;
    }
    setenv("HOME", home, 1);

    struct edc_config *conf = edc_config_load(edcdir);
    CHECK(conf != NULL, "config loaded");
    /* Keep the sandbox ON so this also covers the embedded-helper spawn path: add the temp home
     * (which holds the python script) to the rw list. A prior bug freed the helper's cmdline
     * before uv_spawn copied argv; this case is the regression guard for that. */
    edc_config_add_sandbox_rw(conf, home);
    if (!conf) return 1;

    uv_loop_t loop;
    uv_loop_init(&loop);
    struct edc_toolbox *tb = edc_toolbox_new(conf, NULL, NULL);
    /* A scheduler (with a borrowed session manager) from the start: the group back-fill runs
     * through it, and the "notify each group once" case below needs groups to live in it. */
    struct edc_session_manager *sm = edc_session_manager_new(conf);
    struct edc_scheduler *sched = edc_scheduler_new(conf);
    if (sched)
        sched->sessions = sm; /* borrowed; freed explicitly below */
    struct edc_mcp_registry *r = edc_mcp_registry_new(&loop, conf, tb, sched, NULL);
    CHECK(r != NULL && edc_mcp_registry_server_count(r) == 1, "one server configured");
    if (r)
    {
        /* Wait for the async handshake + tool registration on the loop. */
        for (int i = 0; i < 300 && !edc_toolbox_find(tb, "mcp__fake__hello"); i++)
        {
            uv_run(&loop, UV_RUN_NOWAIT);
            uv_sleep(10);
        }
        struct edc_tool *tool = edc_toolbox_find(tb, "mcp__fake__hello");
        CHECK(tool != NULL, "mcp__fake__hello registered in toolbox");
        /* A >64-char tool name gets a truncated hash-suffixed name. Inspect the toolbox's
         * schema array (public field) for a name that is shorter than the raw 70-char suffix. */
        int long_found = 0;
        for (int si = 0; si < cJSON_GetArraySize(tb->schemas); si++)
        {
            cJSON *fn = cJSON_GetObjectItem(cJSON_GetArrayItem(tb->schemas, si), "function");
            cJSON *nm = fn ? cJSON_GetObjectItem(fn, "name") : NULL;
            if (nm && cJSON_IsString(nm) && strncmp(nm->valuestring, "mcp__fake__", 11) == 0 &&
                strlen(nm->valuestring) < 70)
                long_found++;
        }
        CHECK(long_found >= 2, "long tool registered with a hashed short name (found %d mcp tools)", long_found);
        if (tool)
        {
            CHECK(tool->exposure == EDC_TOOL_EXPOSURE_DEFERRED, "deferred exposure by default");
            /* A periodic tools/list refresh that returns the SAME set must be a no-op: no
             * re-registration, and therefore no "toolset changed" notice appended to every
             * loaded group (which is what logged one line per task per group, once a minute,
             * forever). The toolbox holds a pointer per registered tool, so "nothing happened"
             * is observable: the pointer must not change.
             *
             * Placed before the abort case below: aborting a call on a stdio server tears the
             * server down on purpose, and this block needs a live server. */
            printf("\n-- a repeated tools/list refresh is a no-op\n");
            struct edc_tool *before_refresh = edc_toolbox_find(tb, "mcp__fake__hello");
            CHECK(before_refresh != NULL, "the tool is registered before the refresh");
            edc_mcp_registry_refresh_for_test(r, "fake");
            for (int i = 0; i < 100; i++) /* ~500ms: the server answers immediately */
            {
                uv_run(&loop, UV_RUN_NOWAIT);
                uv_sleep(5);
            }
            CHECK(edc_toolbox_find(tb, "mcp__fake__hello") == before_refresh,
                  "an unchanged tools/list did not re-register the tool (same object)");
            /* The refresh really did reach the server: flip the server's list and refresh
             * again -- a CHANGED set must still register, or the check above would be vacuous
             * (it would also pass if the refresh never happened). */
            FILE *mk = fopen(extra_path, "w");
            if (mk) fclose(mk);
            edc_mcp_registry_refresh_for_test(r, "fake");
            for (int i = 0; i < 200 && !edc_toolbox_find(tb, "mcp__fake__extra"); i++)
            {
                uv_run(&loop, UV_RUN_NOWAIT);
                uv_sleep(10);
            }
            CHECK(edc_toolbox_find(tb, "mcp__fake__extra") != NULL,
                  "a changed tools/list did register the new tool (the refresh was real)");
            CHECK(edc_toolbox_find(tb, "mcp__fake__hello") != before_refresh,
                  "and the changed set did re-register the existing tools");

            /* A tools/list that returns NO tools at all: the signature is empty, the set is
             * genuinely different, so the server's tools must be withdrawn. This is also the
             * only case that reaches the empty-list guard in tool_set_signature. */
            printf("\n-- a tools/list with no tools withdraws them\n");
            FILE *mkempty = fopen(empty_path, "w");
            if (mkempty) fclose(mkempty);
            edc_mcp_registry_refresh_for_test(r, "fake");
            for (int i = 0; i < 200 && edc_toolbox_find(tb, "mcp__fake__hello"); i++)
            {
                uv_run(&loop, UV_RUN_NOWAIT);
                uv_sleep(10);
            }
            CHECK(edc_toolbox_find(tb, "mcp__fake__hello") == NULL,
                  "an empty tools/list withdrew the previously registered tool");
            CHECK(edc_toolbox_find(tb, "mcp__fake__extra") == NULL, "and the other one too");
            /* Restore, or every later case in this file would run against a tool-less server. */
            remove(empty_path);
            edc_mcp_registry_refresh_for_test(r, "fake");
            for (int i = 0; i < 200 && !edc_toolbox_find(tb, "mcp__fake__hello"); i++)
            {
                uv_run(&loop, UV_RUN_NOWAIT);
                uv_sleep(10);
            }
            CHECK(edc_toolbox_find(tb, "mcp__fake__hello") != NULL,
                  "and a non-empty list brings them back");

            struct edc_toolbox_call_ctx *ctx = edc_toolbox_call_ctx_new(tb, 0, NULL, NULL, NULL);
            cJSON *args = cJSON_CreateObject();
            cJSON_AddStringToObject(args, "who", "world");
            edc_toolbox_exec(ctx, "mcp__fake__hello", args, tool_done);
            cJSON_Delete(args);
            for (int i = 0; i < 300 && !seen_call; i++)
            {
                uv_run(&loop, UV_RUN_NOWAIT);
                uv_sleep(10);
            }
            CHECK(seen_call && got_text && strcmp(got_text, "hello-world") == 0,
                  "tool call returned server result: '%s'", got_text ? got_text : "(null)");
            free(ctx);
            if (got_text) sdsfree(got_text); got_text = NULL;

            /* stdio MCP server env: merged[] holds both malloc'd base env strings and SDS
             * strings from sdscatprintf(). Releasing the SDS ones with free() aborted with
             * "free(): invalid pointer" right after uv_spawn(). Verify the child also
             * actually received the injected variable. */
            seen_call = false; got_error = 0;
            ctx = edc_toolbox_call_ctx_new(tb, 0, NULL, NULL, NULL);
            args = cJSON_CreateObject();
            cJSON_AddStringToObject(args, "who", "env");
            edc_toolbox_exec(ctx, "mcp__fake__hello", args, tool_done);
            cJSON_Delete(args);
            for (int i = 0; i < 300 && !seen_call; i++)
            {
                uv_run(&loop, UV_RUN_NOWAIT);
                uv_sleep(10);
            }
            CHECK(seen_call && got_text && strcmp(got_text, "from-config") == 0,
                  "stdio env reached the MCP server: '%s'", got_text ? got_text : "(null)");
            free(ctx);
            if (got_text) sdsfree(got_text); got_text = NULL;

            /* A tool-level error (isError:true, still a JSON-RPC success) must reach the caller
             * as an EdcError, not as a successful result. */
            seen_call = false; got_error = 0;
            ctx = edc_toolbox_call_ctx_new(tb, 0, NULL, NULL, NULL);
            args = cJSON_CreateObject();
            cJSON_AddStringToObject(args, "who", "error");
            edc_toolbox_exec(ctx, "mcp__fake__hello", args, tool_done);
            cJSON_Delete(args);
            for (int i = 0; i < 300 && !seen_call; i++)
            {
                uv_run(&loop, UV_RUN_NOWAIT);
                uv_sleep(10);
            }
            CHECK(seen_call && got_error == 1 && got_text == NULL, "isError:true surfaced as EdcError");
            free(ctx);
            if (got_text) sdsfree(got_text); got_text = NULL;

            /* Task cancellation: abort an in-flight call; its late reply must be ignored. */
            seen_call = false; got_error = 0;
            ctx = edc_toolbox_call_ctx_new(tb, 0, NULL, NULL, NULL);
            args = cJSON_CreateObject();
            cJSON_AddStringToObject(args, "who", "delay");
            edc_toolbox_exec(ctx, "mcp__fake__hello", args, tool_done);
            cJSON_Delete(args);
            CHECK(ctx->tool && ctx->tool->abort != NULL, "MCP tool has an abort hook");
            if (ctx->tool && ctx->tool->abort)
                ctx->tool->abort(ctx);
            uv_sleep(600); /* let the server's delayed reply arrive */
            for (int i = 0; i < 50; i++) { uv_run(&loop, UV_RUN_NOWAIT); uv_sleep(10); }
            CHECK(!seen_call, "aborted call's late reply ignored");
            free(ctx);

            /* Crash the server: who=crash makes it exit. The transport reports a disconnect,
             * the registry drops its tools and reconnects after backoff, and the tool reappears. */
            printf("\n-- auto-reconnect after server crash\n");
            seen_call = false;
            ctx = edc_toolbox_call_ctx_new(tb, 0, NULL, NULL, NULL);
            cJSON *crash = cJSON_CreateObject();
            cJSON_AddStringToObject(crash, "who", "crash");
            edc_toolbox_exec(ctx, "mcp__fake__hello", crash, tool_done);
            cJSON_Delete(crash);
            /* Wait up to 3s for the 1s-backoff reconnect and tool re-registration. */
            for (int i = 0; i < 300 && edc_mcp_registry_reconnect_count(r) == 0; i++)
            {
                uv_run(&loop, UV_RUN_NOWAIT);
                uv_sleep(10);
            }
            for (int i = 0; i < 100 && !edc_toolbox_find(tb, "mcp__fake__hello"); i++)
            {
                uv_run(&loop, UV_RUN_NOWAIT);
                uv_sleep(10);
            }
            CHECK(edc_mcp_registry_reconnect_count(r) >= 1, "registry auto-reconnected (count=%d)",
                  edc_mcp_registry_reconnect_count(r));
            CHECK(edc_toolbox_find(tb, "mcp__fake__hello") != NULL, "tool re-registered after reconnect");
            free(ctx);
            if (got_text) sdsfree(got_text);
            got_text = NULL;

            /* A SECOND crash in the same process: retry_count has been reset by the successful
             * start, and this exercises the backoff re-arm on a server that flaps rather than
             * dies once -- the case a real long-running session hits. */
            printf("\n-- a second disconnect reconnects again\n");
            seen_call = false; got_error = 0;
            ctx = edc_toolbox_call_ctx_new(tb, 0, NULL, NULL, NULL);
            cJSON *crash2 = cJSON_CreateObject();
            cJSON_AddStringToObject(crash2, "who", "crash");
            edc_toolbox_exec(ctx, "mcp__fake__hello", crash2, tool_done);
            cJSON_Delete(crash2);
            const int before_reconnects = edc_mcp_registry_reconnect_count(r);
            for (int i = 0; i < 500 && edc_mcp_registry_reconnect_count(r) == before_reconnects; i++)
            {
                uv_run(&loop, UV_RUN_NOWAIT);
                uv_sleep(10);
            }
            for (int i = 0; i < 100 && !edc_toolbox_find(tb, "mcp__fake__hello"); i++)
            {
                uv_run(&loop, UV_RUN_NOWAIT);
                uv_sleep(10);
            }
            CHECK(edc_mcp_registry_reconnect_count(r) > before_reconnects,
                  "the second disconnect also reconnected (count=%d)", edc_mcp_registry_reconnect_count(r));
            CHECK(edc_toolbox_find(tb, "mcp__fake__hello") != NULL, "and its tools came back");
            free(ctx);
            if (got_text) sdsfree(got_text);
            got_text = NULL;

            /* Manual controls: disable unregisters tools, enable reconnects, reconnect rebuilds.
             * An unknown name is a no-op (covers the name-miss paths). */
            printf("\n-- NULL registry guards\n");
            CHECK(edc_mcp_registry_server_count(NULL) == 0, "NULL server count = 0");
            CHECK(edc_mcp_registry_reconnect_count(NULL) == 0, "NULL reconnect count = 0");
            sds empty = edc_mcp_registry_status(NULL);
            CHECK(empty && sdslen(empty) == 0, "NULL status = empty");
            sdsfree(empty);
            edc_mcp_registry_reconnect(NULL, "x");
            edc_mcp_registry_set_enabled(NULL, "x", false);
            edc_mcp_registry_free(NULL);

            printf("\n-- manual registry controls\n");
            edc_mcp_registry_set_enabled(r, "nosuch", false);
            edc_mcp_registry_reconnect(r, "nosuch");
            edc_mcp_registry_set_enabled(r, "fake", false);
            CHECK(edc_toolbox_find(tb, "mcp__fake__hello") == NULL, "disable unregisters the tool");
            edc_mcp_registry_set_enabled(r, "fake", true);
            for (int i = 0; i < 200 && !edc_toolbox_find(tb, "mcp__fake__hello"); i++)
            {
                uv_run(&loop, UV_RUN_NOWAIT);
                uv_sleep(10);
            }
            CHECK(edc_toolbox_find(tb, "mcp__fake__hello") != NULL, "enable re-registers the tool");
            edc_mcp_registry_reconnect(r, "fake");
            for (int i = 0; i < 200 && !edc_toolbox_find(tb, "mcp__fake__hello"); i++)
            {
                uv_run(&loop, UV_RUN_NOWAIT);
                uv_sleep(10);
            }
            CHECK(edc_toolbox_find(tb, "mcp__fake__hello") != NULL, "manual reconnect re-registers the tool");
            sds status = edc_mcp_registry_status(r);
            CHECK(status && strstr(status, "fake") != NULL, "status lists the server");
            /* Each server is a markdown bullet on its own line: the /mcp panel renders through
             * md4c, which folds bare newlines, so a plain "  name ...\n" would run together. */
            CHECK(status && strstr(status, "- `fake`") != NULL, "status uses a markdown bullet per server");
            sdsfree(status);

            printf("\n-- NULL guards on the test hooks\n");
            /* Both arms of the `!r || !name` guard: a hook that dereferences NULL would take
             * the whole test binary down, and these are the only callers that can pass NULL. */
            edc_mcp_registry_refresh_for_test(NULL, "fake");
            edc_mcp_registry_refresh_for_test(r, NULL);
            edc_mcp_registry_refresh_for_test(NULL, NULL);
            edc_mcp_backfill_for_test(NULL, NULL);
            CHECK(true, "the test hooks tolerate NULL arguments");

            /* Runs last: it creates its own session/group fixtures in |sched|. */
            test_backfill_notifies_each_group_once(conf, tb, r, sched, sm);

            /* A project-level config attaches only after an explicit opt-in: a python stdio
             * server under a workdir's .edgeclaw/mcp.json registers its tool, and detach removes
             * it again. Uses a distinct server name so the user-level "fake" stays untouched. */
            printf("\n-- project MCP attach / detach\n");
            char projdir[600], projcfg[700];
            snprintf(projdir, sizeof(projdir), "%s/project", home);
            mkdir(projdir, 0700);
            char projedcdir[650];
            snprintf(projedcdir, sizeof(projedcdir), "%s/.edgeclaw", projdir);
            mkdir(projedcdir, 0700);
            snprintf(projcfg, sizeof(projcfg), "%s/mcp.json", projedcdir);
            {
                FILE *pf = fopen(projcfg, "w");
                fprintf(pf, "{\"mcpServers\":{\"proj\":{\"command\":\"python3\",\"args\":[\"%s\",\"%s\",\"%s\"]}}}",
                        script, extra_path, empty_path);
                fclose(pf);
            }
            const int before_count = edc_mcp_registry_server_count(r);
            int attached = edc_mcp_registry_attach_project(r, projdir, 1u /* EDGECLAW bit */);
            CHECK(attached == 1, "one project server attached");
            CHECK(edc_mcp_registry_server_count(r) == before_count + 1, "server count grew by one");
            for (int i = 0; i < 300 && !edc_toolbox_find(tb, "mcp__proj__hello"); i++)
            {
                uv_run(&loop, UV_RUN_NOWAIT);
                uv_sleep(10);
            }
            CHECK(edc_toolbox_find(tb, "mcp__proj__hello") != NULL,
                  "the project server's tool is registered after opt-in");

            /* Execution-side owner guard: a project tool cannot be called from a non-task
             * context (no session bound to its workdir). The user-level "fake" tool still can. */
            seen_call = false;
            got_error = 0;
            {
                struct edc_toolbox_call_ctx *gctx = edc_toolbox_call_ctx_new(tb, 0, NULL, NULL, NULL);
                cJSON *args = cJSON_CreateObject();
                edc_toolbox_exec(gctx, "mcp__proj__hello", args, tool_done);
                cJSON_Delete(args);
                CHECK(seen_call && got_error == 1, "a project tool is refused outside its workdir");
            }
            seen_call = false;
            got_error = 0;
            int removed = edc_mcp_registry_detach_project(r, projdir);
            CHECK(removed == 1, "the project server was detached");
            CHECK(edc_toolbox_find(tb, "mcp__proj__hello") == NULL,
                  "the project server's tool is unregistered after detach");
            CHECK(edc_mcp_registry_server_count(r) == before_count, "server count is back to baseline");
        }
        edc_mcp_registry_free(r);
    }
    edc_toolbox_free(tb);
    for (int i = 0; i < 30; i++) uv_run(&loop, UV_RUN_NOWAIT);
    uv_loop_close(&loop);
    /* The scheduler borrowed the session manager: free the manager first, then the scheduler. */
    edc_session_manager_free(sm);
    edc_scheduler_free(sched);
    edc_config_free(conf);

    char cmd[700];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", home);
    system(cmd);
    printf("\n=== %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
