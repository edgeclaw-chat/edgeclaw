#include "edc_version.h"

#include <stdio.h>

const char *edc_version(void)
{
    return EDC_VERSION;
}

const char *edc_version_commit(void)
{
    return EDC_COMMIT;
}

const char *edc_version_build_time(void)
{
    return EDC_BUILD_TIME;
}

int edc_version_banner(char *buf, size_t cap)
{
    if (!buf || cap == 0)
        return 0;
    return snprintf(buf, cap, "edgeclaw %s (%s) built %s", EDC_VERSION, EDC_COMMIT,
                    EDC_BUILD_TIME);
}

const char *edc_platform(void)
{
#if defined(_WIN32)
#if defined(_M_ARM64) || defined(__aarch64__)
    return "windows/arm64";
#else
    return "windows/amd64";
#endif
#elif defined(__APPLE__)
#if defined(__aarch64__)
    return "macos/arm64";
#else
    return "macos/amd64";
#endif
#elif defined(__ANDROID__)
#if defined(__aarch64__)
    return "android/aarch64";
#else
    return "android/arm";
#endif
#else
#if defined(__aarch64__)
    return "linux/aarch64";
#elif defined(__arm__)
    return "linux/arm";
#elif defined(__riscv) && __riscv_xlen == 64
    return "linux/riscv64";
#elif defined(__riscv) && __riscv_xlen == 32
    return "linux/riscv32";
#elif defined(__x86_64__)
    return "linux/amd64";
#else
    return "linux/unknown";
#endif
#endif
}

void edc_version_print(int schema_version, FILE *out)
{
    if (!out)
        out = stdout;
    fprintf(out, "edgeclaw %s (%s)\n", EDC_VERSION, EDC_COMMIT);
    fprintf(out, "schema   v%d\n", schema_version);
    fprintf(out, "built    %s\n", EDC_BUILD_TIME);
    fprintf(out, "platform %s\n", edc_platform());
}

static void usage_tail(FILE *out)
{
    fprintf(out,
            "\n"
            "Manual: ~/.edgeclaw/docs/edgeclaw.md (written out on first run).\n"
            "If it will not start, the reason is in ~/.edgeclaw/log/edgeclaw-<date>.log.\n");
}

static const char *program_name(const char *program)
{
    const char *name = program;
    if (name)
    {
        for (const char *p = name; *p; p++)
        {
            if (*p == '/' || *p == '\\')
                name = p + 1;
        }
    }
    return (name && name[0]) ? name : "edgeclaw";
}

void edc_usage_print(const char *program, FILE *out)
{
    if (!out)
        out = stdout;
    const char *name = program_name(program);

    fprintf(out,
            "%s %s (%s) -- a terminal agent where every message becomes a task\n"
            "\n"
            "Usage: %s [options]\n"
            "\n"
            "  --version        print version, schema, build time and platform\n"
            "  --update-check   ask the release list whether a newer version exists\n"
            "  --pre            with --update-check: consider pre-releases too\n"
            "  --current <ver>  with --update-check: compare against <ver>, not this build\n"
            "  --no-sandbox     disable the filesystem sandbox for this run\n"
            "  --sandbox        force the sandbox on for this run\n"
            "  --memo-extract   enable automatic session-memo extraction for this run\n"
            "                   (off by default; config.json `memo_extract: true` persists it)\n"
            "  --no-memo-extract  force automatic session-memo extraction off for this run\n"
            "  --mcp            enable MCP servers for this run\n"
            "  --no-mcp         disable MCP servers for this run (config.json mcp.enabled otherwise)\n"
            "  --debug          log full LLM request/response bodies to the log file (verbose; may\n"
            "                   contain conversation text -- off by default)\n"
            "  --help, -h       this text\n"
            "\n"
            "--update-check reports what it found, and names the reason when it found\n"
            "nothing -- a refused request and an up-to-date install do not read alike.\n"
            "\n"
            "Running it with no arguments starts the interface. The first run writes\n"
            "~/.edgeclaw/config.json, asks for a passphrase to encrypt your API key, and\n"
            "opens a setup page for provider, key and model.\n"
            "\n"
            "Inside: /help lists the commands, /connect changes provider or key.\n",
            name, EDC_VERSION, EDC_COMMIT, name);
    usage_tail(out);
}
