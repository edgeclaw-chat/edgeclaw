/* Project-MCP selection dialog: server-level decisions and the native ftxui controls.
 *
 * Pins down: decision JSON round-trips at server granularity; the dialog lists the actual server
 * names (not just tool categories); native Checkbox/Button respond to keyboard and mouse; Select
 * all flips every server; Confirm returns exactly the chosen "tool/name" keys. */
#include "edc_project_config_dialog.hpp"

#include "ftxui/component/event.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/screen.hpp"

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

static int g_passed = 0;
static int g_failed = 0;

#define CHECK(cond, msg)                                                                               \
    do                                                                                                 \
    {                                                                                                  \
        if (cond)                                                                                      \
            g_passed++;                                                                                \
        else                                                                                           \
        {                                                                                              \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);                        \
            g_failed++;                                                                                \
        }                                                                                              \
    } while (0)

static std::string Frame(edc::ui::ProjectConfigDialog &dlg, int w = 72, int h = 20)
{
    auto screen = ::ftxui::Screen::Create(::ftxui::Dimension::Fixed(w), ::ftxui::Dimension::Fixed(h));
    ::ftxui::Render(screen, dlg.Render());
    return screen.ToString();
}

int main(void)
{
    /* (decision JSON/parse is covered in the C test test_project_config.c) */

    /* ── the dialog: real ftxui Checkbox per server ──────────────────────── */
    {
        using edc::ui::ProjectConfigDialog;
        std::string decided = "<none>";
        int decides = 0;
        ProjectConfigDialog dlg([&](const std::string &keys) { decided = keys; decides++; });

        CHECK(!dlg.IsOpen(), "a fresh dialog is closed");
        CHECK(!dlg.OnEvent(::ftxui::Event::Return), "a closed dialog consumes nothing");

        /* findings = newline-separated "key|display". Three servers, two tools. */
        dlg.Open("/work/repo", "edgeclaw/everything|everything\npi/filesystem|filesystem\nedgeclaw/echo|echo");
        CHECK(dlg.IsOpen(), "Open makes it visible");

        std::string frame = Frame(dlg);
        CHECK(frame.find("everything") != std::string::npos, "render lists the everything server by name");
        CHECK(frame.find("filesystem") != std::string::npos, "render lists the filesystem server by name");
        CHECK(frame.find("echo") != std::string::npos, "render lists the echo server by name");
        CHECK(frame.find("Select all") != std::string::npos, "render shows the native select-all checkbox");
        CHECK(frame.find("\xE2\x9C\x93") == std::string::npos, "nothing ticked initially");

        /* Keyboard: focus starts on the first checkbox; Space toggles it. Tab advances. */
        CHECK(dlg.OnEvent(::ftxui::Event::Character(' ')), "Space toggles the focused checkbox");
        frame = Frame(dlg);
        CHECK(frame.find("\xE2\x9C\x93") != std::string::npos, "a tick appears after toggling");
        CHECK(dlg.OnEvent(::ftxui::Event::Tab), "Tab moves to the next control");
        CHECK(dlg.OnEvent(::ftxui::Event::Character(' ')), "Space toggles the second checkbox");

        /* Confirm: walk DOWN to the Load button (regression: Up/Down must reach the buttons,
         * not require Left/Right). Focus order is checkbox0,1,2, select-all, Load, Cancel;
         * from the 2nd checkbox, 3 ArrowDowns land on Load. */
        for (int i = 0; i < 3; i++)
            dlg.OnEvent(::ftxui::Event::ArrowDown);
        CHECK(dlg.OnEvent(::ftxui::Event::Return), "Enter activates the Load button reached by Down");
        CHECK(decides == 1, "Confirm fired the decide callback once");
        CHECK(decided == "edgeclaw/everything,pi/filesystem", "Confirm returned exactly the chosen server keys");
        CHECK(!dlg.IsOpen(), "Confirm closes the dialog");

        /* Select-all path: reopen, focus the select-all checkbox (3 Tabs from first row), toggle. */
        decided = "<none>";
        dlg.Open("/work/repo", "edgeclaw/everything|everything\npi/filesystem|filesystem");
        /* 2 server checkboxes then Select-all: two Downs from the first row. */
        for (int i = 0; i < 2; i++)
            dlg.OnEvent(::ftxui::Event::ArrowDown);
        CHECK(dlg.OnEvent(::ftxui::Event::Character(' ')), "Space toggles Select all");
        frame = Frame(dlg);
        int ticks = 0;
        for (size_t p = 0; (p = frame.find("\xE2\x9C\x93", p)) != std::string::npos; p += 3)
            ticks++;
        CHECK(ticks >= 3, "Select all ticks every server plus the select-all row");

        /* Cancel via Escape. */
        dlg.Open("/work/repo", "edgeclaw/everything|everything");
        CHECK(dlg.OnEvent(::ftxui::Event::Escape), "Escape is consumed while open");
        CHECK(decides == 2 && decided.empty(), "Escape decides load-none (empty keys)");
    }

    std::printf("\n=== %d passed, %d failed ===\n", g_passed, g_failed);
    return g_failed > 0 ? 1 : 0;
}
