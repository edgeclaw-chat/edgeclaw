/* Regression for the process-global caches that valgrind reported as leaked at exit:
 *
 *  ③ g_wire_dropped (edc_llm_actor.c) -- sds scratch for "dropped store-only key" notes;
 *  ④ warned_keys[] (edc_https_client.c) -- sds dedup table for once-per-host warnings.
 *
 * Neither cache is owned by a per-request or per-client object, so nothing in normal
 * teardown freed them. Both now expose an idempotent *_global_cleanup() and register an
 * atexit fallback for paths that never build a client/actor. This test asserts:
 *
 *  - calling the cleanup repeatedly is harmless (idempotence) -- it must not double-free;
 *  - freeing a client does NOT clear the HTTPS warning dedup table (a client is not the
 *    owner of process-global state; clearing it there made "warn once per host" re-fire).
 *    That second assertion is pinned by capturing the warning log across two clients.
 */

#include "edc_actor.h"
#include "edc_config.h"
#include "edc_https_client.h"
#include "edc_llm_actor.h"
#include "log.h"
#include "sds.h"

#include <stdio.h>
#include <string.h>

static int g_failed = 0;
static int g_passed = 0;
#define CHECK(cond, msg)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (cond)                                                                                                      \
            g_passed++;                                                                                                \
        else                                                                                                           \
        {                                                                                                              \
            fprintf(stderr, "FAIL: %s\n", msg);                                                                        \
            g_failed++;                                                                                                \
        }                                                                                                              \
    } while (0)

/* Capture warnings so "once per host" can be counted across clients. */
static char g_log[8192];
static void capture_log(log_Event *ev)
{
    size_t used = strlen(g_log);
    if (used + 1 >= sizeof(g_log))
        return;
    /* Capture only the formatted message, not the log.c prefix: the test needs the count
     * of plaintext-warning lines, which a prefix would not affect but a filter would. */
    vsnprintf(g_log + used, sizeof(g_log) - used, ev->fmt, ev->ap);
}

static void on_event(struct edc_https_request *req, int ev, void *data)
{
    (void)req;
    (void)ev;
    (void)data;
}

static void test_https_cleanup_idempotent(void)
{
    /* Even with no warning ever recorded, cleanup must be safe to call any number of times
     * (atexit calls it after an explicit teardown call). A double free here would abort. */
    edc_https_client_global_cleanup();
    edc_https_client_global_cleanup();
    edc_https_client_global_cleanup();
    CHECK(true, "edc_https_client_global_cleanup is idempotent");
}

static void test_llm_cleanup_idempotent(void)
{
    edc_llm_actor_global_cleanup();
    edc_llm_actor_global_cleanup();
    edc_llm_actor_global_cleanup();
    CHECK(true, "edc_llm_actor_global_cleanup is idempotent");
}

static void test_warn_dedup_survives_client_free(void)
{
    memset(g_log, 0, sizeof(g_log));
    log_add_callback(capture_log, NULL, LOG_TRACE);

    char url[128];
    snprintf(url, sizeof(url), "http://198.51.100.7:1/mcp");

    /* First client: the plaintext warning fires once. */
    struct edc_https_client *a = edc_https_client_new(NULL);
    CHECK(a != NULL, "first client created");
    if (a)
    {
        edc_https_client_connect(a, url, on_event, NULL);
        edc_https_client_free(a);
    }
    const char *first = strstr(g_log, "plaintext http:// to non-loopback host");
    CHECK(first != NULL, "the first client emitted the plaintext warning");

    /* Second client, same host: the dedup table must REMEMBER the host. Clearing it in
     * edc_https_client_free() (an early wrong fix) made this warn a second time. */
    size_t before = strlen(g_log);
    struct edc_https_client *b = edc_https_client_new(NULL);
    CHECK(b != NULL, "second client created");
    if (b)
    {
        edc_https_client_connect(b, url, on_event, NULL);
        edc_https_client_free(b);
    }
    CHECK(strlen(g_log) == before, "freeing a client does not reset the process-global warning dedup table");

    /* Now the process-exit cleanup is allowed to forget it. */
    edc_https_client_global_cleanup();
}

int main(void)
{
    test_https_cleanup_idempotent();
    test_llm_cleanup_idempotent();
    test_warn_dedup_survives_client_free();
    fprintf(stderr, "=== %d passed, %d failed ===\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
