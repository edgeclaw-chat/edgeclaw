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

extern struct edc_mcp_registry *edc_mcp_registry_new(struct uv_loop_s *loop, struct edc_config *conf,
                                                     struct edc_toolbox *tb, struct edc_scheduler *sched,
                                                     const char *cacert);
extern void edc_mcp_registry_free(struct edc_mcp_registry *r);

extern int edc_mcp_registry_attach_project(struct edc_mcp_registry *r, const char *workdir, unsigned tool_bits);
extern int edc_mcp_registry_attach_project_keys(struct edc_mcp_registry *r, const char *workdir,
                                                const char *const *keys);
extern int edc_mcp_registry_detach_project(struct edc_mcp_registry *r, const char *workdir);

extern void edc_mcp_registry_reconnect(struct edc_mcp_registry *r, const char *name);
extern void edc_mcp_registry_set_enabled(struct edc_mcp_registry *r, const char *name, bool enabled);

extern sds edc_mcp_registry_status(struct edc_mcp_registry *r);

extern int edc_mcp_registry_server_count(struct edc_mcp_registry *r);

extern void edc_mcp_registry_set_global(struct edc_mcp_registry *r);
extern struct edc_mcp_registry *edc_mcp_registry_global(void);

extern int edc_mcp_registry_reconnect_count(struct edc_mcp_registry *r);

extern void edc_mcp_registry_refresh_for_test(struct edc_mcp_registry *r, const char *name);

extern void edc_mcp_backfill_for_test(struct edc_mcp_registry *r, struct cJSON *added);

#endif
