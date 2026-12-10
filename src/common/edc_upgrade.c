#include "edc_upgrade.h"

#include "edc_compat.h"
#include "edc_file_utils.h" /* edc_path_dirname, edc_path_join */
#include "edc_path.h"
#include "log.h"

#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#include <wchar.h> /* wcslen/wcschr for the environment block */
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <stdlib.h>
#else /* Linux and other ELF systems */
#include <limits.h>
#include <unistd.h>
#endif

/* For the staging helpers below. <fcntl.h> and <sys/stat.h> exist on both platforms and carry
 * the create flags and the modes; <io.h>, where the Windows file calls live, arrives with
 * edc_compat.h; <unistd.h> is the POSIX spelling of close/write/unlink and is already pulled
 * in above on ELF, but not on macOS. */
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
    /* GetModuleFileNameW returns the length written and sets ERROR_INSUFFICIENT_BUFFER when
     * the buffer is too small, in which case the value is the REQUIRED size. */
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
    _NSGetExecutablePath(NULL, &size); /* first call: asks for the needed size */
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
    /* The path may contain symlinks and "..", so resolve it: the install-location rules below
     * compare directory names, and a symlinked spelling would defeat them. */
    char resolved[PATH_MAX];
    const char *out = realpath(buf, resolved) ? resolved : buf;
    sds ret = sdsnew(out);
    free(buf);
    return ret;
#else
    /* /proc/self/exe is a symlink to the real file. readlink does not NUL-terminate. */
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

/* Is |dir| exactly one of the directories the installer puts the binary in?
 *
 * Compared after trimming one trailing separator, because both "$HOME/.local/bin" and
 * "$HOME/.local/bin/" name the same place and the latter is what edc_path_dirname may hand
 * back. Compared EXACTLY rather than by prefix: a substring test would accept
 * "$HOME/.local/bin-backup" or "/tmp/$HOME/.local/bin", and accepting those means running an
 * installer against a directory nobody meant it to touch. */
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

/* The comparison itself, shared by the pure detector and its filesystem-backed wrapper, so
 * there is exactly ONE statement of the rule. All three arguments are already in one spelling
 * (lexical normal form for detect(), resolved form for detect_resolved()); this function never
 * touches the disk. */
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

    /* Normalise both sides before comparing. edc_path_join appends a separator
     * unconditionally, so a home spelled with a trailing slash would produce
     * "/home/u//.local/bin" and never match; edc_path_norm is lexical and never touches the
     * disk, which is what keeps this function pure. */
    sds raw_dir = edc_path_dirname(exe_path);
    if (!raw_dir)
        return EDC_UPGRADE_METHOD_UNKNOWN;
    sds dir = edc_path_norm(raw_dir);
    sdsfree(raw_dir);
    if (!dir)
        return EDC_UPGRADE_METHOD_UNKNOWN;

    /* The installer's default target, plus the conventional per-user bin when the binary is
     * already there. Both are spelled from |home| so this stays a pure function. */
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

/* Resolve |path| to the filesystem's own spelling, following symlinks and dropping "..".
 *
 * Both sides of the comparison must be spelled the same way. The OS gives an already-resolved
 * executable path (/proc/self/exe, realpath on macOS), but $HOME can keep a symlinked spelling
 * -- and, more subtly, the .local/bin under it can itself be a symlink that the pure detector
 * never sees because it appends that component from a string. So this wrapper resolves the
 * three directories that actually take part in the comparison: the exe's directory and the two
 * candidate install directories.
 *
 * realpath() needs the path to exist, so an unresolvable directory falls back to its lexical
 * normal form. That keeps the answer no worse than edc_upgrade_detect()'s and lets this
 * function be called with paths that were never installed (the "cannot upgrade" cases).
 * Caller frees. */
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
    /* Every platform this build ships for has a native installer, so the answer is always
     * yes -- what differs is WHICH one, chosen by edc_upgrade_argv().
     *
     * POSIX gets tools/install.sh, a sh script. Windows gets tools/install.ps1, because a
     * default Windows install has no sh at all: the quick-start path there is "download the
     * tarball, unpack it with the tar that ships with Windows, run the exe". Handing that
     * user a .sh script to enable updates would mean requiring Git for Windows purely for
     * this -- and a development machine that happens to have one is not evidence that a
     * user's machine does.
     *
     * The PowerShell script needs nothing beyond what Windows 10+ already carries:
     * Invoke-WebRequest, tar, Get-FileHash, and .NET's ECDsa for the signature. */
    return true;
}

/* Which installer runs on this platform. */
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

    /* Two routes, because the first one needs nothing installed.
     *
     * The release page is always there: a user who has neither curl nor a shell can open it
     * and unpack the archive by hand. That is not a worse experience for them -- it is the
     * only one that works -- and it is also how they installed the program in the first place
     * if it lives somewhere this module cannot recognise.
     *
     * The command is the shortcut for everyone else. */
#if defined(_WIN32)
    /* NOT `powershell -File <url>`: -File takes a local script path, so a URL there fails
     * with "The argument ... does not exist". Download first, then run the local copy --
     * which is also what makes the -Tag argument possible at all. Two statements on separate
     * lines rather than one -Command string, because quoting three levels deep is how the
     * broken version got written.
     *
     * `powershell -ExecutionPolicy Bypass -File`, not `& <script>`: the default policy on a
     * stock Windows is Restricted, which refuses to load any .ps1 -- the & form dies with
     * "cannot be loaded because running scripts is disabled on this system" before a single
     * line of the installer runs. Bypass applies to this one process only, and it is what
     * edc_upgrade_argv() below passes for the automated upgrade; a hint that demanded a
     * machine-wide policy change first would be advice no default install could follow. */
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

/* ---- the installer's environment ------------------------------------------ */

/* The prefix this program uses for everything of its own. */
#define EDC_UPGRADE_PRIVATE_PREFIX "EDGECLAW_"

bool edc_upgrade_env_is_private(const char *entry)
{
    if (!entry)
        return true;
    return strncmp(entry, EDC_UPGRADE_PRIVATE_PREFIX, sizeof(EDC_UPGRADE_PRIVATE_PREFIX) - 1) == 0;
}

/* Append a copy of |entry| to |env|; returns the new count. */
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

/* Hand every variable to |fn|, in UTF-8, one at a time.
 *
 * The only platform-specific part of this module: everything above and below is one body of
 * code that both platforms compile, so the filtering, the allocation and the ownership rules
 * are measured by the Linux coverage run instead of being scored as untested lines.
 *
 * It is a callback rather than a returned array because the enumeration has to happen twice
 * (count, then fill) and a returned array would have to be freed twice, which is exactly how
 * the first version ended up carrying two copies of the same loop.
 *
 * The entry passed to |fn| is borrowed: it lives as long as the callback is running. */
typedef void (*env_visit_fn)(const char *entry, void *ud);
static void env_visit_all(env_visit_fn fn, void *ud);

#if defined(_WIN32)
static void env_visit_all(env_visit_fn fn, void *ud)
{
    /* GetEnvironmentStringsW returns a block of NUL-terminated strings ended by an empty one.
     * It also contains per-drive current directories named "=C:=C:\...", which have no name
     * before the '=' and which CreateProcess rejects in an environment block -- skipping them
     * is why the check for a leading '=' comes before the split. */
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

/* ---- staging the installer ------------------------------------------------ */

/* The four file calls, spelled per platform.
 *
 * Macros rather than four `#if` blocks inside the body, because the body is the part worth
 * testing. Written twice, the Windows half is the half that no Linux coverage run ever
 * executed -- and, until the PowerShell installer existed, no compiler either. One body means
 * one set of tests and one place to reason about the retry logic.
 *
 * The Windows spellings are the underscored ones on purpose: <io.h>'s POSIX aliases (`open`,
 * `write`, `unlink`) are deprecated under MSVC, and a /WX build treats that as an error.
 *
 * `O_EXCL` is the whole point on both platforms: the name is claimed by the create, so a
 * squatted path costs another attempt instead of appending to somebody else's file. That is
 * also why there is no `_mktemp_s` here -- it generates a name without claiming it. */
#if defined(_WIN32)
#define STAGE_OPEN_EXCLUSIVE(p) _open((p), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE)
#define STAGE_WRITE(fd, buf, n) _write((fd), (buf), (unsigned)(n))
#define STAGE_CLOSE(fd) _close(fd)
#define STAGE_REMOVE(p) _unlink(p)
#else
/* 0600 from the create itself, so an inherited umask can only narrow the mode, never widen
 * it -- which is why no fchmod follows. */
#define STAGE_OPEN_EXCLUSIVE(p) open((p), O_WRONLY | O_CREAT | O_EXCL, 0600)
#define STAGE_WRITE(fd, buf, n) write((fd), (buf), (n))
#define STAGE_CLOSE(fd) close(fd)
#define STAGE_REMOVE(p) unlink(p)
#endif

/* Where a temporary file belongs. */
static sds stage_temp_dir(void)
{
#if defined(_WIN32)
    /* GetTempPathA reads TMP, then TEMP, then USERPROFILE. No '.' fallback: a .ps1 dropped in
     * the current directory is worse than a visible failure. */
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

/* The name's extension.
 *
 * `powershell -File` refuses any file that does not end in .ps1 ("the file does not have a
 * '.ps1' extension"), so on Windows the name is load-bearing. The POSIX branch is run as
 * `sh <path>`, where an extension would only mislead -- that script is install.sh. */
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
        /* pid and the clock, mixed with the attempt number: 64 attempts cannot collide with
         * each other, and nothing about the name invites a guess. */
        snprintf(name, sizeof(name), "edgeclaw-install-%08lx%08x%s", (unsigned long)getpid(),
                 (unsigned)((unsigned long)time(NULL) ^ (attempt * 2654435761u)), stage_suffix());
        sdsfree(path);
        path = edc_path_join(dir, name, NULL);
        if (!path)
            break;
        fd = STAGE_OPEN_EXCLUSIVE(path);
        /* EEXIST is the one failure worth retrying: the name was taken. Anything else is a
         * directory that cannot be written, and retrying it 63 more times would only be a
         * slow way to fail. */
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
    /* powershell -NoProfile -NonInteractive -ExecutionPolicy Bypass -File <script> -Tag <tag> -Dir <dir>
     *
     * -NoProfile: the user's profile is not a dependency of an upgrade, and a profile that
     * prints or sets an alias would corrupt what we capture.
     * -NonInteractive: nothing may block on a prompt. stdin is /dev/null-equivalent here, so a
     * prompt would hang until the timeout.
     * -ExecutionPolicy Bypass: the default policy forbids running unsigned scripts. This script
     * is fetched over TLS pinned to the release tag and is the thing performing the
     * signature-checked install -- requiring the user to loosen a machine-wide policy first
     * would be worse than scoping it to this one invocation. */
    /* Every argument is spelled out rather than built from a table: the flag set alternates
     * name/value, and index arithmetic over it was harder to read than eleven lines. */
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
    /* argv is `sh <script> --tag <tag> --dir <dir>`.
     *
     * The script is a FILE rather than fed on stdin, deliberately: stdin has to stay on
     * /dev/null so the installer cannot consume the TUI's terminal (it would read the user's
     * keystrokes and corrupt the rendering). `sh -s` would need a pipe, and a pipe means the
     * script shares a stream with whatever else the child reads.
     *
     * --tag is passed even though the installer could look the version up itself: the UI has
     * already told the user which one they are getting, and letting the installer decide again
     * would let the two disagree if a release lands in between. --dir pins the destination to
     * where the running binary is, so the upgrade replaces itself and not something else. */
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
