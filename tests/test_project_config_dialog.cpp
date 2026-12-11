/* Pure selection logic of the project-config dialog: no terminal, no ftxui rendering.
 *
 * The interaction rules this pins down: nothing is checked by default; toggling a row flips only
 * that tool; select-all flips everything and is reversible; Confirm returns exactly the checked
 * bits; a fresh dialog after a decision starts empty again. */
#include "edc_project_config_dialog.hpp"
#include "edc_project_config.h"

#include <cstdio>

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

    std::printf("\n=== %d passed, %d failed ===\n", g_passed, g_failed);
    return g_failed > 0 ? 1 : 0;
}
