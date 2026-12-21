#include "edc_sandbox.h"
#include "edc_path_guard.h"
#include "edc_compat.h"
#include "edc_platform.h"
#include "edc_path.h"
#include "edc_config.h"
#include "edc_file_utils.h"
#include "log.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <unistd.h> /* geteuid */
#endif

#ifdef __linux__
#include <sys/prctl.h>
#endif

#include "edc_error.h"

bool edc_sandbox_init(struct edc_config *conf)
{
    if (!conf->sandbox_root_real)
    {
        log_error("edc_sandbox: sandbox root could not be resolved");
        return false;
    }

    if (!edc_platform_has_sandbox())
    {
        if (conf->enable_sandbox)
            log_warn("edc_sandbox: no sandbox backend on this platform -- the sandbox is NOT enforced");
        return true;
    }

#if defined(__linux__) || defined(__APPLE__)
    if (conf->enable_sandbox)
    {
        log_info("edc_sandbox: kernel isolation runs in the per-command helper; "
                 "path validation is the in-process enforcement");
    }
#endif

    if (conf->enable_sandbox)
        edc_sandbox_report_unresolved_paths(conf);

#if !defined(_WIN32)
    if (conf->enable_sandbox && geteuid() == 0)
        log_warn("sandbox: running as root -- the filesystem sandbox is NOT a confidentiality boundary here "
                 "(deny masks are applied with root's own privileges, and every whitelisted path's "
                 "permission bits are bypassed); run as an unprivileged user if that matters");
#endif

    log_info("edc_sandbox: initialized, root = %s", conf->sandbox_root_real);
    return true;
}

size_t edc_sandbox_report_unresolved_paths(struct edc_config *conf)
{
    if (!conf || !conf->enable_sandbox || !conf->sandbox_deny_paths)
        return 0;

    size_t bad = 0;
    for (int i = 0; conf->sandbox_deny_paths[i]; i++)
    {
        char *real = realpath(conf->sandbox_deny_paths[i], NULL);
        if (real)
        {
            free(real);
            continue;
        }
        bad++;
        log_warn("sandbox: deny entry '%s' does not resolve (%s) -- it matches nothing, so what it "
                 "names is NOT masked",
                 conf->sandbox_deny_paths[i], strerror(errno));
    }
    return bad;
}

const char *edc_sandbox_get_root(struct edc_config *conf)
{
    return conf->sandbox_root_real;
}

static int path_prefix_match_len(const char *resolved_path, char **paths)
{
    if (!paths || !resolved_path)
        return -1;

    int best = -1;
    for (int i = 0; paths[i]; i++)
    {
        char *entry_real = realpath(paths[i], NULL);
        if (!entry_real)
            continue;

        const int len = edc_path_prefix_len(resolved_path, entry_real);
        if (len > best)
            best = len;
        free(entry_real);
    }

    return best;
}

static bool path_allowed(struct edc_config *conf, const char *resolved_path, bool writable)
{
    if (!conf->sandbox_root_real)
        return true;

    int rw_len = path_prefix_match_len(resolved_path, conf->sandbox_rw_paths);
    int ro_len = path_prefix_match_len(resolved_path, conf->sandbox_ro_paths);

    if (!writable)
        return rw_len >= 0 || ro_len >= 0;

    return rw_len >= 0 && rw_len > ro_len;
}

static sds sandbox_verify(struct edc_config *conf, const char *base, const char *path, bool writable,
                          EdcError **error)
{
    if (error)
        *error = NULL;

    if (!conf->enable_sandbox || !conf->sandbox_root_real)
    {
        if (base && base[0] && path && path[0] && !edc_path_is_absolute(path))
            return edc_path_join(base, path, NULL);
        return sdsnew(path ? path : "");
    }

    if (!path || !path[0])
    {
        edc_error_set(error, EDC_ERR_SANDBOX, "empty path");
        return NULL;
    }

    struct edc_path_rules rules = {
        .base = base,
        .root = NULL,
        .writable = writable,
        .refuse_symlink = writable,
        .refuse_hardlink = !writable,
        .deny_paths = conf->sandbox_deny_paths,
    };
    sds resolved = edc_path_guard_resolve(&rules, path, error);
    if (!resolved)
        return NULL;

    if (!path_allowed(conf, resolved, writable))
    {
        edc_error_set(error, EDC_ERR_SANDBOX, "access denied: '%s' is outside sandbox", path);
        sdsfree(resolved);
        return NULL;
    }
    return resolved;
}

sds edc_sandbox_verify_path_at(struct edc_config *conf, const char *base, const char *path, bool writable,
                               EdcError **error)
{
    return sandbox_verify(conf, (base && base[0]) ? base : NULL, path, writable, error);
}
