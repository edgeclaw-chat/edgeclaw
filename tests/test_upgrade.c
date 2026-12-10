/* Deciding whether an upgrade can be delegated, and what to run.
 *
 * Everything here is offline and pure: a path maps to a method, and (method, path, tag, dir)
 * maps to an argv. Those are the decisions that can be silently wrong -- an over-eager match
 * runs an installer against a directory nobody meant it to touch -- so they are pinned by
 * table rather than checked by hand.
 *
 * The rules exist because the installer is the only thing that knows how to fetch a release,
 * check its checksum and replace the binary atomically. This module's whole job is to hand it
 * the work and to say "no" when that is not safe.
 */

#include "edc_upgrade.h"
#include "sds.h"
#include "test_fs_util.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <unistd.h> /* symlink */
#endif

static int g_passed = 0;
static int g_failed = 0;

#define CHECK(cond, msg)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (cond)                                                                                                      \
            g_passed++;                                                                                                \
        else                                                                                                           \
        {                                                                                                              \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);                                              \
            g_failed++;                                                                                                \
        }                                                                                                              \
    } while (0)

static void expect_method(const char *exe, const char *home, edc_upgrade_method want, const char *label)
{
    const edc_upgrade_method got = edc_upgrade_detect(exe, home);
    if (got != want)
        fprintf(stderr, "  %s: got %s, want %s\n", label, edc_upgrade_method_name(got), edc_upgrade_method_name(want));
    CHECK(got == want, label);
}

/* Compare an argv with the expected words. |want| is NULL-terminated. */
static void expect_argv(edc_upgrade_method m, const char *script, const char *tag, const char *dir,
                        const char *const *want, const char *label)
{
    sds *got = edc_upgrade_argv(m, script, tag, dir);
    if (!want)
    {
        CHECK(got == NULL, label);
        if (got)
            edc_upgrade_argv_free(got);
        return;
    }
    if (!got)
    {
        fprintf(stderr, "  %s: got NULL argv\n", label);
        CHECK(false, label);
        return;
    }
    int i = 0;
    bool ok = true;
    for (; want[i]; i++)
    {
        if (!got[i] || strcmp(got[i], want[i]) != 0)
        {
            fprintf(stderr, "  %s: argv[%d] = %s, want %s\n", label, i, got[i] ? got[i] : "(null)", want[i]);
            ok = false;
            break;
        }
    }
    if (ok && got[i] != NULL)
    {
        fprintf(stderr, "  %s: argv has extra entries after %d\n", label, i);
        ok = false;
    }
    CHECK(ok, label);
    edc_upgrade_argv_free(got);
}

int main(void)
{
    /* ── the executable's directory decides everything ────────────────────── */
    expect_method("/home/u/.local/bin/edgeclaw", "/home/u", EDC_UPGRADE_METHOD_INSTALLER,
                  "the installer's default target is recognised");
    expect_method("/home/u/bin/edgeclaw", "/home/u", EDC_UPGRADE_METHOD_INSTALLER,
                  "the conventional per-user bin is recognised");

    /* A trailing separator must not change the answer: edc_path_dirname may hand one back,
     * and a path spelled with one names the same directory. */
    expect_method("/home/u/.local/bin/edgeclaw", "/home/u/", EDC_UPGRADE_METHOD_INSTALLER,
                  "a trailing separator on home changes nothing");

    /* ── and everything else must NOT be recognised ───────────────────────────
     * This is the half that matters. Matching too eagerly means running an installer
     * against a directory that nobody put the binary in. */
    expect_method("/usr/local/bin/edgeclaw", "/home/u", EDC_UPGRADE_METHOD_UNKNOWN, "a system-wide install is unknown");
    expect_method("/opt/edgeclaw/edgeclaw", "/home/u", EDC_UPGRADE_METHOD_UNKNOWN, "/opt is unknown");
    expect_method("/home/u/workspace/github/edgeclaw/bazel-bin/src/tui/edgeclaw", "/home/u",
                  EDC_UPGRADE_METHOD_UNKNOWN, "a build tree is unknown");
    expect_method("/home/u/.local/bin-backup/edgeclaw", "/home/u", EDC_UPGRADE_METHOD_UNKNOWN,
                  "a sibling directory that merely STARTS with the same name is unknown");
    expect_method("/tmp/home/u/.local/bin/edgeclaw", "/home/u", EDC_UPGRADE_METHOD_UNKNOWN,
                  "the right suffix inside an unrelated directory is unknown");
    expect_method("/home/other/.local/bin/edgeclaw", "/home/u", EDC_UPGRADE_METHOD_UNKNOWN,
                  "another user's install directory is unknown");
    expect_method("/home/u/.local/bin/nested/edgeclaw", "/home/u", EDC_UPGRADE_METHOD_UNKNOWN,
                  "a subdirectory of the install directory is unknown");

    /* ── degenerate input never claims it can upgrade ─────────────────────── */
    expect_method(NULL, "/home/u", EDC_UPGRADE_METHOD_UNKNOWN, "a missing path is unknown");
    expect_method("", "/home/u", EDC_UPGRADE_METHOD_UNKNOWN, "an empty path is unknown");
    expect_method("/home/u/.local/bin/edgeclaw", NULL, EDC_UPGRADE_METHOD_UNKNOWN, "a missing home is unknown");
    expect_method("/home/u/.local/bin/edgeclaw", "", EDC_UPGRADE_METHOD_UNKNOWN, "an empty home is unknown");
    /* A bare filename has no directory to compare, so it cannot be recognised. */
    expect_method("edgeclaw", "/home/u", EDC_UPGRADE_METHOD_UNKNOWN, "a bare filename is unknown");

    /* ── the command ──────────────────────────────────────────────────────── */
#if !defined(_WIN32)
    {
        static const char *const want[] = {"sh", "/tmp/x/install.sh", "--tag", "v1.2.3", "--dir", "/home/u/.local/bin",
                                           NULL};
        expect_argv(EDC_UPGRADE_METHOD_INSTALLER, "/tmp/x/install.sh", "v1.2.3", "/home/u/.local/bin", want,
                    "the installer command carries the script, the tag and the directory");

        /* The tag reaches the installer verbatim -- including a pre-release suffix, which is
         * what this project's tags look like. */
        static const char *const pre[] = {"sh", "/tmp/x/install.sh", "--tag", "v1.0.1-rc.1", "--dir", "/home/u/.local/bin",
                                          NULL};
        expect_argv(EDC_UPGRADE_METHOD_INSTALLER, "/tmp/x/install.sh", "v1.0.1-rc.1", "/home/u/.local/bin", pre,
                    "a pre-release tag is passed through unchanged");

        /* A path with a space survives: this is argv, not a shell string, so no quoting is
         * needed and none is added. */
        static const char *const spaced[] = {"sh", "/tmp/a b/install.sh", "--tag", "v1.2.3", "--dir", "/home/u/my bin",
                                             NULL};
        expect_argv(EDC_UPGRADE_METHOD_INSTALLER, "/tmp/a b/install.sh", "v1.2.3", "/home/u/my bin", spaced,
                    "a path containing a space stays one argument");

        /* ── nothing is produced when it could not be run ────────────────── */
        expect_argv(EDC_UPGRADE_METHOD_UNKNOWN, "/tmp/x/install.sh", "v1.2.3", "/home/u/.local/bin", NULL,
                    "an unknown method produces no command");
        expect_argv(EDC_UPGRADE_METHOD_INSTALLER, NULL, "v1.2.3", "/d", NULL, "a missing script path produces no command");
        expect_argv(EDC_UPGRADE_METHOD_INSTALLER, "", "v1.2.3", "/d", NULL, "an empty script path produces no command");
        expect_argv(EDC_UPGRADE_METHOD_INSTALLER, "/s", NULL, "/d", NULL, "a missing tag produces no command");
        expect_argv(EDC_UPGRADE_METHOD_INSTALLER, "/s", "", "/d", NULL, "an empty tag produces no command");
        expect_argv(EDC_UPGRADE_METHOD_INSTALLER, "/s", "v1.2.3", NULL, NULL, "a missing dir produces no command");
        expect_argv(EDC_UPGRADE_METHOD_INSTALLER, "/s", "v1.2.3", "", NULL, "an empty dir produces no command");
    }
#else
    {
        /* Windows runs the PowerShell installer. The flags that matter are pinned here
         * because each one has a failure mode when absent:
         *   -NoProfile        a profile that prints would corrupt the captured output;
         *   -NonInteractive   a prompt would hang until the timeout (stdin is not a terminal);
         *   -ExecutionPolicy  the default policy refuses unsigned scripts. */
        static const char *const want[] = {"powershell", "-NoProfile", "-NonInteractive", "-ExecutionPolicy",
                                           "Bypass",     "-File",      "C:\\tmp\\install.ps1", "-Tag",
                                           "v1.2.3",     "-Dir",        "C:\\Users\\u\\bin",   NULL};
        expect_argv(EDC_UPGRADE_METHOD_INSTALLER, "C:\\tmp\\install.ps1", "v1.2.3", "C:\\Users\\u\\bin", want,
                    "the PowerShell command carries the script, the tag and the directory");

        /* A pre-release tag reaches the script verbatim. */
        static const char *const pre[] = {"powershell", "-NoProfile", "-NonInteractive", "-ExecutionPolicy",
                                          "Bypass",     "-File",      "C:\\tmp\\install.ps1", "-Tag",
                                          "v1.0.1-rc.1", "-Dir",       "C:\\Users\\u\\bin",   NULL};
        expect_argv(EDC_UPGRADE_METHOD_INSTALLER, "C:\\tmp\\install.ps1", "v1.0.1-rc.1", "C:\\Users\\u\\bin", pre,
                    "a pre-release tag is passed through unchanged");

        /* A path with a space is one argument: argv, not a command line string, so no quoting
         * is needed and none is added (and none would survive if it were). */
        static const char *const spaced[] = {"powershell", "-NoProfile", "-NonInteractive", "-ExecutionPolicy",
                                             "Bypass",     "-File",      "C:\\a b\\install.ps1", "-Tag",
                                             "v1.2.3",     "-Dir",        "C:\\Users\\u\\my bin", NULL};
        expect_argv(EDC_UPGRADE_METHOD_INSTALLER, "C:\\a b\\install.ps1", "v1.2.3", "C:\\Users\\u\\my bin", spaced,
                    "a path containing a space stays one argument");

        expect_argv(EDC_UPGRADE_METHOD_UNKNOWN, "C:\\tmp\\install.ps1", "v1.2.3", "C:\\d", NULL,
                    "an unknown method produces no command");
        expect_argv(EDC_UPGRADE_METHOD_INSTALLER, NULL, "v1.2.3", "C:\\d", NULL,
                    "a missing script path produces no command");
        expect_argv(EDC_UPGRADE_METHOD_INSTALLER, "", "v1.2.3", "C:\\d", NULL,
                    "an empty script path produces no command");
        expect_argv(EDC_UPGRADE_METHOD_INSTALLER, "C:\\s", NULL, "C:\\d", NULL, "a missing tag produces no command");
        expect_argv(EDC_UPGRADE_METHOD_INSTALLER, "C:\\s", "", "C:\\d", NULL, "an empty tag produces no command");
        expect_argv(EDC_UPGRADE_METHOD_INSTALLER, "C:\\s", "v1.2.3", NULL, NULL, "a missing dir produces no command");
        expect_argv(EDC_UPGRADE_METHOD_INSTALLER, "C:\\s", "v1.2.3", "", NULL, "an empty dir produces no command");
    }
#endif

    /* ── the installer filename is per platform ───────────────────────────── */
    {
        const char *fn = edc_upgrade_installer_filename();
        CHECK(fn != NULL && fn[0] != '\0', "an installer filename is always reported");
#if defined(_WIN32)
        CHECK(strcmp(fn, "install.ps1") == 0, "Windows uses the PowerShell installer");
#else
        CHECK(strcmp(fn, "install.sh") == 0, "POSIX uses the sh installer");
#endif
        /* Every shipped platform has a native installer, so an upgrade is always offerable --
         * what differs is which script runs. */
        CHECK(edc_upgrade_supported(), "this platform can upgrade");
    }

    /* ── the manual fallback always says something usable ─────────────────── */
    {
        sds hint = edc_upgrade_manual_hint("v1.2.3");
        CHECK(hint && strstr(hint, "v1.2.3") != NULL, "the manual hint names the version");
        CHECK(hint && strstr(hint, edc_upgrade_installer_filename()) != NULL,
              "the manual hint names the platform's installer");
        /* It must be pinned to the tag, not a moving branch -- the same rule the automated
         * path follows. */
        CHECK(hint && strstr(hint, "/v1.2.3/tools/") != NULL, "the manual hint is pinned to the tag");

        /* The release page is the route that needs nothing installed -- no curl, no shell.
         * It is the only one available to a user who installed by unpacking an archive, and
         * that user is exactly who needs a manual hint. */
        CHECK(hint && strstr(hint, "releases/tag/v1.2.3") != NULL,
              "the manual hint points at the release page, which needs no tools");

#if defined(_WIN32)
        /* `powershell -File <url>` fails: -File takes a local path. This assertion exists
         * because that is what the hint used to say, and nothing else would have caught it. */
        CHECK(hint && strstr(hint, "-File http") == NULL, "the Windows hint does not pass a URL to -File");
        CHECK(hint && strstr(hint, "-OutFile") != NULL, "the Windows hint downloads to a local file first");

        /* The downloaded script used to be run with a bare `& "$env:TEMP\....ps1"`,
         * which dies on a stock Windows before the script starts: the default execution
         * policy is Restricted and refuses to load any .ps1. It has to be
         * `powershell -ExecutionPolicy Bypass -File`, the same way edc_upgrade_argv() runs
         * it for an automatic upgrade -- and a hint that asked the user to loosen a
         * machine-wide policy first would be advice a default install cannot follow. */
        CHECK(hint && strstr(hint, "-ExecutionPolicy Bypass") != NULL,
              "the Windows hint bypasses the execution policy for that one process");
        CHECK(hint && strstr(hint, "\n  & ") == NULL,
              "the Windows hint does not run the script with a bare call operator");
#else
        /* curl may be absent; the release page above is the fallback, and install.sh says so
         * itself when neither curl nor wget is present. */
        CHECK(hint && strstr(hint, "curl") != NULL, "the POSIX hint offers the curl shortcut");
#endif
        sdsfree(hint);
    }
    {
        /* With no version yet (a failed check), the hint still has to read sensibly. */
        sds hint = edc_upgrade_manual_hint(NULL);
        CHECK(hint && strstr(hint, "<version>") != NULL, "a versionless hint uses a placeholder");
        sdsfree(hint);
    }

    /* ── reasons are never NULL, whatever the method ──────────────────────── */
    CHECK(edc_upgrade_unavailable_reason(EDC_UPGRADE_METHOD_UNKNOWN) != NULL, "unknown has a reason");
    CHECK(edc_upgrade_unavailable_reason(EDC_UPGRADE_METHOD_INSTALLER) != NULL, "installer has a reason");
    CHECK(edc_upgrade_unavailable_reason((edc_upgrade_method)999) != NULL, "an out-of-range method has a reason");

    /* ── symlinked install locations ────────────────────────────────────────
     * The OS hands us the executable's REAL path (/proc/self/exe is already resolved), but
     * $HOME keeps whatever spelling the user set -- often a symlink. When ~/.local/bin itself
     * is a symlink to somewhere else, the pure comparison sees two different strings and says
     * UNKNOWN, silently disabling self-upgrade. The resolved wrapper has to follow the link
     * on BOTH sides so they name the same directory again. */
#ifndef _WIN32
    {
        char tmpl[1024];
        char *root = mkdtemp(test_tmp_template(tmpl, sizeof(tmpl), "edc-upgrade-symlink"));
        CHECK(root != NULL, "a scratch directory was created for the symlink fixture");
        if (root)
        {
            /* Layout, built in dependency order:
             *   <root>/real/bin/edgeclaw          the real binary
             *   <root>/home/.local                a real directory
             *   <root>/home/.local/bin -> ../../real/bin   (symlink)
             *   <root>/home-link -> home          (symlinked $HOME)
             * The exe path is the OS-resolved REAL path; HOME keeps the symlinked spelling.
             * Both sides must resolve to <root>/real/bin for self-upgrade to be recognised. */
            char home[1200], home_local[1200], real_bin[1200], real_exe[1200], link_bin[1200], link_exe[1200];
            snprintf(home, sizeof(home), "%s/home", root);
            snprintf(home_local, sizeof(home_local), "%s/home/.local", root);
            snprintf(real_bin, sizeof(real_bin), "%s/real/bin", root);
            snprintf(real_exe, sizeof(real_exe), "%s/real/bin/edgeclaw", root);
            snprintf(link_bin, sizeof(link_bin), "%s/home/.local/bin", root);
            snprintf(link_exe, sizeof(link_exe), "%s/home/.local/bin/edgeclaw", root);

            test_mkdir_p(real_bin);
            test_mkdir_p(home_local);
            {
                FILE *f = fopen(real_exe, "wb");
                CHECK(f != NULL, "the fixture binary exists at its real path");
                if (f)
                {
                    fputs("not really a binary", f);
                    fclose(f);
                }
            }
            CHECK(symlink("../../real/bin", link_bin) == 0, "symlink ~/.local/bin -> ../../real/bin was created");
            {
                /* Anti-hole assertions -- prove the fixture really reproduces the bug: the
                 * PURE detector mismatches a real exe path against the symlinked HOME spelling.
                 * If either ever becomes INSTALLER, this test is not exercising the fix. */
                CHECK(edc_upgrade_detect(real_exe, home) == EDC_UPGRADE_METHOD_UNKNOWN,
                      "the pure detector misses a symlinked ~/.local/bin (fixture is live)");
                /* When BOTH sides keep the same spelling the pure detector already matches --
                 * the mismatch only appears once the exe is the OS-resolved real path. */
                CHECK(edc_upgrade_detect(link_exe, home) == EDC_UPGRADE_METHOD_INSTALLER,
                      "the pure detector matches two identically-spelled paths");

                /* The resolved wrapper must follow the link on the HOME side and recognise it. */
                CHECK(edc_upgrade_detect_resolved(real_exe, home) == EDC_UPGRADE_METHOD_INSTALLER,
                      "the resolved detector recognises a symlinked ~/.local/bin");
                CHECK(edc_upgrade_detect_resolved(link_exe, home) == EDC_UPGRADE_METHOD_INSTALLER,
                      "the resolved detector recognises an exe reached through a symlink");

                /* A symlink on $HOME itself must behave the same way. */
                char home_link[1200];
                snprintf(home_link, sizeof(home_link), "%s/home-link", root);
                if (symlink("home", home_link) == 0)
                    CHECK(edc_upgrade_detect_resolved(real_exe, home_link) == EDC_UPGRADE_METHOD_INSTALLER,
                          "the resolved detector recognises a symlinked $HOME");
                else
                    CHECK(false, "symlink $HOME -> home was created");

                /* Realpath failure must degrade gracefully to the pure answer, not crash. */
                CHECK(edc_upgrade_detect_resolved("/no/such/path/edgeclaw", "/no/such/home") ==
                          EDC_UPGRADE_METHOD_UNKNOWN,
                      "an unresolvable path degrades to UNKNOWN");
            }
            test_rm_rf(root);
        }
    }
#else
    /* Creating symlinks on Windows needs a privilege or Developer Mode; skip there rather than
     * fail. The pure table above still pins the detection rules on every platform. */
    printf("  (skip: symlink fixture needs privilege on Windows)\n");
#endif

    printf("\n=== %d passed, %d failed ===\n", g_passed, g_failed);
    return g_failed > 0 ? 1 : 0;
}
