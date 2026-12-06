/* test_mcp_client: the transport-agnostic state machine. A fake transport records the frames
 * the client sends; the test injects replies (via the test seam) to drive initialize -> tools/list
 * -> tools/call, and asserts the client emits the right frames and callbacks. */

#include "edc_mcp_client.h"
#include "edc_mcp_transport_internal.h"
#include "edc_mcp_jsonrpc.h"
#include "sds.h"
#include "uv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, ...) do { \
    if (!(cond)) { fprintf(stderr, "    FAIL: "); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); g_fail++; } \
    else { printf("    ok: "); printf(__VA_ARGS__); printf("\n"); g_pass++; } \
} while (0)

/* ---- fake transport: records sent frames ---- */
struct fake
{
    sds frames[16];
    int nframes;
    struct edc_mcp_transport *t;
};
static void fake_send(struct edc_mcp_transport *t, const char *frame)
{
    struct fake *f = (struct fake *)edc_mcp_transport_impl(t);
    if (f->nframes < 16) f->frames[f->nframes++] = sdsnew(frame);
}
static void fake_cancel(struct edc_mcp_transport *t, int64_t id)
{
    struct fake *f = (struct fake *)edc_mcp_transport_impl(t);
    /* Mimic a real transport: cancellation emits a notifications/cancelled frame. */
    if (f->nframes < 16)
        f->frames[f->nframes++] = edc_mcp_jsonrpc_cancelled(id);
}
static void fake_close(struct edc_mcp_transport *t)
{
    struct fake *f = (struct fake *)edc_mcp_transport_impl(t);
    for (int i = 0; i < f->nframes; i++) sdsfree(f->frames[i]);
    free(f);
}

/* ---- client callbacks ---- */
struct observed
{
    int tools_calls;   /* how many times tools_fn fired */
    int tool_count;
    char first_desc[256]; /* description of the first tool in the latest list */
    int result_calls;
    int result_ok;
    int disconnects;
    char last_reason[128];
};
static void on_tools(void *ctx, struct edc_mcp_client *client, struct edc_mcp_tool_list *list)
{
    (void)client;
    struct observed *o = ctx;
    o->tools_calls++;
    o->tool_count = list->count;
    o->first_desc[0] = '\0';
    if (list->count > 0 && list->tools[0].description)
        snprintf(o->first_desc, sizeof(o->first_desc), "%s", list->tools[0].description);
}
static void on_call(void *ctx, int64_t id, cJSON *result, const char *error)
{
    (void)id; (void)error;
    struct observed *o = ctx;
    o->result_calls++;
    if (result && cJSON_IsTrue(cJSON_GetObjectItem(result, "ok")))
        o->result_ok++;
}

static void on_disconnected(void *ctx, const char *reason)
{
    struct observed *o = (struct observed *)ctx;
    o->disconnects++;
    snprintf(o->last_reason, sizeof(o->last_reason), "%s", reason ? reason : "");
}

static struct edc_mcp_reply *reply_with_result(int64_t id, const char *result_json)
{
    struct edc_mcp_reply *r = calloc(1, sizeof(*r));
    r->id = id;
    r->result = cJSON_Parse(result_json);
    return r;
}

int main(void)
{
    setbuf(stdout, NULL);
    printf("test_mcp_client\n");
    uv_loop_t loop;
    uv_loop_init(&loop);

    struct observed o;
    memset(&o, 0, sizeof(o));
    struct fake *f = calloc(1, sizeof(*f));
    struct edc_mcp_transport *t = edc_mcp_transport_base_new(&loop, NULL, NULL, NULL);
    edc_mcp_transport_set_impl(t, f, fake_send, fake_cancel, fake_close);
    struct edc_mcp_client *c = edc_mcp_client_new(t, "2025-06-18", on_tools, on_call, &o);
    edc_mcp_client_set_disconnect_cb(c, on_disconnected, &o);

    printf("-- calls before READY are no-ops\n");
    {
        int before = f->nframes;
        edc_mcp_client_call(c, 500, "search", NULL);
        edc_mcp_client_refresh_tools(c);
        edc_mcp_client_cancel(c, 500);
        edc_mcp_client_refresh_tick_for_test(c); /* state != READY */
        CHECK(f->nframes == before, "no frames emitted before handshake completes");
        CHECK(o.result_calls == 0 && o.disconnects == 0, "no callbacks before READY");
    }

    printf("-- handshake sequence\n");
    edc_mcp_client_start(c);
    CHECK(f->nframes == 1 && strstr(f->frames[0], "\"method\":\"initialize\"") != NULL,
          "start sent initialize: %s", f->nframes ? f->frames[0] : "(none)");
    /* Inject the initialize reply (id 1). */
    edc_mcp_transport_inject_reply_for_test(t, reply_with_result(1, "{\"protocolVersion\":\"2025-06-18\"}"));
    uv_run(&loop, UV_RUN_NOWAIT);
    CHECK(f->nframes >= 2 && strstr(f->frames[1], "notifications/initialized") != NULL,
          "after init, sent initialized notification");
    CHECK(f->nframes >= 3 && strstr(f->frames[2], "\"method\":\"tools/list\"") != NULL,
          "then sent tools/list");
    CHECK(edc_mcp_client_state(c) == EDC_MCP_CLIENT_READY, "state READY after initialize");

    printf("-- tools/list with one page\n");
    /* tools/list id is 2 (initialized has no id). */
    edc_mcp_transport_inject_reply_for_test(t, reply_with_result(
        2, "{\"tools\":[{\"name\":\"search\",\"description\":\" find\\nthings \",\"inputSchema\":{\"type\":\"object\"}}]}"));
    uv_run(&loop, UV_RUN_NOWAIT);
    CHECK(o.tools_calls == 1 && o.tool_count == 1, "tools_fn fired once with one tool");
    CHECK(strcmp(o.first_desc, "find things") == 0,
          "tool description sanitised: '%s'", o.first_desc);

    printf("-- tools/list pagination\n");
    edc_mcp_client_refresh_tools(c);
    /* refresh uses id 3 */
    CHECK(f->nframes >= 4 && strstr(f->frames[3], "tools/list") != NULL, "refresh sent tools/list");
    edc_mcp_transport_inject_reply_for_test(t, reply_with_result(
        3, "{\"tools\":[{\"name\":\"a\"}],\"nextCursor\":\"p2\"}"));
    uv_run(&loop, UV_RUN_NOWAIT);
    CHECK(f->nframes >= 5 && strstr(f->frames[4], "\"cursor\":\"p2\"") != NULL,
          "followed nextCursor with cursor param");
    /* The follow-up page reuses the same pending id (3), not a new one. */
    edc_mcp_transport_inject_reply_for_test(t, reply_with_result(3, "{\"tools\":[{\"name\":\"b\"}]}"));
    uv_run(&loop, UV_RUN_NOWAIT);
    CHECK(o.tools_calls == 2 && o.tool_count == 2, "paged tools accumulated (2 tools, got %d)",
          o.tool_count);

    printf("-- tools/call\n");
    edc_mcp_client_call(c, 100, "search", NULL);
    CHECK(f->nframes >= 6 && strstr(f->frames[5], "tools/call") != NULL, "call sent tools/call: %s",
          f->nframes >= 6 ? f->frames[5] : "(none)");
    edc_mcp_transport_inject_reply_for_test(t, reply_with_result(100, "{\"ok\":true,\"content\":[],\"isError\":false}"));
    for (int i = 0; i < 3; i++) uv_run(&loop, UV_RUN_NOWAIT);
    CHECK(o.result_calls == 1 && o.result_ok == 1, "call_fn got the result (calls=%d ok=%d)",
          o.result_calls, o.result_ok);

    printf("-- cancel drops the local callback\n");
    edc_mcp_client_call(c, 200, "search", NULL);
    CHECK(f->nframes >= 7 && strstr(f->frames[6], "tools/call") != NULL, "second call sent");
    edc_mcp_client_cancel(c, 200);
    /* The cancel forwards a notifications/cancelled to the transport. */
    CHECK(f->nframes >= 8 && strstr(f->frames[7], "notifications/cancelled") != NULL,
          "cancel forwarded notifications/cancelled");
    /* A late reply must be ignored: result_calls stays 1. */
    edc_mcp_transport_inject_reply_for_test(t, reply_with_result(200, "{\"ok\":true}"));
    for (int i = 0; i < 3; i++) uv_run(&loop, UV_RUN_NOWAIT);
    CHECK(o.result_calls == 1, "late reply after cancel ignored (calls=%d)", o.result_calls);

    printf("-- server notification triggers refresh\n");
    {
        int before = f->nframes;
        int tools_before = o.tools_calls;
        edc_mcp_transport_inject_notify_for_test(t, "notifications/tools/list_changed", NULL);
        for (int i = 0; i < 3; i++) uv_run(&loop, UV_RUN_NOWAIT);
        CHECK(f->nframes == before + 1 && strstr(f->frames[before], "tools/list") != NULL,
              "list_changed notification sent tools/list immediately");
        cJSON *sent = cJSON_Parse(f->frames[before]);
        cJSON *idn = sent ? cJSON_GetObjectItem(sent, "id") : NULL;
        int64_t list_id = cJSON_IsNumber(idn) ? (int64_t)idn->valuedouble : -1;
        if (sent) cJSON_Delete(sent);
        edc_mcp_transport_inject_reply_for_test(t, reply_with_result(list_id, "{\"tools\":[{\"name\":\"n\"}]}"));
        for (int i = 0; i < 3; i++) uv_run(&loop, UV_RUN_NOWAIT);
        CHECK(o.tools_calls == tools_before + 1, "notification-triggered refresh led to tools_fn");
        /* An unrelated notification must not trigger a refresh. */
        before = f->nframes;
        edc_mcp_transport_inject_notify_for_test(t, "notifications/message", NULL);
        for (int i = 0; i < 3; i++) uv_run(&loop, UV_RUN_NOWAIT);
        CHECK(f->nframes == before, "unrelated notification ignored");
    }

    printf("-- periodic refresh fallback\n");
    {
        int before = f->nframes;
        int tools_before = o.tools_calls;
        edc_mcp_client_refresh_tick_for_test(c);
        CHECK(f->nframes == before + 1 && strstr(f->frames[before], "tools/list") != NULL,
              "refresh tick sent tools/list");
        /* Parse the id from the frame we just sent so the test does not hardcode next_id. */
        cJSON *sent = cJSON_Parse(f->frames[before]);
        cJSON *idn = sent ? cJSON_GetObjectItem(sent, "id") : NULL;
        int64_t list_id = cJSON_IsNumber(idn) ? (int64_t)idn->valuedouble : -1;
        if (sent) cJSON_Delete(sent);
        edc_mcp_transport_inject_reply_for_test(t, reply_with_result(list_id, "{\"tools\":[{\"name\":\"z\"}]}"));
        for (int i = 0; i < 3; i++) uv_run(&loop, UV_RUN_NOWAIT);
        CHECK(o.tools_calls == tools_before + 1, "refresh tick led to tools_fn (got %d->%d)",
              tools_before, o.tools_calls);
        /* A second refresh while one is still pending must not stack another list. Start a
         * fresh refresh (the previous one's reply was consumed above) and immediately tick
         * again before answering it. */
        edc_mcp_client_refresh_tick_for_test(c);
        int again = f->nframes;
        edc_mcp_client_refresh_tick_for_test(c);
        CHECK(f->nframes == again, "duplicate refresh suppressed while one is in flight");
    }

    printf("-- NULL guards\n");
    CHECK(edc_mcp_client_state(NULL) == EDC_MCP_CLIENT_FAILED, "NULL state => FAILED");
    edc_mcp_client_start(NULL); /* no crash */
    edc_mcp_client_call(NULL, 1, "x", NULL);
    edc_mcp_client_cancel(NULL, 1);
    edc_mcp_client_refresh_tools(NULL);
    edc_mcp_client_set_disconnect_cb(NULL, NULL, NULL);
    edc_mcp_client_refresh_tick_for_test(NULL);
    edc_mcp_client_free(NULL);

    printf("-- transport disconnect\n");
    {
        /* Leave one call in flight so on_disconnect exercises its pending-fail loop. */
        int before = o.result_calls;
        edc_mcp_client_call(c, 300, "search", NULL);
        edc_mcp_transport_inject_disconnect_for_test(t, "server gone");
        for (int i = 0; i < 3; i++) uv_run(&loop, UV_RUN_NOWAIT);
        CHECK(o.disconnects == 1 && strcmp(o.last_reason, "server gone") == 0,
              "disconnect callback fired with reason: '%s'", o.last_reason);
        CHECK(edc_mcp_client_state(c) == EDC_MCP_CLIENT_FAILED, "state FAILED after disconnect");
        CHECK(o.result_calls > before, "in-flight calls were failed on disconnect");
    }

    printf("-- session expired re-runs the initialize handshake\n");
    {
        /* A stale session (HTTP 404 in the real transport) arrives as an internal notification.
         * The client must drop its state, go back through initialize/initialized/tools/list, and
         * be usable again -- NOT stay READY with a dead session. This starts from the FAILED state
         * left by the disconnect test above, which is also the state a real 404 finds the client
         * in when it races with other work. */
        int frames_before = f->nframes;
        int tools_before = o.tools_calls;
        edc_mcp_transport_inject_notify_for_test(t, EDC_MCP_SESSION_EXPIRED_METHOD, NULL);
        for (int i = 0; i < 3; i++) uv_run(&loop, UV_RUN_NOWAIT);
        CHECK(f->nframes == frames_before + 1 &&
                  strstr(f->frames[frames_before], "\"method\":\"initialize\"") != NULL,
              "session-expired re-sent initialize (frame: %s)",
              f->nframes > frames_before ? f->frames[frames_before] : "(none)");
        CHECK(edc_mcp_client_state(c) == EDC_MCP_CLIENT_INITIALIZING, "state INITIALIZING after expiry");
        /* Complete the new handshake: init reply -> initialized + tools/list, then list reply. */
        int64_t init_id = 0;
        {
            cJSON *sent = cJSON_Parse(f->frames[frames_before]);
            cJSON *idn = sent ? cJSON_GetObjectItem(sent, "id") : NULL;
            if (cJSON_IsNumber(idn)) init_id = (int64_t)idn->valuedouble;
            if (sent) cJSON_Delete(sent);
        }
        edc_mcp_transport_inject_reply_for_test(t, reply_with_result(init_id, "{\"protocolVersion\":\"2025-06-18\"}"));
        for (int i = 0; i < 3; i++) uv_run(&loop, UV_RUN_NOWAIT);
        CHECK(edc_mcp_client_state(c) == EDC_MCP_CLIENT_READY, "state READY after re-initialize");
        /* Find the tools/list frame sent after initialize and answer it. */
        int list_frame = -1;
        for (int i = frames_before + 1; i < f->nframes; i++)
            if (strstr(f->frames[i], "\"method\":\"tools/list\"") != NULL) { list_frame = i; break; }
        CHECK(list_frame >= 0, "tools/list re-sent after re-initialize");
        if (list_frame >= 0)
        {
            cJSON *sent = cJSON_Parse(f->frames[list_frame]);
            cJSON *idn = sent ? cJSON_GetObjectItem(sent, "id") : NULL;
            int64_t list_id = cJSON_IsNumber(idn) ? (int64_t)idn->valuedouble : -1;
            if (sent) cJSON_Delete(sent);
            edc_mcp_transport_inject_reply_for_test(
                t, reply_with_result(list_id, "{\"tools\":[{\"name\":\"fresh\"}]}"));
            for (int i = 0; i < 3; i++) uv_run(&loop, UV_RUN_NOWAIT);
            CHECK(o.tools_calls == tools_before + 1, "fresh tool list published after re-initialize (got %d)",
                  o.tools_calls);
        }
        /* A fresh tools/call now works again: session is usable, not stuck. */
        int ready_frames = f->nframes;
        edc_mcp_client_call(c, 400, "search", NULL);
        CHECK(f->nframes == ready_frames + 1 && strstr(f->frames[ready_frames], "tools/call") != NULL,
              "tools/call works after session recovery");
    }

    edc_mcp_client_free(c);
    edc_mcp_transport_free(t);
    for (int i = 0; i < 20; i++) uv_run(&loop, UV_RUN_NOWAIT);
    uv_loop_close(&loop);

    printf("\n=== %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
