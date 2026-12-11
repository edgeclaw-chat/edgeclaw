/* Pure selection logic of the project-config dialog: no terminal, no ftxui rendering.
 *
 * The interaction rules this pins down: nothing is checked by default; toggling a row flips only
 * that tool; select-all flips everything and is reversible; Confirm returns exactly the checked
 * bits; a fresh dialog after a decision starts empty again. */
#include "edc_project_config_dialog.hpp"
#include "edc_project_config.h"

#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/screen.hpp"

#include <cstdio>
#include <string>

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

using edc::ui::ProjectConfigSelection;

int main(void)
{
    const unsigned all = EDC_PROJECT_EDGECLAW | EDC_PROJECT_PI | EDC_PROJECT_OPENCODE | EDC_PROJECT_CLAUDE;

    {
        ProjectConfigSelection s(all);
        CHECK(s.found() == all, "all four tools are found");
        CHECK(s.checked() == 0, "nothing is checked by default");
        CHECK(!s.all_checked(), "not all checked initially");
        CHECK(s.cursor_count() == 7, "4 rows + select-all + confirm + cancel");
    }

    {
        ProjectConfigSelection s(all);
        s.Toggle(EDC_PROJECT_PI);
        CHECK(s.checked() == EDC_PROJECT_PI, "toggling a row checks only that tool");
        s.Toggle(EDC_PROJECT_PI);
        CHECK(s.checked() == 0, "toggling again unchecks it");
        s.Toggle(EDC_PROJECT_OPENCODE);
        CHECK(s.checked() == EDC_PROJECT_OPENCODE, "a different row is independent");
    }

    {
        ProjectConfigSelection s(all);
        s.ToggleAll();
        CHECK(s.checked() == all, "select-all checks every found tool");
        CHECK(s.all_checked(), "all_checked reflects the toggle");
        s.ToggleAll();
        CHECK(s.checked() == 0, "select-all again deselects everything");
    }

    {
        /* Found subset: select-all only covers what was found. */
        const unsigned subset = EDC_PROJECT_EDGECLAW | EDC_PROJECT_CLAUDE;
        ProjectConfigSelection s(subset);
        CHECK(s.cursor_count() == 5, "2 found rows + 3 controls");
        s.ToggleAll();
        CHECK(s.checked() == subset, "select-all covers only found tools");
        s.Toggle(EDC_PROJECT_PI); /* not found */
        CHECK(s.checked() == subset, "toggling an unfound tool is a no-op");
        s.Toggle(EDC_PROJECT_CLAUDE);
        CHECK(s.checked() == EDC_PROJECT_EDGECLAW, "unchecking one found tool leaves the other");
    }

    {
        /* Cursor walk: Activate on a row toggles it; on select-all toggles all; on the last two
         * controls it closes. */
        ProjectConfigSelection s(EDC_PROJECT_EDGECLAW | EDC_PROJECT_PI);
        CHECK(s.cursor() == 0, "cursor starts on the first row");
        CHECK(!s.Activate(), "activating a row does not close");
        CHECK(s.checked() == EDC_PROJECT_EDGECLAW, "first row toggled");
        s.Move(1);
        CHECK(!s.Activate(), "second row does not close");
        CHECK(s.checked() == (EDC_PROJECT_EDGECLAW | EDC_PROJECT_PI), "second row toggled");
        s.Move(1);
        CHECK(!s.Activate(), "select-all row does not close");
        CHECK(s.checked() == 0, "select-all deselects (all were checked)");
        /* cursor is currently 2 (select-all); one more lands on Confirm (index 3). */
        s.Move(1);
        CHECK(s.cursor() == 3, "cursor on Confirm");
        CHECK(s.Activate(), "Confirm closes");
    }

    /* ── the Widget: render + event routing ────────────────────────────────
     * Drive the component directly (no terminal), the way test_update_dialog does. This covers
     * Draw (all tool names, marks, select-all, buttons) and OnEvent's branches. */
    {
        using edc::ui::ProjectConfigDialog;
        unsigned decided = 999;
        int decides = 0;
        ProjectConfigDialog dlg([&](unsigned chosen) { decided = chosen; decides++; });

        CHECK(!dlg.IsOpen(), "a fresh dialog is closed");
        CHECK(!dlg.OnEvent(::ftxui::Event::Return), "a closed dialog consumes nothing");

        dlg.Open("/work/repo", all);
        CHECK(dlg.IsOpen(), "Open makes it visible");
        {
            auto screen = ::ftxui::Screen::Create(::ftxui::Dimension::Fixed(72), ::ftxui::Dimension::Fixed(20));
            ::ftxui::Render(screen, dlg.Render());
            const std::string frame = screen.ToString();
            CHECK(frame.find("edgeclaw") != std::string::npos, "render lists edgeclaw");
            CHECK(frame.find("opencode") != std::string::npos, "render lists opencode");
            CHECK(frame.find("Select all") != std::string::npos, "render shows the select-all toggle");
            CHECK(frame.find("\xE2\x9C\x93") == std::string::npos, "no tick marks when nothing is checked");
            CHECK(frame.find("load") != std::string::npos && frame.find("cancel") != std::string::npos,
                  "render shows the /connect-style key hint line");
        }

        /* Cursor starts at 0. Space/Return on a row toggles it; arrow keys (both arrows and
         * vim j/k) move. Reopen between phases to reset the cursor deterministically. */
        CHECK(dlg.OnEvent(::ftxui::Event::Character(' ')), "Space is consumed on a row");
        CHECK(dlg.OnEvent(::ftxui::Event::ArrowDown), "ArrowDown is consumed");
        CHECK(dlg.OnEvent(::ftxui::Event::Character(' ')), "Space toggles the second row");
        CHECK(dlg.OnEvent(::ftxui::Event::Character('j')), "vim down is consumed");
        CHECK(dlg.OnEvent(::ftxui::Event::ArrowUp), "ArrowUp is consumed");
        CHECK(dlg.OnEvent(::ftxui::Event::Character('k')), "vim up is consumed");

        /* Select-all is cursor index 4 (four found rows: 0..3, then all/load/cancel). */
        dlg.Open("/work/repo", all); /* reset cursor to 0 */
        for (int i = 0; i < 4; i++)
            dlg.OnEvent(::ftxui::Event::ArrowDown);
        CHECK(dlg.OnEvent(::ftxui::Event::Return), "Return on select-all is consumed");
        CHECK(decides == 0, "select-all does not decide");
        {
            auto screen = ::ftxui::Screen::Create(::ftxui::Dimension::Fixed(72), ::ftxui::Dimension::Fixed(20));
            ::ftxui::Render(screen, dlg.Render());
            CHECK(screen.ToString().find("\xE2\x9C\x93") != std::string::npos,
                  "render shows /connect-style ticks after select-all");
        }
        dlg.OnEvent(::ftxui::Event::ArrowDown); /* -> 5 = Load */
        CHECK(dlg.OnEvent(::ftxui::Event::Return), "Return on Load is consumed");
        CHECK(decides == 1, "Confirm fired the decide callback once");
        CHECK(decided == all, "Confirm returned all checked tools");
        CHECK(!dlg.IsOpen(), "Confirm closes the dialog");

        /* Cancel path: reopen, walk to Cancel (index 6), confirm => chosen 0. */
        decided = 999;
        dlg.Open("/work/repo", all);
        for (int i = 0; i < 6; i++)
            dlg.OnEvent(::ftxui::Event::ArrowDown); /* -> 6 = Cancel */
        CHECK(dlg.OnEvent(::ftxui::Event::Return), "Return on Cancel is consumed");
        CHECK(decides == 2 && decided == 0, "Cancel decides load-none (0)");

        /* Escape path. */
        decided = 999;
        dlg.Open("/work/repo", all);
        CHECK(dlg.OnEvent(::ftxui::Event::Escape), "Escape is consumed while open");
        CHECK(decides == 3 && decided == 0, "Escape also decides load-none");

        /* Open itself just stores state; the caller (TUIWindow) gates empty prompts. */
        dlg.Open("", 0);
        CHECK(dlg.IsOpen(), "Open sets visibility (caller validates the arguments)");

        /* Render a subset to exercise the skip path in Draw/ToolName. */
        dlg.Open("/work/other", EDC_PROJECT_PI | EDC_PROJECT_CLAUDE);
        {
            auto screen = ::ftxui::Screen::Create(::ftxui::Dimension::Fixed(72), ::ftxui::Dimension::Fixed(20));
            ::ftxui::Render(screen, dlg.Render());
            const std::string frame = screen.ToString();
            CHECK(frame.find("pi") != std::string::npos, "render lists pi for a subset");
            CHECK(frame.find("claude") != std::string::npos, "render lists claude for a subset");
            CHECK(frame.find("edgeclaw") == std::string::npos, "render skips tools not found");
        }
    }

    std::printf("\n=== %d passed, %d failed ===\n", g_passed, g_failed);
    return g_failed > 0 ? 1 : 0;
}
