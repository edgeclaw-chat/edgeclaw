#ifndef __EDC_MCP_REGISTRY_H__
#define __EDC_MCP_REGISTRY_H__

#include "sds.h"
#include <stdbool.h>
#include <stdint.h>

struct edc_toolbox;
struct edc_config;
struct edc_scheduler;
struct uv_loop_s;
struct edc_mcp_registry;
struct cJSON;

/* Create the registry and start all enabled servers from <edc_home>/mcp.json. Runs on the
 * runner thread. |loop| is the runner loop; |sched| is used for foreach_task tool-set backfill;
 * |cacert| is the CA bundle path for HTTPS servers (may be NULL). A missing/invalid mcp.json
 * yields an empty, healthy registry (the error is logged, never fatal). */
extern struct edc_mcp_registry *edc_mcp_registry_new(struct uv_loop_s *loop, struct edc_config *conf,
                                                     struct edc_toolbox *tb, struct edc_scheduler *sched,
                                                     const char *cacert);
extern void edc_mcp_registry_free(struct edc_mcp_registry *r);

/* Project-level servers for a session's workdir, installed only after the user opted in.
 * attach parses <workdir>/.edgeclaw/mcp.json, connects its servers and registers their tools;
 * detach tears them all down. Both run on the runner thread and return the number of servers
 * attached/removed. tool_bits selects which project formats to load (only the edgeclaw bit is
 * wired so far). */
extern int edc_mcp_registry_attach_project(struct edc_mcp_registry *r, const char *workdir, unsigned tool_bits);
/* Attach only the named servers. |keys| is a NULL-terminated list of "tool/name" keys (may be
 * NULL/empty = attach nothing). Returns the number attached. */
extern int edc_mcp_registry_attach_project_keys(struct edc_mcp_registry *r, const char *workdir,
                                                const char *const *keys);
extern int edc_mcp_registry_detach_project(struct edc_mcp_registry *r, const char *workdir);

/* Manual controls from /mcp. All on the runner thread. */
extern void edc_mcp_registry_reconnect(struct edc_mcp_registry *r, const char *name);
extern void edc_mcp_registry_set_enabled(struct edc_mcp_registry *r, const char *name, bool enabled);

/* A compact status listing for the /mcp panel (owned sds, one line per server). */
extern sds edc_mcp_registry_status(struct edc_mcp_registry *r);

/* Number of configured / connected servers (for tests and the panel). */
extern int edc_mcp_registry_server_count(struct edc_mcp_registry *r);

/* Process-singleton registration slot (mirrors g_toolbox_actor): the app sets this when the
 * registry is built and clears it at teardown; the /mcp command reads it. */
extern void edc_mcp_registry_set_global(struct edc_mcp_registry *r);
extern struct edc_mcp_registry *edc_mcp_registry_global(void);

/* Number of automatic reconnect attempts so far (for tests and the /mcp panel). */
extern int edc_mcp_registry_reconnect_count(struct edc_mcp_registry *r);

/* Test hook: run one server's tools/list refresh now, i.e. what the 60-second periodic timer
 * does on its own. Exists because that timer is the only thing that exercises the
 * "identical tool set must be a no-op" path, and a test cannot wait a minute for it. */
extern void edc_mcp_registry_refresh_for_test(struct edc_mcp_registry *r, const char *name);

/* Test hook: run the group back-fill directly with a caller-supplied "added" array. The real
 * path only reaches it through a tools/list that changed, which makes the per-group
 * deduplication awkward to pin down (it needs a group holding several loaded tasks). */
extern void edc_mcp_backfill_for_test(struct edc_mcp_registry *r, struct cJSON *added);

#endif /* __EDC_MCP_REGISTRY_H__ */
