#include "edc_log.h"
#include "edc_theme.hpp"
#include "edc_tui_window.hpp"
#include "edc_state_store.h"
#include "edc_recovery.h"
#include "edc_update_cli.h"
#include "edc_version.h"
#include "edc_compat.h"
#include "ftxui/component/loop.hpp"
#include "ftxui/component/screen_interactive.hpp"
#include "uv.h"
#include <cstdlib>
#include <memory>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace ftxui;

namespace
{

int ParseSandboxFlag(int argc, char **argv)
{
    int sandbox_override = -1;
    for (int i = 1; i < argc; i++)
    {
        const std::string arg = argv[i];
        if (arg == "--no-sandbox")
            sandbox_override = 0;
        else if (arg == "--sandbox")
            sandbox_override = 1;
        else if (arg.rfind("--sandbox=", 0) == 0)
        {
            const std::string v = arg.substr(10);
            sandbox_override = (v == "off" || v == "0" || v == "false" || v == "no") ? 0 : 1;
        }
    }
    return sandbox_override;
}

int ParseMemoExtractFlag(int argc, char **argv)
{
    int override = -1;
    for (int i = 1; i < argc; i++)
    {
        const std::string arg = argv[i];
        if (arg == "--memo-extract")
            override = 1;
        else if (arg == "--no-memo-extract")
            override = 0;
    }
    return override;
}

int ParseMcpFlag(int argc, char **argv)
{
    int override = -1;
    for (int i = 1; i < argc; i++)
    {
        const std::string arg = argv[i];
        if (arg == "--no-mcp")
            override = 0;
        else if (arg == "--mcp")
            override = 1;
    }
    return override;
}

bool ParseDebugFlag(int argc, char **argv)
{
    for (int i = 1; i < argc; i++)
        if (std::strcmp(argv[i], "--debug") == 0)
            return true;
    return false;
}

static bool MaybeEnterDbRecovery()
{
    char *home = edc_recovery_app_home();
    if (!home || !*home)
    {
        free(home);
        return false;
    }

    char *reason = NULL;
    edc_recovery_kind kind = edc_recovery_detect(home, &reason);
    if (kind != EDC_RECOVERY_DB)
    {
        free(reason);
        free(home);
        return false;
    }

    bool ok = false;
    if (edc_recovery_confirm(kind, reason))
    {
        struct edc_recovery_plan plan;
        char *perr = NULL;
        if (edc_recovery_prepare(home, kind, reason, &plan, &perr))
        {
            char md_path[1024];
            snprintf(md_path, sizeof(md_path), "%s/RECOVERY.md", plan.scratch_home);
            char *guidance = edc_recovery_guidance(&plan);
            FILE *md = fopen(md_path, "wb");
            if (md)
            {
                fputs(guidance, md);
                fclose(md);
            }
            else
            {
                fprintf(stderr, "edgeclaw: warning: could not write %s\n", md_path);
            }
            free(guidance);

            setenv("EDGECLAW_HOME", plan.scratch_home, 1);
            setenv("EDGECLAW_RECOVERY", "1", 1);
            fprintf(stderr,
                    "\nedgeclaw: recovery mode. Original files are untouched evidence.\n"
                    "Salvage from the copy in: %s\n"
                    "A short guide is at: %s\n",
                    plan.evidence_dir, md_path);
            ok = true;
            edc_recovery_plan_free(&plan);
        }
        else
        {
            fprintf(stderr, "edgeclaw: could not prepare recovery (%s); starting normally.\n",
                    perr ? perr : "unknown error");
        }
        free(perr);
    }
    else
    {
        fprintf(stderr, "edgeclaw: recovery declined; the damaged database was not modified.\n");
        exit(2);
    }

    free(reason);
    free(home);
    return ok;
}

static bool MaybeEnterConfigRecovery()
{
    char *home = edc_recovery_app_home();
    if (!home || !*home)
    {
        free(home);
        return false;
    }

    char *reason = NULL;
    edc_recovery_kind kind = edc_recovery_classify_startup_failure(home, &reason);
    if (kind != EDC_RECOVERY_CONFIG && kind != EDC_RECOVERY_KEY)
    {
        if (reason && reason[0])
            fprintf(stderr, "edgeclaw: %s\n", reason);
        free(reason);
        free(home);
        return false;
    }

    bool ok = false;
    if (edc_recovery_confirm(kind, reason))
    {
        struct edc_recovery_plan plan;
        char *perr = NULL;
        if (edc_recovery_prepare(home, kind, reason, &plan, &perr))
        {
            char md_path[1024];
            snprintf(md_path, sizeof(md_path), "%s/RECOVERY.md", plan.scratch_home);
            char *guidance = edc_recovery_guidance(&plan);
            FILE *md = fopen(md_path, "wb");
            if (md) { fputs(guidance, md); fclose(md); }
            free(guidance);

            setenv("EDGECLAW_HOME", plan.scratch_home, 1);
            setenv("EDGECLAW_SETUP", "1", 1);
            setenv("EDGECLAW_RECOVERY", "1", 1);
            fprintf(stderr,
                    "\nedgeclaw: recovery mode for configuration. Original files are untouched.\n"
                    "The setup wizard will open so you can re-connect.\n"
                    "A short guide is at: %s\n", md_path);
            ok = true;
            edc_recovery_plan_free(&plan);
        }
        else
        {
            fprintf(stderr, "edgeclaw: could not prepare recovery (%s).\n", perr ? perr : "unknown error");
        }
        free(perr);
    }
    free(reason);
    free(home);
    return ok;
}

void HandleTerminationSignal(int)
{
}

void CloseDefaultLoop(uv_loop_t *loop)
{
    uv_walk(
        loop,
        [](uv_handle_t *handle, void *) {
            if (!uv_is_closing(handle))
                uv_close(handle, nullptr);
        },
        nullptr);
    uv_run(loop, UV_RUN_DEFAULT);
    uv_loop_close(loop);
}

}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "--version") == 0)
        {
            edc_version_print(EDC_DB_VERSION, stdout);
            return 0;
        }
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0)
        {
            edc_usage_print(argc > 0 ? argv[0] : "edgeclaw", stdout);
            return 0;
        }
        if (strcmp(argv[i], "--update-check") == 0)
        {
            bool allow_pre = false;
            const char *current_override = nullptr;
            for (int k = 1; k < argc; k++)
            {
                if (strcmp(argv[k], "--pre") == 0 || strcmp(argv[k], "-Pre") == 0)
                    allow_pre = true;
                else if ((strcmp(argv[k], "--current") == 0 || strcmp(argv[k], "-Current") == 0) && k + 1 < argc)
                    current_override = argv[k + 1];
            }
            return edc_update_check_cli(allow_pre, current_override);
        }
    }

#ifdef _WIN32
    ::SetConsoleOutputCP(CP_UTF8);
    ::SetConsoleCP(CP_UTF8);
#endif

    const int sandbox_override = ParseSandboxFlag(argc, argv);
    const int memo_extract_override = ParseMemoExtractFlag(argc, argv);
    const int mcp_override = ParseMcpFlag(argc, argv);

    (void)MaybeEnterDbRecovery();

    /* Must precede edc_log_init(): it decides the file callback's log level. */
    if (ParseDebugFlag(argc, argv))
        edc_log_set_debug(true);

    edc_log_init();

    edc::theme::InitColorSupport();

    edc::theme::Init();

    uv_loop_t *default_loop = uv_default_loop();

    int exit_code = 0;
    {
        auto screen = ScreenInteractive::Fullscreen();
        auto window = std::make_shared<edc::TUIWindow>(sandbox_override, memo_extract_override, mcp_override);

        if (!window->Ready() && getenv("EDGECLAW_HOME") == nullptr)
        {
            if (MaybeEnterConfigRecovery())
                window = std::make_shared<edc::TUIWindow>(sandbox_override, memo_extract_override, mcp_override);
        }

        if (!window->Ready())
        {
            const char *log = edc_log_path();
            fprintf(stderr,
                    "edgeclaw: failed to start.\n"
                    "A fresh install has to be configured once interactively (run "
                    "`edgeclaw` in a terminal); without one, the master key must come "
                    "from EDGECLAW_MASTER_KEY.\n");
            if (log && log[0])
                fprintf(stderr, "The reason is in %s\n", log);
            else
                fprintf(stderr, "The reason was logged, but the log file could not be opened.\n");
            exit_code = 1;
        }
        else
        {
            window->SetScreen(&screen);
            screen.ForceHandleCtrlC(false);
            uint64_t events_seen = 0;
            ftxui::Component component = window;
            component |= CatchEvent([&](Event e) -> bool {
                events_seen++;
                if (e == Event::CtrlC)
                {
                    if (window->OnInterrupt())
                        screen.Exit();
                    return true;
                }
                return false;
            });

            ::signal(SIGINT, HandleTerminationSignal);
            ::signal(SIGTERM, HandleTerminationSignal);

            ftxui::Loop loop(&screen, component);
            while (!loop.HasQuitted())
            {
                const uint64_t before = events_seen;
                loop.RunOnce();
                window->TickAnimations();
                if (events_seen == before)
                    std::this_thread::sleep_for(std::chrono::milliseconds(16));
            }
        }
    }

    ::signal(SIGINT, SIG_DFL);
    ::signal(SIGTERM, SIG_DFL);

    edc_log_close();
    CloseDefaultLoop(default_loop);
    return exit_code;
}
