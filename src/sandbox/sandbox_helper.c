
#include "edc_bpf_sandbox.h"
#include "edc_landlock_sandbox.h"
#include "edc_ns_sandbox.h"
#include "edc_seatbelt_sandbox.h"
#include "log.h"
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

#define MAX_PATHS 512

static bool verbose(void)
{
    const char *v = getenv("EDC_SANDBOX_DEBUG");
    return v && v[0] && strcmp(v, "0") != 0;
}

int main(int argc, char **argv)
{
    if (!verbose())
        log_set_quiet(true);

    const char *ro[MAX_PATHS];
    const char *rw[MAX_PATHS];
    const char *deny[MAX_PATHS];
    int nro = 0;
    int nrw = 0;
    int ndeny = 0;
    const char *cmd = NULL;

    for (int i = 1; i < argc; i++)
    {
        const char *arg = argv[i];
        if (strcmp(arg, "--") == 0)
        {
            if (i + 1 < argc)
                cmd = argv[i + 1];
            break;
        }

        const char **list = NULL;
        int *count = NULL;
        if (strcmp(arg, "--ro") == 0)
        {
            list = ro;
            count = &nro;
        }
        else if (strcmp(arg, "--rw") == 0)
        {
            list = rw;
            count = &nrw;
        }
        else if (strcmp(arg, "--deny") == 0)
        {
            list = deny;
            count = &ndeny;
        }
        else
            continue;

        while (i + 1 < argc)
        {
            const char *next = argv[i + 1];
            if (strcmp(next, "--ro") == 0 || strcmp(next, "--rw") == 0 || strcmp(next, "--deny") == 0 ||
                strcmp(next, "--") == 0)
                break;
            i++;
            if (*count < MAX_PATHS - 1)
                list[(*count)++] = next;
        }
    }

    ro[nro] = NULL;
    rw[nrw] = NULL;
    deny[ndeny] = NULL;

    if (!cmd)
    {
        fprintf(stderr, "sandbox_helper: missing '-- <command>'\n");
        return 2;
    }

    char saved_cwd[PATH_MAX];
    bool have_saved_cwd = getcwd(saved_cwd, sizeof(saved_cwd)) != NULL;

#ifdef __linux__
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);

    bool ns_enforced = false;
    bool ns_ok = edc_ns_sandbox_apply(ro, rw, deny, &ns_enforced);

    bool landlock_ok = edc_landlock_sandbox_apply(ro, rw);
    bool seccomp_ok = edc_bpf_sandbox_apply_ex(nrw > 0 ? rw[0] : (nro > 0 ? ro[0] : "/"), !ns_enforced);

    if (verbose())
    {
        fprintf(stderr, "sandbox_helper: ns=%s(%s) landlock=%s seccomp=%s\n", ns_ok ? "on" : "off",
                ns_enforced ? "enforced" : "not-enforced", landlock_ok ? "on" : "off", seccomp_ok ? "on" : "off");
    }
    if (!ns_enforced && !landlock_ok && !seccomp_ok && verbose())
        fprintf(stderr, "sandbox_helper: no kernel sandbox available (path checks only)\n");
#elif defined(__APPLE__)
    char *profile = edc_seatbelt_build_profile(ro, rw, deny, /*strict_read=*/true);
    char *sb_err = NULL;

    if (!profile || !edc_seatbelt_probe(profile, &sb_err))
    {
        log_warn("seatbelt: strict read profile unusable (%s); retrying with reads unrestricted",
                 sb_err ? sb_err : "unknown");
        free(sb_err);
        sb_err = NULL;
        free(profile);

        profile = edc_seatbelt_build_profile(ro, rw, deny, /*strict_read=*/false);
        if (!edc_seatbelt_probe(profile, &sb_err))
        {
            fprintf(stderr, "sandbox_helper: seatbelt unavailable (%s); refusing to run unsandboxed\n",
                    sb_err ? sb_err : "no profile");
            free(sb_err);
            free(profile);
            return 126;
        }
    }
    free(sb_err);
    sb_err = NULL;

    if (!edc_seatbelt_apply(profile, &sb_err))
    {
        fprintf(stderr, "sandbox_helper: sandbox_init failed: %s; refusing to run unsandboxed\n",
                sb_err ? sb_err : "unknown");
        free(sb_err);
        free(profile);
        return 126;
    }
    free(profile);

    if (verbose())
        fprintf(stderr, "sandbox_helper: seatbelt=on\n");
#else
    (void)ro;
    (void)rw;
    (void)deny;
    (void)nro;
    (void)nrw;
    (void)ndeny;
#endif

#ifdef __linux__
    if (have_saved_cwd)
        chdir(saved_cwd);
#else
    (void)saved_cwd;
    (void)have_saved_cwd;
#endif

    char *args[] = {"sh", "-c", (char *)cmd, NULL};
    execvp("/bin/sh", args);

    fprintf(stderr, "sandbox_helper: exec /bin/sh failed: %s\n", strerror(errno));
    return 127;
}
