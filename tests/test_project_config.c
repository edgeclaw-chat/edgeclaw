/* Detection of project-level agent config: only stats paths, never parses or spawns.
 *
 * The security property under test: nothing is reported from a group/world-writable config file
 * (a hijack vector on shared machines), and detection is exact to the given workdir -- a parent
 * or child directory's config must not leak in. */
#include "edc_project_config.h"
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

static void touch(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (f)
    {
        fputs("{}", f);
        fclose(f);
    }
}

int main(void)
{
    char tmpl[1024];
    char *root = mkdtemp(test_tmp_template(tmpl, sizeof(tmpl), "ec-project-config"));
    CHECK(root != NULL, "scratch dir created");
    if (!root)
        return 1;

    char warn[512];

    /* Degenerate inputs. */
    CHECK(edc_project_config_detect(NULL, warn, sizeof warn) == 0, "a NULL workdir detects nothing");
    CHECK(edc_project_config_detect("", warn, sizeof warn) == 0, "an empty workdir detects nothing");
    CHECK(edc_project_config_detect(root, NULL, 0) == 0, "a NULL warn buffer is tolerated");
    {
        char json[512];
        CHECK(edc_project_decision_json(NULL, NULL, NULL, 0) == NULL, "decision JSON tolerates a NULL buffer");
        CHECK(edc_project_decision_json(NULL, NULL, json, sizeof json) == json, "decision JSON returns the buffer");
    }

    /* Empty directory: nothing. */
    CHECK(edc_project_config_detect(root, warn, sizeof warn) == 0, "an empty workdir detects nothing");
    CHECK(warn[0] == '\0', "no warning on an empty workdir");

    /* Each tool's signature path lights up its bit. */
    char p[2048];
    snprintf(p, sizeof p, "%s/.edgeclaw", root);
    test_mkdir_p(p);
    snprintf(p, sizeof p, "%s/.edgeclaw/mcp.json", root);
    touch(p);
    CHECK(edc_project_config_detect(root, warn, sizeof warn) == EDC_PROJECT_EDGECLAW,
          "edgeclaw mcp.json is detected");

    snprintf(p, sizeof p, "%s/.pi", root);
    test_mkdir_p(p);
    snprintf(p, sizeof p, "%s/.pi/extensions", root);
    test_mkdir_p(p);
    CHECK(edc_project_config_detect(root, warn, sizeof warn) == (EDC_PROJECT_EDGECLAW | EDC_PROJECT_PI),
          "a pi extensions dir is detected alongside edgeclaw");

    snprintf(p, sizeof p, "%s/opencode.jsonc", root);
    touch(p);
    CHECK(edc_project_config_detect(root, warn, sizeof warn) & EDC_PROJECT_OPENCODE,
          "an opencode root config file is detected");

    snprintf(p, sizeof p, "%s/.mcp.json", root);
    touch(p);
    CHECK(edc_project_config_detect(root, warn, sizeof warn) & EDC_PROJECT_CLAUDE,
          "a claude-code .mcp.json is detected");

    CHECK(edc_project_config_detect(root, warn, sizeof warn) ==
              (EDC_PROJECT_EDGECLAW | EDC_PROJECT_PI | EDC_PROJECT_OPENCODE | EDC_PROJECT_CLAUDE),
          "all four tools detected at once");

    /* Tool names are stable JSON keys. */
    CHECK(strcmp(edc_project_tool_name(EDC_PROJECT_EDGECLAW), "edgeclaw") == 0, "edgeclaw key");
    CHECK(strcmp(edc_project_tool_name(EDC_PROJECT_PI), "pi") == 0, "pi key");
    CHECK(strcmp(edc_project_tool_name(EDC_PROJECT_OPENCODE), "opencode") == 0, "opencode key");
    CHECK(strcmp(edc_project_tool_name(EDC_PROJECT_CLAUDE), "claude") == 0, "claude key");
    CHECK(edc_project_tool_name(1u << 7) == NULL, "an unknown bit has no name");

    /* Persisted decision JSON: server-level keys, chosen -> true (round-trip via parse). */
    {
        struct edc_project_server items[3];
        items[0].tool_bit = EDC_PROJECT_EDGECLAW;
        items[0].key = sdsnew("edgeclaw/everything");
        items[0].name = sdsnew("everything");
        items[1].tool_bit = EDC_PROJECT_PI;
        items[1].key = sdsnew("pi/filesystem");
        items[1].name = sdsnew("filesystem");
        items[2].tool_bit = EDC_PROJECT_EDGECLAW;
        items[2].key = sdsnew("edgeclaw/echo");
        items[2].name = sdsnew("echo");
        struct edc_project_server_list list = {items, 3};

        const char *selected[] = {"edgeclaw/everything", NULL};
        char json[512];
        edc_project_decision_json(&list, selected, json, sizeof json);
        CHECK(strstr(json, "\"edgeclaw/everything\":true") != NULL, "selected server is true");
        CHECK(strstr(json, "\"pi/filesystem\":false") != NULL, "unselected server is false");
        CHECK(strstr(json, "\"edgeclaw/echo\":false") != NULL, "two servers of one tool are independent");

        bool checked[3] = {true, true, true};
        CHECK(edc_project_decision_parse(&list, json, checked) == 1, "parse reports one selected server");
        CHECK(checked[0] && !checked[1] && !checked[2], "parse restores exactly the selected server");

        for (int i = 0; i < 3; i++) { sdsfree(items[i].key); sdsfree(items[i].name); }
    }

    /* A group/world-writable config file is skipped and warned about. */
    char bad[1200];
    snprintf(bad, sizeof bad, "%s/.pi/mcp.json", root);
    touch(bad);
    chmod(bad, 0666);
    snprintf(p, sizeof p, "%s/.pi/extensions", root);
    /* .pi is still detected via extensions/ even though mcp.json is rejected; to isolate the
     * permission rule, use a fresh dir with ONLY the writable file. */
    {
        char sub[1024];
        snprintf(sub, sizeof sub, "%s/writable-only", root);
        test_mkdir_p(sub);
        snprintf(p, sizeof p, "%s/.edgeclaw", sub);
        test_mkdir_p(p);
        snprintf(p, sizeof p, "%s/.edgeclaw/mcp.json", sub);
        touch(p);
        chmod(p, 0664);
        warn[0] = '\0';
        CHECK(edc_project_config_detect(sub, warn, sizeof warn) == 0,
              "a group-writable config file is not reported");
        CHECK(strstr(warn, "group/world-writable") != NULL, "the skip is warned about");
    }

    /* Exact workdir: a config in the parent does not count for the child. */
    {
        char child[1200];
        snprintf(child, sizeof child, "%s/child", root);
        test_mkdir_p(child);
        /* root has plenty of config; the child has none. */
        unsigned child_bits = edc_project_config_detect(child, warn, sizeof warn);
        CHECK(child_bits == 0, "parent config does not leak into a child workdir");
    }

    test_rm_rf(root);
    printf("\n=== %d passed, %d failed ===\n", g_passed, g_failed);
    return g_failed > 0 ? 1 : 0;
}
