#include "edc_upgrade.h"

#include "edc_compat.h"
#include "edc_file_utils.h"
#include "edc_path.h"
#include "log.h"

#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#include <wchar.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <stdlib.h>
#else
#include <limits.h>
#include <unistd.h>
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#if !defined(_WIN32)
#include <unistd.h>
#endif

sds edc_platform_exe_path(void)
{
#if defined(_WIN32)
    DWORD cap = MAX_PATH;
    for (int attempt = 0; attempt < 4; attempt++)
    {
        wchar_t *buf = malloc(cap * sizeof(wchar_t));
        if (!buf)
            return NULL;
        const DWORD n = GetModuleFileNameW(NULL, buf, cap);
        if (n == 0)
        {
            free(buf);
            return NULL;
        }
        if (n < cap)
        {
            char *utf8 = edc_wide_to_utf8_alloc(buf);
            sds out = utf8 ? sdsnew(utf8) : NULL;
            free(utf8);
            free(buf);
            return out;
        }
        free(buf);
        cap *= 2;
    }
    return NULL;
#elif defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(NULL, &size);
    if (size == 0)
        return NULL;
    char *buf = malloc(size);
    if (!buf)
        return NULL;
    if (_NSGetExecutablePath(buf, &size) != 0)
    {
        free(buf);
        return NULL;
    }
    char resolved[PATH_MAX];
    const char *out = realpath(buf, resolved) ? resolved : buf;
    sds ret = sdsnew(out);
    free(buf);
    return ret;
#else
    char buf[PATH_MAX];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0)
        return NULL;
    buf[n] = '\0';
    return sdsnew(buf);
#endif
}

const char *edc_upgrade_method_name(edc_upgrade_method m)
{
    switch (m)
    {
    case EDC_UPGRADE_METHOD_INSTALLER:
        return "installer";
    case EDC_UPGRADE_METHOD_UNKNOWN:
    default:
        return "unknown";
    }
}

static bool dir_is(const char *dir, sds candidate)
{
    if (!dir || !candidate)
        return false;
    size_t n = sdslen(candidate);
    while (n > 1 && (candidate[n - 1] == '/' || candidate[n - 1] == '\\'))
        n--;
    const size_t dlen = strlen(dir);
    size_t dn = dlen;
    while (dn > 1 && (dir[dn - 1] == '/' || dir[dn - 1] == '\\'))
        dn--;
    return dn == n && strncmp(dir, candidate, n) == 0;
}

static edc_upgrade_method method_from_dirs(sds dir, sds local_bin, sds home_bin)
{
    if (!dir)
        return EDC_UPGRADE_METHOD_UNKNOWN;
    if (dir_is(dir, local_bin) || dir_is(dir, home_bin))
        return EDC_UPGRADE_METHOD_INSTALLER;
    return EDC_UPGRADE_METHOD_UNKNOWN;
}

edc_upgrade_method edc_upgrade_detect(const char *exe_path, const char *home)
{
    if (!exe_path || !exe_path[0] || !home || !home[0])
        return EDC_UPGRADE_METHOD_UNKNOWN;

    sds raw_dir = edc_path_dirname(exe_path);
    if (!raw_dir)
        return EDC_UPGRADE_METHOD_UNKNOWN;
    sds dir = edc_path_norm(raw_dir);
    sdsfree(raw_dir);
    if (!dir)
        return EDC_UPGRADE_METHOD_UNKNOWN;

    sds local_bin_joined = edc_path_join(home, ".local/bin", NULL);
    sds home_bin_joined = edc_path_join(home, "bin", NULL);
    sds local_bin = edc_path_norm(local_bin_joined);
    sds home_bin = edc_path_norm(home_bin_joined);
    sdsfree(local_bin_joined);
    sdsfree(home_bin_joined);

    const edc_upgrade_method m = method_from_dirs(dir, local_bin, home_bin);

    sdsfree(local_bin);
    sdsfree(home_bin);
    sdsfree(dir);
    return m;
}

static sds resolve_existing(const char *path)
{
    if (!path || !path[0])
        return NULL;

    char *resolved = realpath(path, NULL);
    if (resolved)
    {
        sds out = sdsnew(resolved);
        free(resolved);
        return out;
    }
    return edc_path_norm(path);
}

edc_upgrade_method edc_upgrade_detect_resolved(const char *exe_path, const char *home)
{
    if (!exe_path || !exe_path[0] || !home || !home[0])
        return EDC_UPGRADE_METHOD_UNKNOWN;

    sds raw_dir = edc_path_dirname(exe_path);
    if (!raw_dir)
        return EDC_UPGRADE_METHOD_UNKNOWN;
    sds dir = resolve_existing(raw_dir);
    sdsfree(raw_dir);

    sds local_bin_joined = edc_path_join(home, ".local/bin", NULL);
    sds home_bin_joined = edc_path_join(home, "bin", NULL);
    sds local_bin = resolve_existing(local_bin_joined);
    sds home_bin = resolve_existing(home_bin_joined);
    sdsfree(local_bin_joined);
    sdsfree(home_bin_joined);

    const edc_upgrade_method m = method_from_dirs(dir, local_bin, home_bin);

    sdsfree(dir);
    sdsfree(local_bin);
    sdsfree(home_bin);
    return m;
}

bool edc_upgrade_supported(void)
{
    return true;
}

const char *edc_upgrade_installer_filename(void)
{
#if defined(_WIN32)
    return "install.ps1";
#else
    return "install.sh";
#endif
}

const char *edc_upgrade_unavailable_reason(edc_upgrade_method method)
{
    switch (method)
    {
    case EDC_UPGRADE_METHOD_INSTALLER:
        return "cannot run the installer";
    case EDC_UPGRADE_METHOD_UNKNOWN:
    default:
        return "this copy was not installed by the installer, so it cannot upgrade itself";
    }
}

sds edc_upgrade_manual_hint(const char *tag)
{
    const char *t = (tag && tag[0]) ? tag : "<version>";

#if defined(_WIN32)
    return sdscatprintf(sdsempty(),
                        "download %s from\n"
                        "  https://github.com/edgeclaw-chat/edgeclaw/releases/tag/%s\n"
                        "or, in PowerShell:\n"
                        "  iwr -UseBasicParsing "
                        "https://raw.githubusercontent.com/edgeclaw-chat/edgeclaw/%s/tools/install.ps1 "
                        "-OutFile \"$env:TEMP\\edgeclaw-install.ps1\"\n"
                        "  powershell -NoProfile -ExecutionPolicy Bypass -File "
                        "\"$env:TEMP\\edgeclaw-install.ps1\" -Tag %s",
                        t, t, t, t);
#else
    return sdscatprintf(sdsempty(),
                        "download %s from\n"
                        "  https://github.com/edgeclaw-chat/edgeclaw/releases/tag/%s\n"
                        "or run:\n"
                        "  curl -fsSL "
                        "https://raw.githubusercontent.com/edgeclaw-chat/edgeclaw/%s/tools/install.sh "
                        "| sh -s -- --tag %s",
                        t, t, t, t);
#endif
}

#define EDC_UPGRADE_PRIVATE_PREFIX "EDGECLAW_"

bool edc_upgrade_env_is_private(const char *entry)
{
    if (!entry)
        return true;
    return strncmp(entry, EDC_UPGRADE_PRIVATE_PREFIX, sizeof(EDC_UPGRADE_PRIVATE_PREFIX) - 1) == 0;
}

static size_t env_take(sds *env, size_t at, const char *entry)
{
    if (!entry || !entry[0] || edc_upgrade_env_is_private(entry))
        return at;
    sds copy = sdsnew(entry);
    if (!copy)
        return at;
    env[at] = copy;
    return at + 1;
}

typedef void (*env_visit_fn)(const char *entry, void *ud);
static void env_visit_all(env_visit_fn fn, void *ud);

#if defined(_WIN32)
static void env_visit_all(env_visit_fn fn, void *ud)
{
    wchar_t *block = GetEnvironmentStringsW();
    if (!block)
        return;

    for (const wchar_t *p = block; *p; p += wcslen(p) + 1)
    {
        if (*p == L'=')
            continue;
        const wchar_t *eq = wcschr(p, L'=');
        if (!eq || eq == p)
            continue;
        char *utf8 = edc_wide_to_utf8_alloc(p);
        if (!utf8)
            continue;
        fn(utf8, ud);
        free(utf8);
    }
    FreeEnvironmentStringsW(block);
}
#else
static void env_visit_all(env_visit_fn fn, void *ud)
{
    extern char **environ;
    for (char **e = environ; e && *e; e++)
        fn(*e, ud);
}
#endif

static void env_count_one(const char *entry, void *ud)
{
    if (entry && entry[0] && !edc_upgrade_env_is_private(entry))
        (*(size_t *)ud)++;
}

struct env_fill
{
    sds *env;
    size_t at;
};

static void env_fill_one(const char *entry, void *ud)
{
    struct env_fill *f = ud;
    f->at = env_take(f->env, f->at, entry);
}

sds *edc_upgrade_child_env(void)
{
    size_t n = 0;
    env_visit_all(env_count_one, &n);
    if (n == 0)
        return NULL;

    sds *env = calloc(n + 1, sizeof(sds));
    if (!env)
        return NULL;

    struct env_fill fill = {env, 0};
    env_visit_all(env_fill_one, &fill);
    env[fill.at] = NULL;
    return env;
}

void edc_upgrade_env_free(sds *env)
{
    if (!env)
        return;
    for (size_t i = 0; env[i]; i++)
        sdsfree(env[i]);
    free(env);
}

#if defined(_WIN32)
#define STAGE_OPEN_EXCLUSIVE(p) _open((p), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE)
#define STAGE_WRITE(fd, buf, n) _write((fd), (buf), (unsigned)(n))
#define STAGE_CLOSE(fd) _close(fd)
#define STAGE_REMOVE(p) _unlink(p)
#else
#define STAGE_OPEN_EXCLUSIVE(p) open((p), O_WRONLY | O_CREAT | O_EXCL, 0600)
#define STAGE_WRITE(fd, buf, n) write((fd), (buf), (n))
#define STAGE_CLOSE(fd) close(fd)
#define STAGE_REMOVE(p) unlink(p)
#endif

static sds stage_temp_dir(void)
{
#if defined(_WIN32)
    char buf[MAX_PATH + 1];
    const DWORD n = GetTempPathA((DWORD)sizeof(buf), buf);
    if (n == 0 || n >= (DWORD)sizeof(buf))
        return NULL;
    return sdsnew(buf);
#else
    const char *tmpdir = getenv("TMPDIR");
    if (!tmpdir || !tmpdir[0])
        tmpdir = "/tmp";
    return sdsnew(tmpdir);
#endif
}

static const char *stage_suffix(void)
{
#if defined(_WIN32)
    return ".ps1";
#else
    return "";
#endif
}

sds edc_upgrade_stage_script(const char *body)
{
    if (!body || !body[0])
        return NULL;

    sds dir = stage_temp_dir();
    if (!dir)
        return NULL;

    const size_t len = strlen(body);
    char name[64];
    sds path = NULL;
    int fd = -1;

    for (unsigned attempt = 0; attempt < 64 && fd < 0; attempt++)
    {
        snprintf(name, sizeof(name), "edgeclaw-install-%08lx%08x%s", (unsigned long)getpid(),
                 (unsigned)((unsigned long)time(NULL) ^ (attempt * 2654435761u)), stage_suffix());
        sdsfree(path);
        path = edc_path_join(dir, name, NULL);
        if (!path)
            break;
        fd = STAGE_OPEN_EXCLUSIVE(path);
        if (fd < 0 && errno != EEXIST)
            break;
    }

    sdsfree(dir);

    if (fd < 0)
    {
        sdsfree(path);
        return NULL;
    }

    size_t off = 0;
    while (off < len)
    {
        const size_t left = len - off;
        const size_t want = left > 0x40000000u ? 0x40000000u : left;
        const long wrote = (long)STAGE_WRITE(fd, body + off, want);
        if (wrote <= 0)
        {
            STAGE_CLOSE(fd);
            STAGE_REMOVE(path);
            sdsfree(path);
            return NULL;
        }
        off += (size_t)wrote;
    }

    STAGE_CLOSE(fd);
    return path;
}

void edc_upgrade_discard_script(const char *path)
{
    if (!path || !path[0])
        return;
    if (STAGE_REMOVE(path) != 0 && errno != ENOENT)
        log_warn("upgrade: cannot remove %s: %s", path, strerror(errno));
}

sds *edc_upgrade_argv(edc_upgrade_method method, const char *script_path, const char *tag, const char *dir)
{
    if (!edc_upgrade_supported())
        return NULL;
    if (method != EDC_UPGRADE_METHOD_INSTALLER)
        return NULL;
    if (!script_path || !script_path[0] || !tag || !tag[0] || !dir || !dir[0])
        return NULL;

#if defined(_WIN32)
    sds *argv = calloc(12, sizeof(sds));
    if (!argv)
        return NULL;
    int n = 0;
    argv[n++] = sdsnew("powershell");
    argv[n++] = sdsnew("-NoProfile");
    argv[n++] = sdsnew("-NonInteractive");
    argv[n++] = sdsnew("-ExecutionPolicy");
    argv[n++] = sdsnew("Bypass");
    argv[n++] = sdsnew("-File");
    argv[n++] = sdsnew(script_path);
    argv[n++] = sdsnew("-Tag");
    argv[n++] = sdsnew(tag);
    argv[n++] = sdsnew("-Dir");
    argv[n++] = sdsnew(dir);
    argv[n] = NULL;
    for (int i = 0; i < n; i++)
    {
        if (!argv[i])
        {
            edc_upgrade_argv_free(argv);
            return NULL;
        }
    }
    return argv;
#else
    sds *argv = calloc(7, sizeof(sds));
    if (!argv)
        return NULL;
    argv[0] = sdsnew("sh");
    argv[1] = sdsnew(script_path);
    argv[2] = sdsnew("--tag");
    argv[3] = sdsnew(tag);
    argv[4] = sdsnew("--dir");
    argv[5] = sdsnew(dir);
    argv[6] = NULL;
    for (int i = 0; i < 6; i++)
    {
        if (!argv[i])
        {
            edc_upgrade_argv_free(argv);
            return NULL;
        }
    }
    return argv;
#endif
}

void edc_upgrade_argv_free(sds *argv)
{
    if (!argv)
        return;
    for (int i = 0; argv[i]; i++)
        sdsfree(argv[i]);
    free(argv);
}
