#include "edc_mcp_registry.h"
#include "edc_mcp_config.h"
#include "edc_mcp_project_parse.h"
#include "edc_project_config.h"
#include "edc_mcp_client.h"
#include "edc_mcp_jsonrpc.h"
#include "edc_mcp_transport.h"
#include "edc_toolbox.h"
#include "edc_tools.h"
#include "edc_toolset.h"
#include "edc_config.h"
#include "edc_file_utils.h"
#include "edc_sandbox.h"
#include "edc_scheduler.h"
#include "edc_session_manager.h"
#include "edc_task.h"
#include "edc_task_group.h"
#include "edc_compat.h"
#include "edc_error.h"
#include "edc_path.h"
#include "log.h"
#include "sds.h"
#include "uv.h"
#include <stdlib.h>
#include <string.h>

static struct edc_mcp_registry *g_mcp_registry = NULL;

void edc_mcp_registry_set_global(struct edc_mcp_registry *r) { g_mcp_registry = r; }
struct edc_mcp_registry *edc_mcp_registry_global(void) { return g_mcp_registry; }

static void edc_mcp_backfill_groups(struct edc_scheduler *sched, cJSON *added,
                                    struct edc_mcp_registry *r);

struct pending_call
{
    int64_t id;
    struct edc_toolbox_call_ctx *ctx;
    void (*callback)(struct edc_toolbox_call_ctx *, sds, EdcError *);
    struct pending_call *next;
};

struct mcp_tool_priv
{
    struct mcp_server *server;
    sds remote_name;
};

struct project_cfg_holder
{
    sds owner;
    unsigned tool_bit;
    struct edc_mcp_config *cfg;
    struct project_cfg_holder *next;
};

struct mcp_server
{
    struct edc_mcp_server_cfg *cfg;
    sds owner;
    struct edc_mcp_transport *transport;
    struct edc_mcp_client *client;
    enum edc_mcp_client_state state;
    sds label;
    struct edc_mcp_registry *registry;
    sds *registered;
    int n_registered;
    sds tool_sig;
    uv_timer_t retry_timer;
    int retry_count;
    struct mcp_server *next;
};

static void start_server(struct mcp_server *s);

static void mcp_tool_priv_free(void *p)
{
    struct mcp_tool_priv *priv = p;
    if (!priv) return;
    sdsfree(priv->remote_name);
    free(priv);
}

struct edc_mcp_registry
{
    struct edc_config *conf;
    struct edc_toolbox *tb;
    struct edc_scheduler *sched;
    uv_loop_t *loop;
    sds cacert;
    int64_t next_call_id;
    struct pending_call *calls;
    struct mcp_server *servers;
    int server_count;
    struct edc_mcp_config *cfg;
    struct project_cfg_holder *project_cfgs;
    int reconnect_count;
    bool closing;
};

static struct pending_call *call_find(struct edc_mcp_registry *r, int64_t id)
{
    for (struct pending_call *p = r->calls; p; p = p->next)
        if (p->id == id) return p;
    return NULL;
}
static void call_remove_free(struct edc_mcp_registry *r, struct pending_call *p)
{
    struct pending_call **pp = &r->calls;
    while (*pp && *pp != p) pp = &(*pp)->next;
    if (*pp == p) *pp = p->next;
    free(p);
}

static sds make_tool_name(const char *server, const char *tool)
{
    sds name = sdscatprintf(sdsempty(), "mcp__%s__%s", server, tool);
    for (size_t i = 0; i < sdslen(name); i++)
    {
        unsigned char c = (unsigned char)name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_'))
            name[i] = '_';
    }
    if (sdslen(name) <= 64)
        return name;
    uint64_t h = 1469598103934665603ULL;
    for (const char *p = server; *p; p++) { h ^= (unsigned char)*p; h *= 1099511628211ULL; }
    h ^= 0; for (const char *p = tool; *p; p++) { h ^= (unsigned char)*p; h *= 1099511628211ULL; }
    char suffix[16];
    snprintf(suffix, sizeof(suffix), "_%08llx", (unsigned long long)(h & 0xffffffffULL));
    sdsrange(name, 0, (ssize_t)(64 - strlen(suffix) - 1));
    name = sdscat(name, suffix);
    return name;
}

static void mcp_tool_exec(struct edc_toolbox_call_ctx *ctx, struct edc_tool *tool, cJSON *args,
                          void (*callback)(struct edc_toolbox_call_ctx *, sds, EdcError *))
{
    struct mcp_tool_priv *priv = (struct mcp_tool_priv *)tool->priv;
    bool ready = priv && priv->server && priv->server->client &&
                 edc_mcp_client_state(priv->server->client) == EDC_MCP_CLIENT_READY;
    if (!ready)
    {
        EdcError *err = NULL;
        edc_error_set(&err, EDC_ERR_FAILED, "MCP server '%s' is not connected",
                      priv && priv->server ? priv->server->cfg->name : "?");
        callback(ctx, NULL, err);
        return;
    }
    struct edc_mcp_registry *r = priv->server->registry;
    int64_t id = ++r->next_call_id;

    struct pending_call *p = calloc(1, sizeof(*p));
    p->id = id;
    p->ctx = ctx;
    p->callback = callback;
    p->next = r->calls;
    r->calls = p;
    edc_mcp_client_call(priv->server->client, id, priv->remote_name, args);
}

static void mcp_tool_abort(struct edc_toolbox_call_ctx *ctx)
{
    struct edc_tool *tool = ctx->tool;
    struct mcp_tool_priv *priv = tool ? (struct mcp_tool_priv *)tool->priv : NULL;
    if (!priv || !priv->server)
        return;
    struct edc_mcp_registry *r = priv->server->registry;
    for (struct pending_call *p = r->calls; p; p = p->next)
    {
        if (p->ctx == ctx)
        {
            int64_t id = p->id;
            call_remove_free(r, p);
            if (priv->server->client)
                edc_mcp_client_cancel(priv->server->client, id);
            break;
        }
    }
}

static int cmp_str_ptr(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static sds tool_set_signature(struct edc_mcp_tool_list *list)
{
    if (!list || list->count <= 0)
        return sdsempty();
    char **parts = calloc((size_t)list->count, sizeof(*parts));
    if (!parts)
        return sdsempty();
    for (int i = 0; i < list->count; i++)
    {
        struct edc_mcp_tool_def *d = &list->tools[i];
        char *schema = d->input_schema ? cJSON_PrintUnformatted(d->input_schema) : NULL;
        parts[i] = sdscatprintf(sdsempty(), "%s\x1f%s\x1f%s", d->name ? d->name : "",
                                d->description ? d->description : "", schema ? schema : "");
        if (schema)
            cJSON_free(schema);
    }
    qsort(parts, (size_t)list->count, sizeof(*parts), cmp_str_ptr);
    sds sig = sdsempty();
    for (int i = 0; i < list->count; i++)
    {
        sig = sdscatsds(sig, parts[i]);
        sig = sdscat(sig, "\x1e");
        sdsfree(parts[i]);
    }
    free(parts);
    return sig;
}

static void on_tools(void *ctx, struct edc_mcp_client *client, struct edc_mcp_tool_list *list)
{
    struct mcp_server *s = (struct mcp_server *)ctx;
    struct edc_mcp_registry *r = s->registry;
    const char *server_name = s->cfg->name;

    sds sig = tool_set_signature(list);
    if (s->tool_sig && strcmp(s->tool_sig, sig) == 0)
    {
        sdsfree(sig);
        return;
    }
    sdsfree(s->tool_sig);
    s->tool_sig = sig;

    for (int i = 0; i < s->n_registered; i++)
        edc_toolbox_unregister(r->tb, s->registered[i]);
    for (int i = 0; i < s->n_registered; i++) sdsfree(s->registered[i]);
    free(s->registered);
    s->registered = NULL;
    s->n_registered = 0;

    cJSON *added = cJSON_CreateArray();
    const char **removed = NULL;
    for (int i = 0; i < list->count; i++)
    {
        struct edc_mcp_tool_def *d = &list->tools[i];
        sds full_name = make_tool_name(server_name, d->name);
        struct edc_tool *tool = edc_tool_new(full_name, d->description, NULL, mcp_tool_exec);
        edc_tool_set_snippet(tool, d->description);
        if (s->owner)
            edc_tool_set_owner(tool, s->owner);
        edc_tool_set_keep_full_output(tool, true);
        edc_tool_set_abort(tool, mcp_tool_abort);
        struct mcp_tool_priv *priv = calloc(1, sizeof(*priv));
        priv->server = s;
        priv->remote_name = sdsdup(d->name);
        tool->priv = priv;
        tool->priv_free_fn = mcp_tool_priv_free;
        if (d->input_schema)
            edc_tool_set_raw_schema(tool, cJSON_Duplicate(d->input_schema, 1));
        edc_tool_set_exposure(tool, s->cfg->exposure == EDC_MCP_EXPOSURE_DIRECT
                                       ? EDC_TOOL_EXPOSURE_DIRECT : EDC_TOOL_EXPOSURE_DEFERRED);
        edc_tool_set_searchable(tool, s->cfg->exposure != EDC_MCP_EXPOSURE_DIRECT);
        edc_toolbox_register(r->tb, tool);
        cJSON_AddItemToArray(added, edc_tool_to_schema(tool));
        s->registered = realloc(s->registered, (size_t)(s->n_registered + 1) * sizeof(sds));
        s->registered[s->n_registered++] = sdsdup(full_name);
        sdsfree(full_name);
    }

    if (r->sched && r->sched->sessions)
        edc_mcp_backfill_groups(r->sched, added, r);
    if (added) cJSON_Delete(added);
    (void)removed;
}

static void on_call(void *ctx, int64_t id, cJSON *result, const char *error)
{
    struct mcp_server *s = (struct mcp_server *)ctx;
    struct edc_mcp_registry *r = s->registry;
    struct pending_call *p = call_find(r, id);
    if (!p)
        return;
    if (error || !result)
    {
        EdcError *err = NULL;
        edc_error_set(&err, EDC_ERR_FAILED, "MCP tools/call failed: %s", error ? error : "no result");
        p->callback(p->ctx, NULL, err);
    }
    else
    {
        bool is_error = false;
        sds text = edc_mcp_jsonrpc_content_to_text(result, &is_error);
        if (is_error)
        {
            EdcError *err = NULL;
            edc_error_set(&err, EDC_ERR_FAILED, "MCP tool error: %s", text);
            p->callback(p->ctx, NULL, err);
            sdsfree(text);
        }
        else
            p->callback(p->ctx, text, NULL);
    }
    call_remove_free(r, p);
}

static struct edc_toolbox *backfill_tb = NULL;

struct backfill_ctx
{
    cJSON *added;
    struct edc_task_group **seen;
    size_t n_seen;
};

static void backfill_visit(void *p, struct edc_task *task)
{
    struct backfill_ctx *bc = p;
    struct edc_task_group *g = task ? task->group : NULL;
    if (!g || !g->tools_decl)
        return;
    for (size_t i = 0; i < bc->n_seen; i++)
        if (bc->seen[i] == g)
            return;
    struct edc_task_group **grown = realloc(bc->seen, (bc->n_seen + 1) * sizeof(*grown));
    if (!grown)
        return;
    bc->seen = grown;
    bc->seen[bc->n_seen++] = g;
    edc_toolset_note_change(backfill_tb, g, bc->added, NULL, 0, "mcp tools connected");
}

static void edc_mcp_backfill_groups(struct edc_scheduler *sched, cJSON *added, struct edc_mcp_registry *r)
{
    if (!sched || !added)
        return;
    struct backfill_ctx bc = { added, NULL, 0 };
    backfill_tb = r->tb;
    edc_session_manager_foreach_task(sched->sessions, backfill_visit, &bc);
    backfill_tb = NULL;
    free(bc.seen);
}

static void unregister_server_tools(struct mcp_server *s)
{
    struct edc_mcp_registry *r = s->registry;
    for (int i = 0; i < s->n_registered; i++)
        edc_toolbox_unregister(r->tb, s->registered[i]);
    for (int i = 0; i < s->n_registered; i++) sdsfree(s->registered[i]);
    free(s->registered);
    s->registered = NULL;
    s->n_registered = 0;
    if (s->tool_sig)
    {
        sdsfree(s->tool_sig);
        s->tool_sig = NULL;
    }
}

static void on_retry_timer(uv_timer_t *timer)
{
    struct mcp_server *s = (struct mcp_server *)timer->data;
    if (s->registry->closing || !s->cfg->enabled)
        return;
    s->registry->reconnect_count++;
    log_debug("mcp: reconnecting '%s' (attempt %d)", s->cfg->name, s->retry_count + 1);
    start_server(s);
}

static void on_server_disconnect(void *ctx, const char *reason)
{
    struct mcp_server *s = (struct mcp_server *)ctx;
    if (s->registry->closing)
        return;
    log_warn("mcp: server '%s' disconnected: %s", s->cfg->name, reason ? reason : "?");
    unregister_server_tools(s);
    s->retry_count++;
    int delay_ms = 1000;
    for (int i = 1; i < s->retry_count && delay_ms < 60000; i++) delay_ms *= 2;
    if (delay_ms > 60000) delay_ms = 60000;
    uv_timer_start(&s->retry_timer, on_retry_timer, (uint64_t)delay_ms, 0);
}

static void start_server(struct mcp_server *s)
{
    struct edc_mcp_registry *r = s->registry;
    struct edc_mcp_server_cfg *cfg = s->cfg;
    if (s->client)
    {
        edc_mcp_client_set_disconnect_cb(s->client, NULL, NULL);
        edc_mcp_client_free(s->client);
        s->client = NULL;
    }
    if (s->transport)
    {
        edc_mcp_transport_free(s->transport);
        s->transport = NULL;
    }
    unregister_server_tools(s);
    uv_timer_stop(&s->retry_timer);

    struct edc_mcp_transport *t = NULL;
    if (cfg->transport == EDC_MCP_TRANSPORT_HTTP)
    {
        t = edc_mcp_transport_http_new(r->loop, r->cacert, cfg->url, cfg->headers, cfg->timeout_ms,
                                       NULL, NULL, s);
    }
    else
    {
        const char *cwd = edc_scheduler_task_workdir(NULL);
        if (!cwd && r->conf)
            cwd = edc_sandbox_get_root(r->conf);
        t = edc_mcp_transport_stdio_new(r->loop, cfg->command, cfg->args, cfg->env, cwd,
                                        cfg->timeout_ms, r->conf, NULL, NULL, s);
    }
    if (!t)
    {
        s->state = EDC_MCP_CLIENT_FAILED;
        return;
    }
    s->transport = t;
    s->client = edc_mcp_client_new(t, "2025-06-18", on_tools, on_call, s);
    edc_mcp_client_set_disconnect_cb(s->client, on_server_disconnect, s);
    edc_mcp_client_start(s->client);
    s->state = edc_mcp_client_state(s->client);
    s->retry_count = 0;
}

struct edc_mcp_registry *edc_mcp_registry_new(uv_loop_t *loop, struct edc_config *conf,
                                              struct edc_toolbox *tb, struct edc_scheduler *sched,
                                              const char *cacert)
{
    if (!conf || !conf->mcp_enabled)
    {
        log_info("mcp: disabled (config mcp.enabled or no config)");
        return NULL;
    }
    sds edc_home = edc_config_resolve_bc_home();
    EdcError *error = NULL;
    struct edc_mcp_config *cfg = edc_mcp_config_load(edc_home, &error);
    if (error)
    {
        log_warn("mcp: %s", error->message);
        edc_error_free(error);
    }
    sdsfree(edc_home);

    struct edc_mcp_registry *r = calloc(1, sizeof(*r));
    if (!r)
    {
        if (cfg) edc_mcp_config_free(cfg);
        return NULL;
    }
    r->conf = conf;
    r->tb = tb;
    r->sched = sched;
    r->loop = loop;
    r->cacert = cacert ? sdsnew(cacert) : NULL;
    if (!cfg)
        return r;

    for (int i = 0; i < cfg->count; i++)
    {
        struct edc_mcp_server_cfg *sc = &cfg->servers[i];
        if (!sc->enabled)
            continue;
        struct mcp_server *s = calloc(1, sizeof(*s));
        s->cfg = sc;
        s->registry = r;
        s->retry_timer.data = s;
        uv_timer_init(r->loop, &s->retry_timer);
        s->label = sdscatprintf(sdsempty(), "%s (%s)", sc->name,
                                sc->transport == EDC_MCP_TRANSPORT_HTTP ? "http" : "stdio");
        log_info("mcp: configuring server %s (%s)", sc->name, s->label);
        s->next = r->servers;
        r->servers = s;
        r->server_count++;
    }
    r->cfg = cfg;

    for (struct mcp_server *s = r->servers; s; s = s->next)
        start_server(s);
    return r;
}

static void server_timer_closed(uv_handle_t *handle)
{
    struct mcp_server *s = (struct mcp_server *)handle->data;
    free(s);
}

static bool drop_user_server(struct edc_mcp_registry *r, const char *name)
{
    struct mcp_server **pp = &r->servers;
    while (*pp)
    {
        struct mcp_server *s = *pp;
        if (!s->owner && s->cfg && strcmp(s->cfg->name, name) == 0)
        {
            *pp = s->next;
            uv_timer_stop(&s->retry_timer);
            unregister_server_tools(s);
            if (s->client)
            {
                edc_mcp_client_set_disconnect_cb(s->client, NULL, NULL);
                edc_mcp_client_free(s->client);
            }
            if (s->transport) edc_mcp_transport_free(s->transport);
            sdsfree(s->label);
            if (s->tool_sig) sdsfree(s->tool_sig);
            if (!uv_is_closing((uv_handle_t *)&s->retry_timer))
                uv_close((uv_handle_t *)&s->retry_timer, server_timer_closed);
            else
                free(s);
            r->server_count--;
            return true;
        }
        pp = &s->next;
    }
    return false;
}

static int attach_project_filtered(struct edc_mcp_registry *r, const char *owner, unsigned tool_bits,
                                   const char *const *key_filter)
{
    if (!r || !owner || !owner[0] || r->closing)
        return 0;
    int attached = 0;
    static const unsigned kBits[] = {EDC_PROJECT_EDGECLAW, EDC_PROJECT_PI, EDC_PROJECT_OPENCODE, EDC_PROJECT_CLAUDE};
    const char *tool_names[] = {"edgeclaw", "pi", "opencode", "claude"};
    for (size_t b = 0; b < sizeof(kBits) / sizeof(kBits[0]); b++)
    {
        if (!(tool_bits & kBits[b]))
            continue;
        EdcError *error = NULL;
        struct edc_mcp_config *cfg = edc_mcp_project_load(owner, kBits[b], &error);
        if (error)
        {
            log_warn("mcp: project config: %s", error->message);
            edc_error_free(error);
        }
        if (!cfg || cfg->count == 0)
        {
            if (cfg)
                edc_mcp_config_free(cfg);
            continue;
        }
        int n = 0;
        for (int i = 0; i < cfg->count; i++)
        {
            struct edc_mcp_server_cfg *sc = &cfg->servers[i];
            if (!sc->enabled)
                continue;
            sds key = sdscatprintf(sdsempty(), "%s/%s", tool_names[b], sc->name);
            bool wanted = true;
            if (key_filter)
            {
                wanted = false;
                for (const char *const *k = key_filter; *k; k++)
                    if (strcmp(*k, key) == 0)
                    {
                        wanted = true;
                        break;
                    }
            }
            sdsfree(key);
            if (!wanted)
                continue;
            drop_user_server(r, sc->name);
            struct mcp_server *s = calloc(1, sizeof(*s));
            s->cfg = sc;
            s->owner = sdsdup(owner);
            s->registry = r;
            s->retry_timer.data = s;
            uv_timer_init(r->loop, &s->retry_timer);
            s->label = sdscatprintf(sdsempty(), "%s (%s, project/%s)", sc->name,
                                    sc->transport == EDC_MCP_TRANSPORT_HTTP ? "http" : "stdio",
                                    tool_names[b]);
            s->next = r->servers;
            r->servers = s;
            r->server_count++;
            attached++;
            n++;
            start_server(s);
        }
        if (n > 0)
        {
            struct project_cfg_holder *h = calloc(1, sizeof(*h));
            h->owner = sdsdup(owner);
            h->tool_bit = kBits[b];
            h->cfg = cfg;
            h->next = r->project_cfgs;
            r->project_cfgs = h;
        }
        else
            edc_mcp_config_free(cfg);
    }
    return attached;
}

int edc_mcp_registry_attach_project(struct edc_mcp_registry *r, const char *workdir, unsigned tool_bits)
{
    sds owner = edc_path_norm(workdir);
    int n = attach_project_filtered(r, owner, tool_bits, NULL);
    sdsfree(owner);
    return n;
}

int edc_mcp_registry_attach_project_keys(struct edc_mcp_registry *r, const char *workdir,
                                         const char *const *keys)
{
    if (keys && !keys[0])
        return 0;
    sds owner = edc_path_norm(workdir);
    int n = attach_project_filtered(r, owner, ~0u, keys);
    sdsfree(owner);
    return n;
}

int edc_mcp_registry_detach_project(struct edc_mcp_registry *r, const char *workdir)
{
    if (!r || !workdir || !workdir[0])
        return 0;
    sds owner = edc_path_norm(workdir);
    int removed = 0;
    struct mcp_server **pp = &r->servers;
    while (*pp)
    {
        struct mcp_server *s = *pp;
        if (s->owner && strcmp(s->owner, owner) == 0)
        {
            *pp = s->next;
            uv_timer_stop(&s->retry_timer);
            unregister_server_tools(s);
            if (s->client)
            {
                edc_mcp_client_set_disconnect_cb(s->client, NULL, NULL);
                edc_mcp_client_free(s->client);
            }
            if (s->transport) edc_mcp_transport_free(s->transport);
            sdsfree(s->label);
            sdsfree(s->owner);
            if (s->tool_sig) sdsfree(s->tool_sig);
            if (!uv_is_closing((uv_handle_t *)&s->retry_timer))
                uv_close((uv_handle_t *)&s->retry_timer, server_timer_closed);
            else
                free(s);
            r->server_count--;
            removed++;
        }
        pp = &s->next;
    }
    struct project_cfg_holder **hp = &r->project_cfgs;
    while (*hp)
    {
        struct project_cfg_holder *h = *hp;
        if (strcmp(h->owner, owner) == 0)
        {
            *hp = h->next;
            edc_mcp_config_free(h->cfg);
            sdsfree(h->owner);
            free(h);
        }
        else
            hp = &h->next;
    }
    sdsfree(owner);
    return removed;
}

void edc_mcp_registry_free(struct edc_mcp_registry *r)
{
    if (!r)
        return;
    r->closing = true;
    while (r->calls)
    {
        struct pending_call *p = r->calls;
        r->calls = p->next;
        free(p);
    }
    for (struct mcp_server *s = r->servers; s;)
    {
        struct mcp_server *next = s->next;
        uv_timer_stop(&s->retry_timer);
        unregister_server_tools(s);
        if (s->client)
        {
            edc_mcp_client_set_disconnect_cb(s->client, NULL, NULL);
            edc_mcp_client_free(s->client);
        }
        if (s->transport) edc_mcp_transport_free(s->transport);
        sdsfree(s->label);
        sdsfree(s->owner);
        if (s->tool_sig) sdsfree(s->tool_sig);
        if (!uv_is_closing((uv_handle_t *)&s->retry_timer))
            uv_close((uv_handle_t *)&s->retry_timer, server_timer_closed);
        else
            free(s);
        s = next;
    }
    if (r->cfg) edc_mcp_config_free(r->cfg);
    while (r->project_cfgs)
    {
        struct project_cfg_holder *h = r->project_cfgs;
        r->project_cfgs = h->next;
        edc_mcp_config_free(h->cfg);
        sdsfree(h->owner);
        free(h);
    }
    if (r->cacert) sdsfree(r->cacert);
    free(r);
}

void edc_mcp_registry_reconnect(struct edc_mcp_registry *r, const char *name)
{
    if (!r) return;
    for (struct mcp_server *s = r->servers; s; s = s->next)
        if (strcmp(s->cfg->name, name) == 0)
        {
            start_server(s);
            return;
        }
}

void edc_mcp_registry_set_enabled(struct edc_mcp_registry *r, const char *name, bool enabled)
{
    if (!r) return;
    for (struct mcp_server *s = r->servers; s; s = s->next)
        if (strcmp(s->cfg->name, name) == 0)
        {
            s->cfg->enabled = enabled;
            if (!enabled)
            {
                uv_timer_stop(&s->retry_timer);
                unregister_server_tools(s);
                if (s->client)
                {
                    edc_mcp_client_set_disconnect_cb(s->client, NULL, NULL);
                    edc_mcp_client_free(s->client);
                }
                if (s->transport) edc_mcp_transport_free(s->transport);
                s->client = NULL;
                s->transport = NULL;
                s->state = EDC_MCP_CLIENT_DISCONNECTED;
            }
            else if (!s->transport)
                start_server(s);
            return;
        }
}

sds edc_mcp_registry_status(struct edc_mcp_registry *r)
{
    sds out = sdsempty();
    if (!r)
        return out;
    for (struct mcp_server *s = r->servers; s; s = s->next)
    {
        enum edc_mcp_client_state st = s->client ? edc_mcp_client_state(s->client)
                                                 : EDC_MCP_CLIENT_DISCONNECTED;
        const char *label = st == EDC_MCP_CLIENT_READY ? "READY"
                            : st == EDC_MCP_CLIENT_FAILED ? "FAILED"
                            : st == EDC_MCP_CLIENT_INITIALIZING ? "INIT" : "OFF";
        out = sdscatprintf(out, "- `%s`  %s  **%s**  (%d tools)\n", s->cfg->name,
                           s->cfg->transport == EDC_MCP_TRANSPORT_HTTP ? "http" : "stdio", label,
                           s->n_registered);
    }
    return out;
}

int edc_mcp_registry_server_count(struct edc_mcp_registry *r)
{
    return r ? r->server_count : 0;
}

int edc_mcp_registry_reconnect_count(struct edc_mcp_registry *r)
{
    return r ? r->reconnect_count : 0;
}

void edc_mcp_registry_refresh_for_test(struct edc_mcp_registry *r, const char *name)
{
    if (!r || !name)
        return;
    for (struct mcp_server *s = r->servers; s; s = s->next)
        if (strcmp(s->cfg->name, name) == 0)
        {
            if (s->client)
                edc_mcp_client_refresh_tools(s->client);
            return;
        }
}

void edc_mcp_backfill_for_test(struct edc_mcp_registry *r, struct cJSON *added)
{
    if (!r)
        return;
    edc_mcp_backfill_groups(r->sched, added, r);
}
