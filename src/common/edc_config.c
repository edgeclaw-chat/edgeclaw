#include "edc_config.h"
#include "cJSON.h"
#include "edc_compat.h"
#include "edc_platform.h"
#include "edc_path.h"
#include "edc_error.h"
#include "edc_file_utils.h"
#include "edc_init_env.h"
#include "edc_secret.h"
#include "log.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* Channel serialization (the only channel = adapter): writes the task/message "channel"
 * field; an on-disk format compatibility concern. It used to live in
 * edc_channel_actor.c -- a boundary module -- but the kernel's state_serializer needs it
 * too, which would draw a "low-level -> boundary" reverse edge; moved next to
 * edc_channel_type's definition, the direction is right. */
cJSON *edc_channel_to_json(void)
{
    cJSON *data = cJSON_CreateObject();
    cJSON_AddStringToObject(data, "type", "adapter");
    return data;
}

/* Build a NULL-terminated sds array from a comma-separated path list. */
static sds *edc_config_split_paths(const char *csv)
{
    if (!csv || !csv[0])
        return NULL;

    int cap = 8, n = 0;
    sds *out = g_new0(sds, cap + 1);
    const char *p = csv;
    while (*p)
    {
        while (*p == ' ' || *p == '\t' || *p == ',')
            p++;
        if (!*p)
            break;
        const char *start = p;
        while (*p && *p != ',')
            p++;
        const char *end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t'))
            end--;
        if (end > start)
        {
            if (n == cap)
            {
                cap *= 2;
                out = realloc(out, (size_t)(cap + 1) * sizeof(sds));
            }
            out[n++] = sdsnewlen(start, (size_t)(end - start));
        }
    }
    out[n] = NULL;
    return out;
}

/* Fresh copy of the default read-only whitelist (see edc_sandbox_default_ro_paths). */
static sds *edc_config_default_ro_paths(void)
{
    return edc_config_split_paths(edc_sandbox_default_ro_paths());
}

/* Fresh copy of the default writable set: the app workspace, /tmp, /dev, the
 * user's cache directory (~/.cache) and, on macOS, $TMPDIR. The cache is
 * writable so the tools a shell command may run keep working under the sandbox
 * -- package managers and build systems (bazel, pip, cargo, ...) write their
 * caches there. Follows the same shape as edc_config_default_ro_paths(). */
static sds *edc_config_default_rw_paths(const char *workspace)
{
    /* workspace + /tmp + /dev + ~/.cache + $TMPDIR + NULL */
    sds *out = g_new0(sds, 6);
    out[0] = sdsnew(workspace);

    sds *static_paths = edc_config_split_paths(edc_sandbox_default_rw_paths());
    int n = 1;
    for (int i = 0; static_paths && static_paths[i]; i++)
        out[n++] = static_paths[i];
    free(static_paths);

    sds home = edc_homedir();
    if (home && sdslen(home) > 0)
        out[n++] = edc_path_join(home, ".cache", NULL);
    sdsfree(home);

    const char *tmpdir = edc_sandbox_default_tmpdir();
    if (tmpdir)
        out[n++] = sdsnew(tmpdir);
    return out;
}

/* The app's own secret files (see the header). Names only -- existence is deliberately not
 * consulted, so .key_hash is covered even on the run that has not created it yet. */
sds *edc_config_own_secret_paths(const char *edc_home)
{
    if (!edc_platform_has_sandbox() || !edc_home || !edc_home[0])
        return NULL;

    static const char *const k_rel[] = {
        "config.json",
        ".key_hash",
    };

    /* Derived from |edc_home| itself, NOT from $HOME. The two are the same on a default
     * install (edc_home is "$HOME/.edgeclaw"), which is exactly what hides the difference:
     * with edc_home relocated -- EDGECLAW_HOME, a test scratch dir, a container mount -- a
     * $HOME-relative spelling names a file that is not the one the app encrypts with, so the
     * entry silently protects nothing. The caller passes the authoritative location; use it. */
    const size_t count = sizeof(k_rel) / sizeof(k_rel[0]);
    sds *out = g_new0(sds, count + 1);
    for (size_t i = 0; i < count; i++)
        out[i] = edc_path_join(edc_home, k_rel[i], NULL);
    out[count] = NULL;
    return out;
}

/* Default deny list: the credential and history files under $HOME (see the header).
 * Relative to $HOME so the same list works for every user; resolved before returning,
 * so what lands in config.json is the canonical spelling and an entry naming a path
 * this install does not have is simply absent. */
sds *edc_config_default_deny_paths(void)
{
    if (!edc_platform_has_sandbox())
        return NULL;

    sds home = edc_homedir();
    if (!home || sdslen(home) == 0)
    {
        sdsfree(home);
        return NULL;
    }

    static const char *const k_rel[] = {
        /* keys and credentials */
        ".ssh",
        ".gnupg",
        ".aws",
        ".kube",
        ".netrc",
        ".npmrc",
        ".git-credentials",
        ".docker/config.json",
        ".config/gh",
        ".config/gcloud",
        ".password-store",
        /* shell history: what is typed on the command line lands here, tokens included */
        ".zsh_history",
        ".bash_history",
        ".zsh_history.save",
        /* the "keep secrets in a dotfile and source it" convention, which is what the
         * README-adjacent advice amounts to. Without these the user has to name their own
         * file by hand -- the app cannot guess an arbitrary name, but it can cover the
         * names this pattern conventionally uses. */
        ".secrets.env",
        ".secrets",
        ".envrc",
        ".env.local",
        /* the app's own secrets: the EDGECLAW_ENC ciphertext is readable by design, and
         * .key_hash is a passphrase verifier -- together they are an offline oracle */
        ".edgeclaw/config.json",
        ".edgeclaw/.key_hash",
    };

    /* Absolute system paths, denied even though /etc stays readable.
     *
     * Narrowing the /etc whitelist to a hand-picked subset is the other way to do this and
     * it is the wrong one: the tools that consult /etc (the dynamic loader, the resolver,
     * fontconfig, the terminfo database, ...) each want a different corner of it, and a
     * missing entry fails SILENTLY -- landlock_add_path skips a path it cannot open and the
     * symptom is a tool behaving strangely, not an error. Meanwhile these files are already
     * root-only on any normal system, so narrowing buys almost nothing for a non-root run.
     *
     * Deny entries buy the same thing with no functional risk, and they additionally cover
     * a run as root, where the file permission bits protect nothing and the sandbox is the
     * only layer left.
     *
     * ssh host keys are named FILE by FILE rather than as /etc/ssh: that directory also
     * holds ssh_config, which the ssh client needs. */
    static const char *const k_system[] = {
        "/etc/shadow",
        "/etc/gshadow",
        "/etc/sudoers",
        "/etc/sudoers.d",
        "/etc/ssl/private",
        "/etc/credstore",
        "/etc/credstore.encrypted",
        "/etc/ssh/ssh_host_rsa_key",
        "/etc/ssh/ssh_host_ecdsa_key",
        "/etc/ssh/ssh_host_ed25519_key",
    };

    const size_t count = sizeof(k_rel) / sizeof(k_rel[0]);
    const size_t sys_count = sizeof(k_system) / sizeof(k_system[0]);
    sds *out = g_new0(sds, count + sys_count + 1);
    int n = 0;
    for (size_t i = 0; i < count; i++)
    {
        sds cand = edc_path_join(home, k_rel[i], NULL);
        char *real = realpath(cand, NULL);
        if (real)
        {
            out[n++] = sdsnew(real);
            free(real);
        }
        sdsfree(cand);
    }
    /* Same "only if it resolves" rule: an entry that matches nothing is noise. */
    for (size_t i = 0; i < sys_count; i++)
    {
        char *real = realpath(k_system[i], NULL);
        if (real)
        {
            out[n++] = sdsnew(real);
            free(real);
        }
    }
    out[n] = NULL;
    sdsfree(home);
    return out;
}

static bool sds_array_contains(sds *arr, const char *s)
{
    if (!arr)
        return false;
    for (int i = 0; arr[i]; i++)
        if (strcmp(arr[i], s) == 0)
            return true;
    return false;
}

/* Append |s| to a NULL-terminated sds array unless it is already present. */
static void sds_array_add_unique(sds **arrp, const char *s)
{
    if (sds_array_contains(*arrp, s))
        return;
    int n = 0;
    if (*arrp)
        while ((*arrp)[n])
            n++;
    *arrp = realloc(*arrp, (size_t)(n + 2) * sizeof(sds));
    (*arrp)[n] = sdsnew(s);
    (*arrp)[n + 1] = NULL;
}

/* ── sandbox path canonicalisation ─────────────────────────────────────────
 *
 * The three lists are assembled from four different sources -- config.json
 * (written by whichever platform or version), the built-in defaults, and the
 * runtime appends (workspace, $HOME, $TMPDIR, cwd) -- and the sources disagreed
 * on spelling: edc_init_env used to write "<workspace>/" with a trailing slash,
 * none of the appends resolved symlinks, and the config entries had been stored
 * resolved.
 *
 * Nothing reads the lists without calling realpath() first, so the disagreement
 * was invisible to the sandbox itself. It was not invisible to /sandbox list,
 * nor to the strcmp-based dedup in sds_array_add_unique -- a second spelling of
 * one directory could slip past it. Canonicalising once, at the end of the load,
 * puts every later comparison on the same coordinate system.
 *
 * A path that cannot be resolved is kept: a read-only entry for a directory that
 * does not exist yet is still meaningful (it starts applying the moment the
 * directory appears), and dropping it would silently widen the policy. */
static sds sandbox_path_canonical(sds entry)
{
    /* Only an absolute entry is a sandbox path at all. "Absolute" has to be ASKED, not
     * guessed from a leading '/': on Windows that guess was false for every entry, so
     * these lists were never canonicalised there at all -- the trailing backslash
     * stayed, the symlink stayed, and the strcmp dedup below missed the duplicates it
     * exists to catch. */
    if (!entry || !entry[0] || !edc_path_is_absolute(entry))
        return entry;

    char *rp = realpath(entry, NULL);
    if (rp)
    {
        /* edc_path_norm() rather than sdsnew(): one spelling on every platform --
         * platform separators, no trailing one, no dot segments. */
        sds out = edc_path_norm(rp);
        free(rp);
        if (out)
        {
            sdsfree(entry);
            return out;
        }
        return entry;
    }

    /* Unresolvable (a directory that does not exist yet keeps its meaning: it starts
     * applying the moment it appears): the lexical normal form is enough for "<dir>/"
     * and "<dir>" -- and "<dir>\" and "<dir>" -- to compare equal. */
    sds out = edc_path_norm(entry);
    if (!out)
        return entry;
    sdsfree(entry);
    return out;
}

/* Canonicalise every entry and drop duplicates, keeping the FIRST occurrence --
 * order matters, rw_paths[0] becomes the sandbox root. NULL-safe. */
static void sds_array_canonicalize(sds **arrp)
{
    if (!arrp || !*arrp)
        return;

    sds *arr = *arrp;
    int n = 0;
    for (int i = 0; arr[i]; i++)
    {
        sds entry = sandbox_path_canonical(arr[i]);
        bool duplicate = false;
        for (int j = 0; j < n && !duplicate; j++)
            duplicate = strcmp(arr[j], entry) == 0;
        if (duplicate)
        {
            sdsfree(entry);
            continue;
        }
        arr[n++] = entry; /* n <= i, so the compaction is in place and safe */
    }
    arr[n] = NULL;
}

const char *edc_sandbox_default_rw_paths(void)
{
    /* "/tmp,/dev" are POSIX facts. A drive letter does not create them. */
    return edc_platform_has_sandbox() ? EDC_SANDBOX_DEFAULT_RW_PATHS : "";
}

#if defined(_WIN32)
const char *edc_sandbox_platform_ro_paths(void)
{
    /* Built from the environment, once: %SystemRoot% is not always C:\Windows, and a
     * whitelist naming a directory that does not exist grants nothing and says nothing --
     * the same reasoning that made $TMPDIR a run-time value on macOS. Every entry that the
     * environment does not name is simply left out; with none of them the compile-time
     * fallback keeps the conventional layout. */
    static char buf[1024];
    static bool built = false;
    if (built)
        return buf;

    static const char *const k_vars[] = {"SystemRoot", "ProgramFiles", "ProgramFiles(x86)", "ProgramData"};
    buf[0] = '\0';
    for (size_t i = 0; i < G_N_ELEMENTS(k_vars); i++)
    {
        const char *dir = getenv(k_vars[i]);
        if (!dir || !dir[0])
            continue;
        if (buf[0])
            strncat(buf, ",", sizeof(buf) - strlen(buf) - 1);
        strncat(buf, dir, sizeof(buf) - strlen(buf) - 1);
    }
    if (!buf[0])
        snprintf(buf, sizeof(buf), "%s", EDC_SANDBOX_DEFAULT_RO_PATHS);

    built = true;
    return buf;
}
#else
const char *edc_sandbox_platform_ro_paths(void)
{
    return EDC_SANDBOX_DEFAULT_RO_PATHS;
}
#endif

const char *edc_sandbox_default_ro_paths(void)
{
    /* No backend = nothing to whitelist (see edc_config.h). */
    return edc_platform_has_sandbox() ? edc_sandbox_platform_ro_paths() : "";
}

const char *edc_sandbox_default_tmpdir(void)
{
#if defined(__APPLE__)
    const char *tmp = getenv("TMPDIR");
    return (tmp && tmp[0]) ? tmp : NULL;
#else
    return NULL;
#endif
}

sds edc_config_resolve_bc_home(void)
{
    /* EDGECLAW_HOME, when set, is the COMPLETE app home (config.json, .key_hash, workspace,
     * docs, colors, log all live directly under it). It lets a recovery session relocate the
     * app's own state without touching the shell's $HOME -- so child processes (git, gh, ssh)
     * keep seeing the user's real home and credentials. The env var is app-private; only this
     * resolver and its callers consult it. */
    const char *override = getenv("EDGECLAW_HOME");
    if (override && override[0])
        return sdsnew(override);

    sds home = edc_homedir();
    if (sdslen(home) == 0)
    {
        sdsfree(home);
#ifdef _WIN32
        char tmp[MAX_PATH];
        if (GetTempPathA(MAX_PATH, tmp) == 0)
            log_error("edc_homedir() failed, falling back to C:/.edgeclaw");
        home = sdsnew(tmp);
        sds result = edc_path_join(home, ".edgeclaw", NULL);
        sdsfree(home);
        return result;
#else
        log_error("edc_homedir() failed, falling back to /tmp/.edgeclaw");
        return sdsnew("/tmp/.edgeclaw");
#endif
    }
    sds result = edc_path_join(home, ".edgeclaw", NULL);
    sdsfree(home);
    return result;
}

struct edc_config *edc_config_load(const char *edc_home)
{
    EdcError *error = NULL;
    struct edc_config *config = NULL;

    sds path = edc_path_join(edc_home, "config.json", NULL);
    sds content = edc_file_read(path, &error);

    if (!content)
    {
        log_error("failed to load config file: %s", error->message);
        edc_error_free(error);
        goto exit_free_path;
    }

    /* Tighten the file here rather than in each writer: config.json is written from several
     * places (first run, the /sandbox and /connect paths, the silent top-up), and doing it
     * on load also upgrades an install that was created before this. It holds the api_key
     * ciphertext and the path lists -- 0600 is the right mode even though the containing
     * directory is already 0700. */
    if (!edc_file_restrict_owner(path))
        log_warn("cannot restrict %s to its owner", path);

    cJSON *conf = cJSON_Parse(content);
    if (!conf)
    {
        log_error("failed to parse config file: %s", cJSON_GetErrorPtr());
        goto exit_free_content;
    }

    if (!conf || !cJSON_IsObject(conf))
    {
        log_error("parse %s as json failed.", content);
        goto exit_free_conf;
    }

    config = g_new0(struct edc_config, 1);
    if (!config)
    {
        log_error("failed to allocate memory for config");
        goto exit_free_conf;
    }

    config->edc_home = sdsnew(edc_home);

    cJSON *api_key = cJSON_GetObjectItem(conf, "api_key");
    if (!api_key || !cJSON_IsString(api_key))
    {
        log_error("api_key is not string type");
        goto exit_free_config;
    }

    if (!strlen(cJSON_GetStringValue(api_key)))
    {
        config->llm_api_conf.api_key = NULL;
    }
    else
    {
        sds _d = edc_secret_decrypt(cJSON_GetStringValue(api_key));
        if (!_d)
        {
            log_error("api_key decryption failed");
            goto exit_free_config;
        }
        config->llm_api_conf.api_key = _d;
    }

    cJSON *model = cJSON_GetObjectItem(conf, "model");
    if (!model || !cJSON_IsString(model))
    {
        log_error("model is not string type");
        goto exit_free_config;
    }
    config->llm_api_conf.model = sdsnew(cJSON_GetStringValue(model));

    cJSON *api_url = cJSON_GetObjectItem(conf, "api_url");
    if (!api_url || !cJSON_IsString(api_url))
    {
        log_error("api_url is not string type");
        goto exit_free_config;
    }
    config->llm_api_conf.api_url = sdsnew(cJSON_GetStringValue(api_url));

    cJSON *max_iter = cJSON_GetObjectItem(conf, "max_iter");
    if (!max_iter || !cJSON_IsNumber(max_iter))
    {
        log_error("max_iter is not number type");
        goto exit_free_config;
    }
    config->max_iter = max_iter->valueint;

    /* The optional tunables below are all materialized into config.json by
     * edc_init_env() (EDC_CONFIG_DEFAULT_* in edc_init_env.h is the single
     * source of truth). The fallbacks here only cover a key that was removed
     * from the file by hand. */
    /* Always positive: a key that is missing, non-numeric or <= 0 (which is what
     * an older config.json may hold) falls back to the default window. The fold
     * has no "unconfigured window" state to fall back to. */
    cJSON *context_window = cJSON_GetObjectItem(conf, "context_window");
    config->context_window = (context_window && cJSON_IsNumber(context_window) && context_window->valueint > 0)
                                 ? context_window->valueint
                                 : EDC_CONFIG_DEFAULT_CONTEXT_WINDOW;

    cJSON *tool_max_output_size = cJSON_GetObjectItem(conf, "tool_max_output_size");
    if (!tool_max_output_size || !cJSON_IsNumber(tool_max_output_size))
    {
        log_error("tool_max_output_size is not number type");
        goto exit_free_config;
    }
    config->tool_max_output_size = tool_max_output_size->valueint;

    /* An empty device_pty means "no serial link"; store NULL so callers can
     * simply test the pointer (main.c guards PPPoS init on it). */
    cJSON *device_pty = cJSON_GetObjectItem(conf, "device_pty");
    if (device_pty && cJSON_IsString(device_pty) && strlen(device_pty->valuestring) > 0)
        config->device_pty = sdsnew(device_pty->valuestring);

    cJSON *device_ip = cJSON_GetObjectItem(conf, "device_ip");
    if (device_ip && cJSON_IsString(device_ip) && strlen(device_ip->valuestring) > 0)
        config->device_ip = sdsnew(device_ip->valuestring);

    cJSON *device_port = cJSON_GetObjectItem(conf, "device_port");
    config->device_port =
        (device_port && cJSON_IsNumber(device_port)) ? device_port->valueint : EDC_CONFIG_DEFAULT_DEVICE_PORT;

    cJSON *device_baud = cJSON_GetObjectItem(conf, "device_baud");
    config->device_baud =
        (device_baud && cJSON_IsNumber(device_baud)) ? device_baud->valueint : EDC_CONFIG_DEFAULT_DEVICE_BAUD;

    cJSON *device_transport = cJSON_GetObjectItem(conf, "device_transport");
    if (device_transport && cJSON_IsString(device_transport) && strlen(device_transport->valuestring) > 0)
        config->device_transport = sdsnew(device_transport->valuestring);

    /* channel: the only channel implementation is adapter (TUI). Old configs with
     * cli/telegram/... are rejected outright. There is no channel field left to STORE --
     * this only validates (the warning/error wording matches the multi-channel era,
     * which is existing behaviour). */
    cJSON *channel = cJSON_GetObjectItem(conf, "channel");
    if (!channel || !cJSON_IsObject(channel))
    {
        log_warn("channel config missing, defaulting to 'adapter'");
    }
    else
    {
        cJSON *channel_type = cJSON_GetObjectItem(channel, "type");
        if (!channel_type || !cJSON_IsString(channel_type))
        {
            log_warn("channel.type missing, defaulting to 'adapter'");
        }
        else
        {
            const char *type = cJSON_GetStringValue(channel_type);
            if (strcmp(type, "cli") == 0)
            {
                log_error("channel type 'cli' is no longer supported, set channel.type to \"adapter\"");
                goto exit_free_config;
            }
            else if (strcmp(type, "adapter") != 0)
            {
                log_error("unknown channel type: %s, only 'adapter' is supported", type);
                goto exit_free_config;
            }
        }
    }

    config->workspace = edc_path_join(edc_home, "workspace", NULL);

    /* Sandbox master switch, persisted under "sandbox.enable". It defaults to
     * on when the key is absent (first run / older config files). The CLI flag
     * overrides this for the current run only (see edc_app_new), whereas the
     * in-TUI /sandbox command persists it back to config.json. */
    config->skip_context_files = false;
    cJSON *skip_ctx = cJSON_GetObjectItem(conf, "skip_context_files");
    if (skip_ctx && cJSON_IsBool(skip_ctx))
        config->skip_context_files = cJSON_IsTrue(skip_ctx);

    /* Shell-like syntax switch, top-level "shell_syntax". Defaults ON: the operators
     * (`| ; & > >> 2>`) and the sigils (`+ !`) are the product's own idiom, and a line
     * that starts with no quote and no sigil is still a plain message -- so nothing has
     * to be escaped to talk normally. A user who wants every line to be one verbatim
     * task description (no operators to get wrong, no sigil at all) turns it off with
     * /shell off; an explicit `false` in config.json is honoured, so the old opt-in
     * default survives for anyone who already made that choice. */
    config->shell_syntax = true;
    cJSON *shell_syntax = cJSON_GetObjectItem(conf, "shell_syntax");
    if (shell_syntax && cJSON_IsBool(shell_syntax))
        config->shell_syntax = cJSON_IsTrue(shell_syntax);

    /* Project-level prompt/skill roots. Defaults ON (the key is an opt-out). */
    config->load_project_resources = true;
    cJSON *proj_res = cJSON_GetObjectItem(conf, "load_project_resources");
    if (proj_res && cJSON_IsBool(proj_res))
        config->load_project_resources = cJSON_IsTrue(proj_res);

    /* Active vim colorscheme (top-level "theme"). NULL/empty means the built-in
     * dark/light palette. No validation here: a bad name simply fails to load and
     * the TUI keeps the built-in palette (see edc_colorscheme_load). */
    cJSON *theme = cJSON_GetObjectItem(conf, "theme");
    if (theme && cJSON_IsString(theme) && cJSON_GetStringValue(theme)[0] != '\0' &&
        strlen(cJSON_GetStringValue(theme)) < 128)
        config->theme = sdsnew(cJSON_GetStringValue(theme));

    /* Task sidebar layout (top-level "sidebar": {"visible": bool, "side": str}).
     * Defaults: visible on the right -- the layout every install had before this
     * key existed, so an absent/malformed object changes nothing. An explicit
     * false / "left" is honoured. */
    config->sidebar_visible = true;
    config->sidebar_on_left = false;
    cJSON *sidebar = cJSON_GetObjectItem(conf, "sidebar");
    if (sidebar && cJSON_IsObject(sidebar))
    {
        cJSON *sb_visible = cJSON_GetObjectItem(sidebar, "visible");
        if (sb_visible && cJSON_IsBool(sb_visible))
            config->sidebar_visible = cJSON_IsTrue(sb_visible);
        cJSON *sb_side = cJSON_GetObjectItem(sidebar, "side");
        if (sb_side && cJSON_IsString(sb_side) && strcmp(cJSON_GetStringValue(sb_side), "left") == 0)
            config->sidebar_on_left = true;
    }

    config->enable_sandbox = true;

    /* Background services master switch, top-level "services_enabled". Defaults on. */
    config->services_enabled = true;
    cJSON *svc_enabled = cJSON_GetObjectItem(conf, "services_enabled");
    if (svc_enabled && cJSON_IsBool(svc_enabled))
        config->services_enabled = cJSON_IsTrue(svc_enabled);

    /* Terminal system-task reaper, top-level "task_reaper" (bool, defaults on). A missing
     * key or a non-bool leaves the default. */
    config->task_reaper = true;
    cJSON *task_reaper = cJSON_GetObjectItem(conf, "task_reaper");
    if (task_reaper && cJSON_IsBool(task_reaper))
        config->task_reaper = cJSON_IsTrue(task_reaper);

    /* MCP client master switch, top-level "mcp": { "enabled": bool }. Defaults on; a missing
     * key, a non-object, or a non-bool all leave the default. The per-run CLI --no-mcp is
     * applied by the caller on top of this. */
    config->mcp_enabled = true;
    cJSON *mcp = cJSON_GetObjectItem(conf, "mcp");
    if (cJSON_IsObject(mcp))
    {
        cJSON *mcp_enabled = cJSON_GetObjectItem(mcp, "enabled");
        if (mcp_enabled && cJSON_IsBool(mcp_enabled))
            config->mcp_enabled = cJSON_IsTrue(mcp_enabled);
    }

    /* Automatic session-memo extraction. DEFAULT OFF: tasks can record durable knowledge
     * themselves via `memory_write`, so the idle-time background extraction is opt-in now.
     * config.json's top-level `memo_extract: true` turns it on persistently; --memo-extract
     * / --no-memo-extract on the command line override it for this run only (see
     * edc_app_new). Only the automatic path is gated -- manual `/session memo` curation
     * and fold-chained curation still work regardless. */
    config->memo_extract = false;
    cJSON *memo_extract = cJSON_GetObjectItem(conf, "memo_extract");
    if (memo_extract && cJSON_IsBool(memo_extract))
        config->memo_extract = cJSON_IsTrue(memo_extract);

    /* Update check, top-level "update_check" (bool, defaults on) and "update_channel"
     * ("stable" | "pre", defaults stable). Anything unrecognised falls back to the default
     * rather than failing the load: a config typo must not keep the app from starting, and
     * the safe reading of both values is the quieter one. */
    config->update_check = true;
    cJSON *update_check = cJSON_GetObjectItem(conf, "update_check");
    if (update_check && cJSON_IsBool(update_check))
        config->update_check = cJSON_IsTrue(update_check);

    config->update_allow_pre = false;
    cJSON *update_channel = cJSON_GetObjectItem(conf, "update_channel");
    if (update_channel && cJSON_IsString(update_channel) && update_channel->valuestring)
        config->update_allow_pre = (strcmp(update_channel->valuestring, "pre") == 0);

    /* First-run wizard flag, top-level "onboarded". Absent/false => it has not run. */
    config->onboarded = false;
    cJSON *onboarded = cJSON_GetObjectItem(conf, "onboarded");
    if (onboarded && cJSON_IsBool(onboarded))
        config->onboarded = cJSON_IsTrue(onboarded);

    cJSON *sandbox = cJSON_GetObjectItem(conf, "sandbox");
    if (sandbox && cJSON_IsObject(sandbox))
    {
        cJSON *enable = cJSON_GetObjectItem(sandbox, "enable");
        if (enable && cJSON_IsBool(enable))
            config->enable_sandbox = cJSON_IsTrue(enable);

        cJSON *rw = cJSON_GetObjectItem(sandbox, "rw_paths");
        if (rw && cJSON_IsArray(rw) && cJSON_GetArraySize(rw) > 0)
        {
            int size = cJSON_GetArraySize(rw);
            config->sandbox_rw_paths = g_new0(sds, size + 1);
            for (int i = 0; i < size; i++)
                config->sandbox_rw_paths[i] = sdsnew(cJSON_GetStringValue(cJSON_GetArrayItem(rw, i)));
        }
        else
        {
            config->sandbox_rw_paths = edc_config_default_rw_paths(config->workspace);
        }

        cJSON *ro = cJSON_GetObjectItem(sandbox, "ro_paths");
        if (ro && cJSON_IsArray(ro) && cJSON_GetArraySize(ro) > 0)
        {
            int size = cJSON_GetArraySize(ro);
            config->sandbox_ro_paths = g_new0(sds, size + 1);
            for (int i = 0; i < size; i++)
                config->sandbox_ro_paths[i] = sdsnew(cJSON_GetStringValue(cJSON_GetArrayItem(ro, i)));
        }
        else
        {
            config->sandbox_ro_paths = edc_config_default_ro_paths();
        }

        cJSON *deny = cJSON_GetObjectItem(sandbox, "deny_paths");
        if (deny && cJSON_IsArray(deny) && cJSON_GetArraySize(deny) > 0)
        {
            int size = cJSON_GetArraySize(deny);
            config->sandbox_deny_paths = g_new0(sds, size + 1);
            for (int i = 0; i < size; i++)
                config->sandbox_deny_paths[i] = sdsnew(cJSON_GetStringValue(cJSON_GetArrayItem(deny, i)));
        }
    }
    else
    {
        config->sandbox_rw_paths = edc_config_default_rw_paths(config->workspace);

        config->sandbox_ro_paths = edc_config_default_ro_paths();
    }

    /* The switch is clamped OFF on a platform without a backend (Windows), here -- once,
     * at the single place the persisted value is read, before anything downstream (the
     * tool layer, /sandbox, the deny lists) can see it. A config.json written elsewhere,
     * or copied from a Linux/macOS machine, may still say "enable": true; honouring it
     * would turn on a policy whose path semantics are not implemented there, which is
     * how every path silently became an escape. Ignored with a warning instead.
     * Delete this clamp when the Windows backend lands (see edc_platform_has_sandbox). */
    if (config->enable_sandbox && !edc_platform_has_sandbox())
    {
        log_warn("sandbox: no filesystem-sandbox backend on this platform; running with it OFF "
                 "(ignoring config.json's sandbox.enable)");
        config->enable_sandbox = false;
    }

    /* The app's own workspace must be writable: the model edits files there
     * (AGENTS.md, skills/, ...). Make sure it is in rw_paths -- which grants
     * read too -- rather than relying on config.json, and skip it when it is
     * already present (the default list includes it). rw_paths[0] stays the
     * launch directory (prepended below), so the sandbox root is unchanged.
     *
     * Both sides are resolved before comparing. config->workspace is built from
     * edc_home exactly as given, while the entries come from config.json and are
     * already resolved there -- so a raw string compare missed the match whenever
     * the home sits behind a symlink (/tmp -> /private/tmp on macOS), and a
     * second copy of the same directory was appended on every load. */
    {
        char *ws_real = realpath(config->workspace, NULL);
        const char *ws_key = ws_real ? ws_real : config->workspace;
        bool have_workspace = false;
        for (int i = 0; config->sandbox_rw_paths && config->sandbox_rw_paths[i] && !have_workspace; i++)
        {
            char *entry_real = realpath(config->sandbox_rw_paths[i], NULL);
            const char *entry_key = entry_real ? entry_real : config->sandbox_rw_paths[i];
            if (strcmp(ws_key, entry_key) == 0)
                have_workspace = true;
            if (entry_real)
                free(entry_real);
        }
        if (!have_workspace)
        {
            int rw_count = 0;
            if (config->sandbox_rw_paths)
            {
                while (config->sandbox_rw_paths[rw_count])
                    rw_count++;
            }
            config->sandbox_rw_paths = realloc(config->sandbox_rw_paths, (rw_count + 2) * sizeof(sds));
            config->sandbox_rw_paths[rw_count] = sdsnew(config->workspace);
            config->sandbox_rw_paths[rw_count + 1] = NULL;
        }
        free(ws_real);
    }

    /* $TMPDIR cannot be in the default list (per-user, per-boot), and a
     * config.json written elsewhere never names it -- yet edc_shell_env forwards
     * TMPDIR to every command, so the sandbox must allow the same path or the
     * toolchain cannot write its caches. Added here, after both branches, so an
     * existing config.json gets it too. */
    {
        const char *tmpdir = edc_sandbox_default_tmpdir();
        if (tmpdir)
            sds_array_add_unique(&config->sandbox_rw_paths, tmpdir);
    }

    /* The user's home directory is read-only: the model may read the user's
     * files but must not modify them. The workspace and the launch directory
     * are in rw_paths above; path_allowed()'s longest-prefix-wins rule lets
     * those more specific entries win, so they stay writable even though they
     * live inside the read-only home. This also covers ~/.edgeclaw (config.json
     * and the key verifier) without a separate entry.
     *
     * Not on a platform with no backend: there the entry states a rule nothing enforces,
     * and it is the one entry that made the read-only list look non-empty (i.e. look like
     * a policy) on a platform where the whole list is inert. */
    if (!edc_platform_has_sandbox())
    {
        /* nothing to add */
    }
    else
    {
        sds home = edc_homedir();
        if (home && sdslen(home) > 0)
        {
            /* add_unique rather than a blind append. sds_array_canonicalize() below already
             * collapses the duplicate, so this was never an unbounded-growth bug -- but
             * appending a second copy only to have the next pass remove it is wasted work,
             * and it makes the intent ("home is read-only") read as an accumulation. */
            sds_array_add_unique(&config->sandbox_ro_paths, home);
        }
        sdsfree(home);
    }

    /* Migrate the legacy "whole filesystem readable" default: older config.json
     * files carry "/" in ro_paths, which makes Landlock grant READ to the
     * entire filesystem. Strip it and top up the system whitelist so reads are
     * confined to that whitelist (plus the read-only home appended above). A
     * user who really wants the whole root readable can re-add it with
     * `/sandbox add-ro /`. */
    if (config->sandbox_ro_paths)
    {
        bool removed_root = false;
        int n = 0;
        for (int i = 0; config->sandbox_ro_paths[i]; i++)
        {
            if (strcmp(config->sandbox_ro_paths[i], "/") == 0)
            {
                sdsfree(config->sandbox_ro_paths[i]);
                removed_root = true;
                continue;
            }
            config->sandbox_ro_paths[n++] = config->sandbox_ro_paths[i];
        }
        config->sandbox_ro_paths[n] = NULL;

        if (removed_root)
        {
            sds *defs = edc_config_default_ro_paths();
            for (int i = 0; defs && defs[i]; i++)
            {
                sds_array_add_unique(&config->sandbox_ro_paths, defs[i]);
                sdsfree(defs[i]);
            }
            free(defs);
            log_info(
                "edc_config: sandbox ro_paths: dropped legacy '/' (whole-filesystem read), using system whitelist");
        }
    }

#if defined(__APPLE__)
    /* A config.json written on Linux (or by an older default) carries /proc,
     * /sys, /run and /lib, none of which exists here: every read they were
     * meant to grant is simply missing, so a shell command would fail on the
     * first dylib it needs. /proc is the signature -- it can never resolve on
     * macOS, and no one here adds it by hand -- so its presence means "this
     * whitelist was not written for this platform" and topping up is safe. A
     * list the user trimmed deliberately on macOS does not carry it. */
    if (config->sandbox_ro_paths && sds_array_contains(config->sandbox_ro_paths, "/proc"))
    {
        sds *defs = edc_config_default_ro_paths();
        for (int i = 0; defs && defs[i]; i++)
        {
            sds_array_add_unique(&config->sandbox_ro_paths, defs[i]);
            sdsfree(defs[i]);
        }
        free(defs);
        log_info("edc_config: sandbox ro_paths: Linux-only entries found (no /proc here), "
                 "added the macOS system dirs");
    }
#endif

    /* Prepend the directory edgeclaw was launched from to rw_paths so that the
     * current directory is always writable (even with the filesystem sandbox
     * enabled) and becomes the sandbox root / default working directory for
     * tool execution. rw_paths[0] below is resolved into sandbox_root_real. */
    {
        sds cwd = edc_cwd();
        if (sdslen(cwd) > 0)
        {
            char *cwd_real = realpath(cwd, NULL);
            const char *cwd_key = cwd_real ? cwd_real : cwd;
            bool duplicate = false;
            for (int i = 0; config->sandbox_rw_paths && config->sandbox_rw_paths[i] && !duplicate; i++)
            {
                char *entry_real = realpath(config->sandbox_rw_paths[i], NULL);
                const char *entry_key = entry_real ? entry_real : config->sandbox_rw_paths[i];
                if (strcmp(cwd_key, entry_key) == 0)
                    duplicate = true;
                if (entry_real)
                    free(entry_real);
            }
            if (!duplicate)
            {
                int n = 0;
                while (config->sandbox_rw_paths && config->sandbox_rw_paths[n])
                    n++;
                config->sandbox_rw_paths = realloc(config->sandbox_rw_paths, (size_t)(n + 2) * sizeof(sds));
                for (int i = n; i > 0; i--)
                    config->sandbox_rw_paths[i] = config->sandbox_rw_paths[i - 1];
                config->sandbox_rw_paths[0] = sdsnew(cwd_key);
                config->sandbox_rw_paths[n + 1] = NULL;
            }
            if (cwd_real)
                free(cwd_real);
        }
        sdsfree(cwd);
    }

    /* One spelling per directory for everything below -- and for /sandbox list,
     * which reads these arrays. See sandbox_path_canonical(). */
    sds_array_canonicalize(&config->sandbox_ro_paths);
    sds_array_canonicalize(&config->sandbox_rw_paths);
    sds_array_canonicalize(&config->sandbox_deny_paths);

    /* path_allowed() resolves a tie between an rw and an ro entry to READ-ONLY. So adding
     * a directory to rw_paths while the same directory sits in ro_paths -- which the built-in
     * read-only home does for `~` itself -- leaves it read-only, and `/sandbox add-rw`
     * reports success while changing nothing. The symptom ("I configured it and it is still
     * denied") looks like a bug elsewhere, so name it here. */
    for (int i = 0; config->sandbox_rw_paths && config->sandbox_rw_paths[i]; i++)
    {
        char *rw_real = realpath(config->sandbox_rw_paths[i], NULL);
        if (!rw_real)
            continue;
        for (int j = 0; config->sandbox_ro_paths && config->sandbox_ro_paths[j]; j++)
        {
            char *ro_real = realpath(config->sandbox_ro_paths[j], NULL);
            if (ro_real && strcmp(rw_real, ro_real) == 0)
            {
                log_warn("sandbox: '%s' appears in both rw_paths and ro_paths; a tie resolves to read-only, "
                         "so writes there stay DENIED -- remove the ro entry (`/sandbox rm-ro %s`) or name a "
                         "more specific subdirectory",
                         config->sandbox_rw_paths[i], config->sandbox_ro_paths[j]);
            }
            if (ro_real)
                free(ro_real);
        }
        free(rw_real);
    }

    if (config->sandbox_rw_paths && config->sandbox_rw_paths[0])
    {
        edc_dir_create_with_parents(config->sandbox_rw_paths[0], 0755, NULL);
        char *rp = realpath(config->sandbox_rw_paths[0], NULL);
        config->sandbox_root_real = rp ? sdsnew(rp) : NULL;
        if (rp)
            free(rp);
        if (!config->sandbox_root_real)
        {
            log_error("edc_config: cannot resolve sandbox root '%s': %s", config->sandbox_rw_paths[0], strerror(errno));
        }
    }

    cJSON_Delete(conf);
    sdsfree(content);
    sdsfree(path);

    return config;

exit_free_config:
    /* Free through the real destructor: by the time any of the goto
     * exit_free_config sites fire, fields such as edc_home (and possibly
     * model/api_url) are already allocated. A bare free(config) leaked them.
     * edc_config_free() is NULL-safe for the not-yet-filled fields. */
    edc_config_free(config);
exit_free_conf:
    cJSON_Delete(conf);
exit_free_content:
    sdsfree(content);
exit_free_path:
    sdsfree(path);

    return NULL;
}

/* Grant read+write inside the filesystem sandbox to |path| by prepending it to
 * sandbox_rw_paths. Used when a session binds a working directory: the bound
 * directory must be admissible under the kernel sandbox (the helper receives
 * sandbox_rw_paths as its --rw set) and under the in-process path validation
 * (edc_sandbox_verify_path_at), exactly like the launch directory is.
 *
 * Deduplicated by realpath, so binding the launch directory (or a directory
 * already in the set) is a no-op. Prepending keeps the most recently bound
 * directory ahead of broader entries; path_allowed() ultimately decides by
 * longest-prefix match, so order alone never widens access -- a read-only
 * subtree still wins over a shorter writable parent. Returns true when the
 * path is now in the set (or was already), false on a NULL/empty path or a
 * path that cannot be resolved. */
bool edc_config_add_sandbox_rw(struct edc_config *conf, const char *path)
{
    if (!conf || !path || !path[0])
        return false;

    char *resolved = realpath(path, NULL);
    if (!resolved)
        return false;

    bool duplicate = false;
    for (int i = 0; conf->sandbox_rw_paths && conf->sandbox_rw_paths[i] && !duplicate; i++)
    {
        char *entry_real = realpath(conf->sandbox_rw_paths[i], NULL);
        const char *entry_key = entry_real ? entry_real : conf->sandbox_rw_paths[i];
        if (strcmp(resolved, entry_key) == 0)
            duplicate = true;
        if (entry_real)
            free(entry_real);
    }

    if (!duplicate)
    {
        int n = 0;
        while (conf->sandbox_rw_paths && conf->sandbox_rw_paths[n])
            n++;
        conf->sandbox_rw_paths = realloc(conf->sandbox_rw_paths, (size_t)(n + 2) * sizeof(sds));
        for (int i = n; i > 0; i--)
            conf->sandbox_rw_paths[i] = conf->sandbox_rw_paths[i - 1];
        conf->sandbox_rw_paths[0] = sdsnew(resolved);
        conf->sandbox_rw_paths[n + 1] = NULL;
    }

    free(resolved);
    return true;
}

void edc_config_free(struct edc_config *config)
{
    if (!config)
        return;

    sdsfree(config->llm_api_conf.model);
    sdsfree(config->llm_api_conf.api_key);
    sdsfree(config->llm_api_conf.api_url);
    sdsfree(config->edc_home);
    sdsfree(config->device_pty);
    sdsfree(config->device_ip);
    sdsfree(config->device_transport);
    sdsfree(config->workspace);
    sdsfree(config->theme);
    sdsfree(config->sandbox_root_real);
    for (int _i = 0; config->sandbox_ro_paths && config->sandbox_ro_paths[_i]; _i++)
        sdsfree(config->sandbox_ro_paths[_i]);
    free(config->sandbox_ro_paths);
    for (int _i = 0; config->sandbox_rw_paths && config->sandbox_rw_paths[_i]; _i++)
        sdsfree(config->sandbox_rw_paths[_i]);
    free(config->sandbox_rw_paths);
    for (int _i = 0; config->sandbox_deny_paths && config->sandbox_deny_paths[_i]; _i++)
        sdsfree(config->sandbox_deny_paths[_i]);
    free(config->sandbox_deny_paths);
    free(config);
}

bool edc_config_update_llm(const char *edc_home, const char *api_url, const char *model, const char *api_key)
{
    if (!edc_home)
        return false;

    sds path = edc_path_join(edc_home, "config.json", NULL);
    EdcError *error = NULL;
    sds contents = edc_file_read(path, &error);
    if (!contents)
    {
        log_error("edc_config: cannot read %s: %s", path, error ? error->message : "unknown");
        if (error)
            edc_error_free(error);
        sdsfree(path);
        return false;
    }

    cJSON *conf = cJSON_Parse(contents);
    sdsfree(contents);
    if (!conf || !cJSON_IsObject(conf))
    {
        if (conf)
            cJSON_Delete(conf);
        sdsfree(path);
        return false;
    }

    if (api_url && api_url[0])
    {
        cJSON_DeleteItemFromObject(conf, "api_url");
        cJSON_AddStringToObject(conf, "api_url", api_url);
    }
    if (model && model[0])
    {
        cJSON_DeleteItemFromObject(conf, "model");
        cJSON_AddStringToObject(conf, "model", model);
    }
    if (api_key && api_key[0])
    {
        /* Encrypt BEFORE touching the document. The old ciphertext is deleted below, so a
         * failure here has to abort the whole write: encrypting first and writing whatever
         * came back is how the saved key used to be silently replaced with an empty string
         * when the master key was unavailable (edc_secret_encrypt returns NULL then), with
         * the call still reporting success. Nothing is persisted on this path -- the caller
         * (edc_app_set_llm_config) treats false as "leave memory and disk in agreement". */
        sds plain = sdsnew(api_key);
        sds enc = edc_secret_encrypt(plain);
        sdsfree(plain);
        if (!enc)
        {
            log_error("edc_config: cannot encrypt the API key (is the master key loaded?); "
                      "refusing to write %s so the stored key is not lost",
                      path);
            cJSON_Delete(conf);
            sdsfree(path);
            return false;
        }
        cJSON_DeleteItemFromObject(conf, "api_key");
        cJSON_AddStringToObject(conf, "api_key", enc);
        sdsfree(enc);
    }

    char *out = cJSON_Print(conf);
    cJSON_Delete(conf);
    if (!out)
    {
        sdsfree(path);
        return false;
    }

    bool ok = edc_file_write(path, out, -1, &error);
    if (!ok)
    {
        log_error("edc_config: cannot write %s: %s", path, error ? error->message : "unknown");
        if (error)
            edc_error_free(error);
    }
    cJSON_free(out);
    sdsfree(path);
    return ok;
}

/* Persist the sandbox master switch to <edc_home>/config.json, under
 * "sandbox.enable". Merges into the existing file so rw_paths/ro_paths and all
 * other settings are preserved. Used by the in-TUI /sandbox command; the
 * command-line flag deliberately does NOT go through here (it is a per-run
 * override only). Returns true on success. */
bool edc_config_update_sandbox_enabled(const char *edc_home, bool enable)
{
    if (!edc_home)
        return false;

    sds path = edc_path_join(edc_home, "config.json", NULL);
    EdcError *error = NULL;
    sds contents = edc_file_read(path, &error);
    if (!contents)
    {
        log_error("edc_config: cannot read %s: %s", path, error ? error->message : "unknown");
        if (error)
            edc_error_free(error);
        sdsfree(path);
        return false;
    }

    cJSON *conf = cJSON_Parse(contents);
    sdsfree(contents);
    if (!conf || !cJSON_IsObject(conf))
    {
        if (conf)
            cJSON_Delete(conf);
        sdsfree(path);
        return false;
    }

    /* Reuse the existing "sandbox" object when present so its rw_paths /
     * ro_paths survive; otherwise create it (edc_init_env normally writes it). */
    cJSON *sandbox = cJSON_GetObjectItem(conf, "sandbox");
    if (!sandbox || !cJSON_IsObject(sandbox))
    {
        cJSON_DeleteItemFromObject(conf, "sandbox");
        sandbox = cJSON_AddObjectToObject(conf, "sandbox");
    }
    cJSON_DeleteItemFromObject(sandbox, "enable");
    cJSON_AddBoolToObject(sandbox, "enable", enable);

    char *out = cJSON_Print(conf);
    cJSON_Delete(conf);
    if (!out)
    {
        sdsfree(path);
        return false;
    }

    bool ok = edc_file_write(path, out, -1, &error);
    if (!ok)
    {
        log_error("edc_config: cannot write %s: %s", path, error ? error->message : "unknown");
        if (error)
            edc_error_free(error);
    }
    cJSON_free(out);
    sdsfree(path);
    return ok;
}

/* Index of the first string element equal to |s| in a cJSON array, or -1. */
static int cjson_array_index_of(cJSON *arr, const char *s)
{
    if (!arr || !cJSON_IsArray(arr))
        return -1;
    int n = cJSON_GetArraySize(arr);
    for (int i = 0; i < n; i++)
    {
        cJSON *e = cJSON_GetArrayItem(arr, i);
        if (e && cJSON_IsString(e) && strcmp(e->valuestring, s) == 0)
            return i;
    }
    return -1;
}

/* Return the "sandbox"."<key>" array, creating an empty one if missing. */
static cJSON *cjson_ensure_array(cJSON *sandbox, const char *key)
{
    cJSON *arr = cJSON_GetObjectItem(sandbox, key);
    if (arr && cJSON_IsArray(arr))
        return arr;
    cJSON_DeleteItemFromObject(sandbox, key);
    arr = cJSON_CreateArray();
    cJSON_AddItemToObject(sandbox, key, arr);
    return arr;
}

/* Read-modify-write one top-level key in <edc_home>/config.json, preserving everything
 * else. `edit` mutates the parsed object with `ctx`. Shared by the first-run writers. */
static bool config_edit(const char *edc_home, void (*edit)(cJSON *conf, void *ctx), void *ctx)
{
    if (!edc_home)
        return false;

    sds path = edc_path_join(edc_home, "config.json", NULL);
    EdcError *error = NULL;
    sds contents = edc_file_read(path, &error);
    if (!contents)
    {
        log_error("edc_config: cannot read %s: %s", path, error ? error->message : "unknown");
        if (error)
            edc_error_free(error);
        sdsfree(path);
        return false;
    }

    cJSON *conf = cJSON_Parse(contents);
    sdsfree(contents);
    if (!conf || !cJSON_IsObject(conf))
    {
        if (conf)
            cJSON_Delete(conf);
        sdsfree(path);
        return false;
    }

    edit(conf, ctx);

    char *out = cJSON_Print(conf);
    cJSON_Delete(conf);
    if (!out)
    {
        sdsfree(path);
        return false;
    }

    bool ok = edc_file_write(path, out, -1, &error);
    if (!ok)
    {
        log_error("edc_config: cannot write %s: %s", path, error ? error->message : "unknown");
        if (error)
            edc_error_free(error);
    }
    cJSON_free(out);
    sdsfree(path);
    return ok;
}

struct config_bool_edit
{
    const char *key;
    bool value;
};
static void config_edit_bool(cJSON *conf, void *ctx)
{
    struct config_bool_edit *b = ctx;
    cJSON_DeleteItemFromObject(conf, b->key);
    cJSON_AddBoolToObject(conf, b->key, b->value);
}

struct config_int_edit
{
    const char *key;
    int value;
};
static void config_edit_int(cJSON *conf, void *ctx)
{
    struct config_int_edit *n = ctx;
    cJSON_DeleteItemFromObject(conf, n->key);
    cJSON_AddNumberToObject(conf, n->key, n->value);
}

bool edc_config_update_onboarded(const char *edc_home, bool onboarded)
{
    struct config_bool_edit b = {"onboarded", onboarded};
    return config_edit(edc_home, config_edit_bool, &b);
}

bool edc_config_set_onboarded(struct edc_config *cfg, bool onboarded)
{
    /* Persist first: if config.json cannot be written, memory and disk must not
     * disagree (same rule as edc_config_set_sandbox_enabled). */
    if (!cfg || !cfg->edc_home || !edc_config_update_onboarded(cfg->edc_home, onboarded))
        return false;
    cfg->onboarded = onboarded;
    return true;
}

bool edc_config_update_shell_syntax(const char *edc_home, bool enable)
{
    struct config_bool_edit b = {"shell_syntax", enable};
    return config_edit(edc_home, config_edit_bool, &b);
}

bool edc_config_set_shell_syntax(struct edc_config *cfg, bool enable)
{
    /* Persist first: if config.json cannot be written, memory and disk must not
     * disagree (same rule as edc_config_set_sandbox_enabled). */
    if (!cfg || !cfg->edc_home || !edc_config_update_shell_syntax(cfg->edc_home, enable))
        return false;
    cfg->shell_syntax = enable;
    return true;
}

struct config_string_edit
{
    const char *key;
    const char *value; /* NULL/empty removes the key */
};
static void config_edit_string(cJSON *conf, void *ctx)
{
    struct config_string_edit *s = ctx;
    cJSON_DeleteItemFromObject(conf, s->key);
    if (s->value && s->value[0])
        cJSON_AddStringToObject(conf, s->key, s->value);
}

bool edc_config_update_theme(const char *edc_home, const char *name)
{
    struct config_string_edit s = {"theme", name};
    return config_edit(edc_home, config_edit_string, &s);
}

bool edc_config_set_theme(struct edc_config *cfg, const char *name)
{
    if (!cfg || !cfg->edc_home || !edc_config_update_theme(cfg->edc_home, name))
        return false;
    sdsfree(cfg->theme);
    cfg->theme = (name && name[0]) ? sdsnew(name) : NULL;
    cfg->theme_rev++;
    return true;
}

/* ── task sidebar layout ("sidebar": {"visible", "side"}) ──────────────
 * The two fields share one nested object; each edit rewrites only its own key
 * and preserves the sibling (and every unrelated key) via config_edit's
 * read-modify-write. */
struct config_sidebar_edit
{
    const char *key; /* "visible" or "side" */
    /* Which edit: true = bool (visible), false = string (side). */
    bool is_bool;
    bool bool_value;
    const char *str_value;
};
static void config_edit_sidebar(cJSON *conf, void *ctx)
{
    struct config_sidebar_edit *e = ctx;
    cJSON *sidebar = cJSON_GetObjectItem(conf, "sidebar");
    if (!sidebar || !cJSON_IsObject(sidebar))
    {
        if (sidebar)
            cJSON_DeleteItemFromObject(conf, "sidebar");
        sidebar = cJSON_AddObjectToObject(conf, "sidebar");
    }
    cJSON_DeleteItemFromObject(sidebar, e->key);
    if (e->is_bool)
        cJSON_AddBoolToObject(sidebar, e->key, e->bool_value);
    else
        cJSON_AddStringToObject(sidebar, e->key, e->str_value);
}

bool edc_config_set_sidebar_visible(struct edc_config *cfg, bool visible)
{
    if (!cfg || !cfg->edc_home)
        return false;
    struct config_sidebar_edit e = {"visible", true, visible, NULL};
    if (!config_edit(cfg->edc_home, config_edit_sidebar, &e))
        return false;
    cfg->sidebar_visible = visible;
    cfg->sidebar_rev++;
    return true;
}

bool edc_config_set_sidebar_side(struct edc_config *cfg, bool on_left)
{
    if (!cfg || !cfg->edc_home)
        return false;
    struct config_sidebar_edit e = {"side", false, false, on_left ? "left" : "right"};
    if (!config_edit(cfg->edc_home, config_edit_sidebar, &e))
        return false;
    cfg->sidebar_on_left = on_left;
    cfg->sidebar_rev++;
    return true;
}

bool edc_config_update_context_window(const char *edc_home, int context_window)
{
    if (context_window <= 0) /* the window has no "unconfigured" state */
        return false;
    struct config_int_edit n = {"context_window", context_window};
    return config_edit(edc_home, config_edit_int, &n);
}

bool edc_config_update_sandbox_path(const char *edc_home, const char *path, edc_sandbox_path_kind kind, bool add)
{
    if (!edc_home || !path || path[0] != '/')
        return false;

    sds conf_path = edc_path_join(edc_home, "config.json", NULL);
    EdcError *error = NULL;
    sds contents = edc_file_read(conf_path, &error);
    if (!contents)
    {
        log_error("edc_config: cannot read %s: %s", conf_path, error ? error->message : "unknown");
        if (error)
            edc_error_free(error);
        sdsfree(conf_path);
        return false;
    }

    cJSON *conf = cJSON_Parse(contents);
    sdsfree(contents);
    if (!conf || !cJSON_IsObject(conf))
    {
        if (conf)
            cJSON_Delete(conf);
        sdsfree(conf_path);
        return false;
    }

    cJSON *sandbox = cJSON_GetObjectItem(conf, "sandbox");
    if (!sandbox || !cJSON_IsObject(sandbox))
    {
        cJSON_DeleteItemFromObject(conf, "sandbox");
        sandbox = cJSON_AddObjectToObject(conf, "sandbox");
    }

    /* Normalize a legacy whole-filesystem ro_paths entry so an edit can never
     * leave "/" behind: strip it, and top up the whitelist if that emptied it. */
    {
        cJSON *roarr = cJSON_GetObjectItem(sandbox, "ro_paths");
        if (roarr && cJSON_IsArray(roarr))
        {
            int i;
            while ((i = cjson_array_index_of(roarr, "/")) >= 0)
                cJSON_DeleteItemFromArray(roarr, i);
            if (cJSON_GetArraySize(roarr) == 0)
            {
                sds *defs = edc_config_default_ro_paths();
                for (int k = 0; defs && defs[k]; k++)
                {
                    cJSON_AddItemToArray(roarr, cJSON_CreateString(defs[k]));
                    sdsfree(defs[k]);
                }
                free(defs);
            }
        }
    }

    static const char *const lists[3] = {"ro_paths", "rw_paths", "deny_paths"};
    const char *key = lists[(int)kind];
    cJSON *arr = cjson_ensure_array(sandbox, key);

    if (add)
    {
        /* Keep a path in exactly one list: adding it here drops it from the
         * other two, so an explicit allow overrides a previous deny and vice
         * versa. (A deny that is a *sub-directory* of an allowed parent is left
         * in place -- that is exactly the mask use case.) */
        for (int i = 0; i < 3; i++)
        {
            if (strcmp(lists[i], key) == 0)
                continue;
            cJSON *other = cjson_ensure_array(sandbox, lists[i]);
            int oi = cjson_array_index_of(other, path);
            if (oi >= 0)
                cJSON_DeleteItemFromArray(other, oi);
        }
        if (cjson_array_index_of(arr, path) < 0)
            cJSON_AddItemToArray(arr, cJSON_CreateString(path));
    }
    else
    {
        int i = cjson_array_index_of(arr, path);
        if (i >= 0)
            cJSON_DeleteItemFromArray(arr, i);
    }

    char *out = cJSON_Print(conf);
    cJSON_Delete(conf);
    if (!out)
    {
        sdsfree(conf_path);
        return false;
    }

    bool ok = edc_file_write(conf_path, out, -1, &error);
    if (!ok)
    {
        log_error("edc_config: cannot write %s: %s", conf_path, error ? error->message : "unknown");
        if (error)
            edc_error_free(error);
    }
    cJSON_free(out);
    sdsfree(conf_path);
    return ok;
}

bool edc_config_set_sandbox_enabled(struct edc_config *cfg, bool enable)
{
    if (!cfg)
        return false;

    /* Nothing to turn ON where there is no backend: refuse instead of persisting a "true"
     * that the next load would clamp away (see edc_config_load). This is the entry point
     * both /sandbox and the app go through, so the refusal lives here and not in the UI. */
    if (enable && !edc_platform_has_sandbox())
    {
        log_warn("sandbox: no filesystem-sandbox backend on this platform; it stays off");
        return false;
    }

    /* Persist first (mirrors edc_app_set_llm_config): if config.json cannot
     * be written, leave the running app untouched so memory and disk agree. */
    if (!edc_config_update_sandbox_enabled(cfg->edc_home, enable))
        return false;

    cfg->enable_sandbox = enable;
    return true;
}

/* ── Sandbox config writers ──────────────────────────────────
 * Persist to config.json first, only then change memory -- memory and disk stay
 * consistent on failure. They touch config only, so they belong to the config module
 * (one concept, one owner). */

static bool sds_path_list_contains(sds *arr, const char *p)
{
    if (!arr)
        return false;
    for (int i = 0; arr[i]; i++)
        if (strcmp(arr[i], p) == 0)
            return true;
    return false;
}

static void sds_path_list_add(sds **arrp, const char *p)
{
    if (sds_path_list_contains(*arrp, p))
        return;
    int n = 0;
    if (*arrp)
        while ((*arrp)[n])
            n++;
    *arrp = realloc(*arrp, (size_t)(n + 2) * sizeof(sds));
    (*arrp)[n] = sdsnew(p);
    (*arrp)[n + 1] = NULL;
}

static void sds_path_list_remove(sds **arrp, const char *p)
{
    if (!arrp || !*arrp)
        return;
    int n = 0;
    for (int i = 0; (*arrp)[i]; i++)
    {
        if (strcmp((*arrp)[i], p) == 0)
        {
            sdsfree((*arrp)[i]);
            continue;
        }
        (*arrp)[n++] = (*arrp)[i];
    }
    (*arrp)[n] = NULL;
}

bool edc_config_set_sandbox_path(struct edc_config *cfg, const char *path, edc_sandbox_path_kind kind, bool add,
                                 sds *msg)
{
    if (msg)
        *msg = NULL;
    if (!cfg)
    {
        if (msg)
            *msg = sdsnew("config not ready");
        return false;
    }
    if (!path || path[0] != '/')
    {
        if (msg)
            *msg = sdsnew("path must be absolute");
        return false;
    }

    char *resolved = realpath(path, NULL);
    if (!resolved)
    {
        if (msg)
            *msg = sdscatprintf(sdsempty(), "no such path: %s", path);
        return false;
    }

    /* A deny entry may name a single FILE, and that is the case it exists for: the
     * secrets worth masking are files (.zshrc, .zsh_history, ~/.netrc), and they sit in
     * directories the model is meant to keep reading. The backends already handle it --
     * edc_ns_sandbox masks a directory with a tmpfs and a file with a dead device node --
     * but this check used to refuse anything that was not a directory, so the only way to
     * deny a file was to hand-edit config.json.
     *
     * ro/rw stay directory-only: they describe subtrees, and a writable single file is
     * better expressed by the deny list's neighbour entries anyway. */
    struct stat st;
    if (stat(resolved, &st) != 0)
    {
        if (msg)
            *msg = sdscatprintf(sdsempty(), "cannot stat: %s", resolved);
        free(resolved);
        return false;
    }
    if (kind == EDC_SANDBOX_PATH_DENY)
    {
        /* Directories and regular files both make sense; something else (a socket, a
         * device node) is not a secret and cannot be masked meaningfully. */
        if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode))
        {
            if (msg)
                *msg = sdscatprintf(sdsempty(), "not a file or directory: %s", resolved);
            free(resolved);
            return false;
        }
    }
    else if (!S_ISDIR(st.st_mode))
    {
        if (msg)
            *msg = sdscatprintf(sdsempty(), "not a directory: %s", resolved);
        free(resolved);
        return false;
    }

    /* Persist first (mirrors edc_app_set_sandbox_enabled): on failure leave
     * the running config untouched so memory and disk agree. */
    if (!edc_config_update_sandbox_path(cfg->edc_home, resolved, kind, add))
    {
        if (msg)
            *msg = sdsnew("failed to write config.json");
        free(resolved);
        return false;
    }

    /* A path lives in exactly one list; mirror the persist step in memory. */
    sds **ro = &cfg->sandbox_ro_paths;
    sds **rw = &cfg->sandbox_rw_paths;
    sds **dn = &cfg->sandbox_deny_paths;
    sds **target = (kind == EDC_SANDBOX_PATH_RW) ? rw : (kind == EDC_SANDBOX_PATH_DENY) ? dn : ro;

    if (add)
    {
        sds_path_list_add(target, resolved);
        if (target != ro)
            sds_path_list_remove(ro, resolved);
        if (target != rw)
            sds_path_list_remove(rw, resolved);
        if (target != dn)
            sds_path_list_remove(dn, resolved);
    }
    else
    {
        sds_path_list_remove(target, resolved);
    }

    free(resolved);
    return true;
}
