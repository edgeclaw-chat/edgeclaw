/* Project-format adapters: each third-party tool's config normalised to EdgeClaw's server cfg.
 *
 * What this pins down:
 *   - pi/claude mcpServers with timeout (seconds) -> timeout_ms;
 *   - opencode JSONC with comments, mcp section, command array + type/disabled;
 *   - missing file = no error + NULL; malformed = error. */
#include "edc_mcp_config.h"
#include "edc_mcp_project_parse.h"
#include "edc_project_config.h"
#include "edc_error.h"
#include "test_fs_util.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static int g_passed = 0;
static int g_failed = 0;

#define CHECK(cond, msg)                                                                               \
    do                                                                                                 \
    {                                                                                                  \
        if (cond)                                                                                      \
            g_passed++;                                                                                \
        else                                                                                           \
        {                                                                                              \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);                             \
            g_failed++;                                                                                \
        }                                                                                              \
    } while (0)

static void write_file(const char *path, const char *body)
{
    FILE *f = fopen(path, "wb");
    if (f)
    {
        fputs(body, f);
        fclose(f);
    }
}

int main(void)
{
    char tmpl[1024];
    char *root = mkdtemp(test_tmp_template(tmpl, sizeof(tmpl), "ec-mcp-proj-parse"));
    CHECK(root != NULL, "scratch dir created");
    if (!root)
        return 1;

    EdcError *error = NULL;

    /* Missing file: no config, no error. */
    CHECK(edc_mcp_project_load(root, EDC_PROJECT_PI, &error) == NULL, "missing pi config -> NULL");
    CHECK(error == NULL, "missing config is not an error");

    /* pi: mcpServers + command array + timeout in seconds. */
    char pi_dir[1200], pi_cfg[1250];
    snprintf(pi_dir, sizeof pi_dir, "%s/.pi", root);
    test_mkdir_p(pi_dir);
    snprintf(pi_cfg, sizeof pi_cfg, "%s/mcp.json", pi_dir);
    write_file(pi_cfg,
               "{\"mcpServers\":{\"srv\":{\"command\":\"node\",\"args\":[\"s.js\"],\"timeout\":30}}}");
    struct edc_mcp_config *cfg = edc_mcp_project_load(root, EDC_PROJECT_PI, &error);
    CHECK(cfg != NULL && cfg->count == 1, "pi config parsed into one server");
    if (cfg && cfg->count == 1)
    {
        CHECK(strcmp(cfg->servers[0].name, "srv") == 0, "pi server name");
        CHECK(cfg->servers[0].transport == EDC_MCP_TRANSPORT_STDIO, "pi stdio transport");
        CHECK(cfg->servers[0].timeout_ms == 30000, "pi timeout seconds -> ms (30000)");
    }
    if (cfg)
        edc_mcp_config_free(cfg);

    /* claude: project-root .mcp.json + url http server. */
    char claude_cfg[1200];
    snprintf(claude_cfg, sizeof claude_cfg, "%s/.mcp.json", root);
    write_file(claude_cfg, "{\"mcpServers\":{\"remote\":{\"url\":\"https://example.test/mcp\"}}}");
    cfg = edc_mcp_project_load(root, EDC_PROJECT_CLAUDE, &error);
    CHECK(cfg != NULL && cfg->count == 1, "claude .mcp.json parsed");
    if (cfg && cfg->count == 1)
    {
        CHECK(cfg->servers[0].transport == EDC_MCP_TRANSPORT_HTTP, "claude http transport");
        CHECK(strcmp(cfg->servers[0].url, "https://example.test/mcp") == 0, "claude url");
    }
    if (cfg)
        edc_mcp_config_free(cfg);

    /* opencode: JSONC with comments, mcp section, command array, disabled flag. */
    char oc_dir[1200], oc_cfg[1250];
    snprintf(oc_dir, sizeof oc_dir, "%s/.opencode", root);
    test_mkdir_p(oc_dir);
    snprintf(oc_cfg, sizeof oc_cfg, "%s/opencode.jsonc", oc_dir);
    write_file(oc_cfg,
               "{\n"
               "  // a line comment\n"
               "  \"mcp\": {\n"
               "    \"local\": { \"type\": \"local\", \"command\": [\"python3\", \"srv.py\"], "
               "\"timeout\": 20 },\n"
               "    \"off\": { \"type\": \"local\", \"command\": [\"python3\"], \"disabled\": true }\n"
               "  } /* block comment */\n"
               "}");
    error = NULL;
    cfg = edc_mcp_project_load(root, EDC_PROJECT_OPENCODE, &error);
    CHECK(cfg != NULL && cfg->count == 2, "opencode JSONC parsed with two servers");
    if (cfg && cfg->count == 2)
    {
        CHECK(strcmp(cfg->servers[0].name, "local") == 0 || strcmp(cfg->servers[1].name, "local") == 0,
              "opencode local server present");
        int li = strcmp(cfg->servers[0].name, "local") == 0 ? 0 : 1;
        CHECK(cfg->servers[li].enabled, "opencode local server enabled");
        CHECK(cfg->servers[li].transport == EDC_MCP_TRANSPORT_STDIO, "opencode type:local -> stdio");
        CHECK(cfg->servers[li].timeout_ms == 20000, "opencode timeout seconds -> ms");
        int oi = 1 - li;
        CHECK(!cfg->servers[oi].enabled, "opencode disabled:true -> enabled false");
    }
    if (cfg)
        edc_mcp_config_free(cfg);

    /* Malformed config: error is set. */
    snprintf(pi_cfg, sizeof pi_cfg, "%s/.pi/mcp.json", root);
    write_file(pi_cfg, "{ not json");
    error = NULL;
    cfg = edc_mcp_project_load(root, EDC_PROJECT_PI, &error);
    CHECK(cfg == NULL && error != NULL, "malformed config -> NULL + error");
    if (error)
        edc_error_free(error);

    test_rm_rf(root);
    printf("\n=== %d passed, %d failed ===\n", g_passed, g_failed);
    return g_failed > 0 ? 1 : 0;
}
