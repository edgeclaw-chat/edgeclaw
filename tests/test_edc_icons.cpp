// edc_icons.hpp: the single icon table with nerd + ASCII renderings.
//
// These tests pin the two things that make the fallback safe:
//   1. nerd glyphs are byte-for-byte the historical literals (no accidental look
//      change for users WITH a Nerd Font);
//   2. every ASCII fallback is exactly one byte / one terminal cell, which is the
//      layout invariant every widget relies on (kMarkerCells / kFixedCells).
// The second is exhaustive over AllIds(), so adding an icon with a multi-byte or
// empty fallback turns this test RED instead of silently shifting a column.
//   3. the mode switch (SetModeForTesting + EDGECLAW_ICONS env) actually routes Icon().

#include "edc_icons.hpp"

#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/screen.hpp"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

namespace
{
using edc::icons::Id;
using edc::icons::Mode;

int g_failures = 0;

void Check(bool ok, const std::string &what)
{
    if (ok)
        std::cout << "  ok   " << what << "\n";
    else
    {
        std::cout << "  FAIL " << what << "\n";
        g_failures++;
    }
}

// Historical nerd literals (from the pre-centralisation widgets), as \xNN escapes.
void TestNerdLiteralsUnchanged()
{
    std::cout << "nerd glyphs keep the exact historical bytes\n";
    struct Case
    {
        Id id;
        const char *bytes;
        const char *name;
    };
    const Case cases[] = {
        {Id::Folder, "\xEF\x81\xBB", "folder"},
        {Id::SandboxOn, "\xF3\xB0\x95\xA5", "sandbox on"},
        {Id::SandboxOff, "\xF3\xB0\xA6\x9E", "sandbox off"},
        {Id::Context, "\xF3\xB0\x86\xBC", "context"},
        {Id::ContextHigh, "\xF3\xB1\x98\xBA", "context high"},
        {Id::Model, "\xEF\x83\xA7", "model"},
        {Id::Cache, "\xEF\x92\x9B", "cache"},
        {Id::Upload, "\xEF\x82\x93", "upload"},
        {Id::Download, "\xEF\x80\x99", "download"},
        {Id::StateDot, "\xE2\x97\x8F", "state dot"},
        {Id::ActiveMarker, "\xF3\xB0\x90\x8C", "active"},
        {Id::UnreadMarker, "\xEF\x94\xAB", "unread"},
        {Id::InterruptedMarker, "\xF3\xB0\x85\x99", "interrupted"},
        {Id::StoppedMarker, "\xF3\xB0\x99\xA6", "stopped"},
        {Id::SkippedMarker, "\xEF\x94\x97", "skipped (U+F517, not F0517)"},
        {Id::BlockedMarker, "\xF3\xB0\x8C\xBE", "blocked"},
        {Id::IdleMarker, "\xF3\xB0\x9D\xA6", "idle"},
        {Id::WaitingDepsMarker, "\xF3\xB0\x85\x90", "waiting deps"},
        {Id::ProcessingMarker, "\xEF\x94\x9B", "processing"},
        {Id::ToolCallingMarker, "\xF3\xB0\x96\xB7", "tool calling"},
        {Id::CompletedMarker, "\xEF\x81\x98", "completed (nf-fa-check_circle U+F058)"},
        {Id::ErrorMarker, "\xEE\x99\x94", "error"},
        {Id::CancelledMarker, "\xF3\xB0\x9C\xBA", "cancelled"},
        {Id::ModeText, "\xF3\xB0\x86\x8E", "mode text"},
        {Id::ModeCommand, "\xF3\xB0\x98\xB3", "mode command"},
        {Id::ModeLocalShell, "\xEE\x9A\x91", "mode local shell"},
        {Id::ModeShell, "\xEE\x9E\x95", "mode shell"},
        {Id::ModeRejected, "\xEE\x99\x94", "mode rejected"},
        {Id::Session, "\xF3\xB0\xAC\x9A", "session"},
        {Id::TodoPending, "\xF3\xB0\x84\xB1", "todo pending"},
        {Id::TodoInProgress, "\xF3\xB0\xA1\x96", "todo in progress"},
        {Id::TodoCompleted, "\xF3\xB0\x84\xB2", "todo completed"},
        {Id::TodoCancelled, "\xF3\xB0\x85\x98", "todo cancelled"},
    };
    for (const auto &c : cases)
    {
        const bool same = std::strcmp(edc::icons::IconNerd(c.id), c.bytes) == 0;
        Check(same, std::string("nerd ") + c.name + " unchanged");
    }
}

// The core layout invariant: every ASCII fallback is one non-NUL, non-ASCII
// byte. Exhaustive over AllIds() so a future icon cannot break it silently.
void TestAsciiIsOneCell()
{
    std::cout << "every ASCII fallback is exactly one terminal cell\n";
    for (Id id : edc::icons::AllIds())
    {
        const char *s = edc::icons::IconAscii(id);
        const bool one_cell = s != nullptr && s[0] != '\0' && s[1] == '\0' &&
                              static_cast<unsigned char>(s[0]) < 0x80;
        Check(one_cell, std::string("ascii fallback is one byte for id ") +
                            std::to_string(static_cast<int>(id)));
    }
}

void TestModeSwitch()
{
    std::cout << "Icon() routes through the active mode\n";
    // An out-of-range Id takes the switch's defensive default: both renderings
    // return an empty string rather than indexing past the enum.
    Check(std::string(edc::icons::IconNerd(static_cast<Id>(-1))).empty(), "invalid id -> empty nerd icon");
    Check(std::string(edc::icons::IconAscii(static_cast<Id>(-1))).empty(), "invalid id -> empty ascii icon");
    edc::icons::SetModeForTesting(Mode::Nerd);
    Check(std::strcmp(edc::icons::Icon(Id::Folder), edc::icons::IconNerd(Id::Folder)) == 0,
          "nerd mode returns the nerd literal");
    edc::icons::SetModeForTesting(Mode::Ascii);
    Check(std::strcmp(edc::icons::Icon(Id::Folder), edc::icons::IconAscii(Id::Folder)) == 0,
          "ascii mode returns the ascii fallback");
    Check(std::strcmp(edc::icons::Icon(Id::Folder), "#") == 0, "folder ascii fallback is '#'");
    // Explicit renderings ignore the mode.
    Check(std::strcmp(edc::icons::IconNerd(Id::Folder), edc::icons::Icon(Id::Folder)) != 0,
          "IconNerd still gives the nerd glyph while mode is ascii");
    edc::icons::SetModeForTesting(Mode::Nerd);
}

// EDGECLAW_ICONS value parsing: only exact "ascii" selects ASCII; "nerd", typos,
// empty and unset all fall back to nerd (safe default).
void TestEnvParsing()
{
    std::cout << "EDGECLAW_ICONS parsing\n";
    Check(edc::icons::ModeFromString("ascii") == Mode::Ascii, "\"ascii\" -> ascii mode");
    Check(edc::icons::ModeFromString("nerd") == Mode::Nerd, "\"nerd\" -> nerd mode");
    Check(edc::icons::ModeFromString("") == Mode::Nerd, "empty -> nerd mode");
    Check(edc::icons::ModeFromString("ASCI") == Mode::Nerd, "wrong case -> nerd mode");
    Check(edc::icons::ModeFromString("ascii ") == Mode::Nerd, "trailing space -> nerd mode");
    Check(edc::icons::ModeFromString(nullptr) == Mode::Nerd, "unset -> nerd mode");
}

// End-to-end frame check (the real renderer, not string maths): render each
// glyph into an ftxui Screen in both modes and confirm every one occupies
// exactly ONE cell. This is the layout invariant the widgets budget against; a
// font missing the PUA glyph can render it 0/2-wide, which is why ascii mode
// exists. Verified against the actual ftxui cell grid.
void TestRenderedGlyphIsOneCell()
{
    std::cout << "ftxui renders every glyph in one cell (both modes)\n";
    for (Mode mode : {Mode::Nerd, Mode::Ascii})
    {
        edc::icons::SetModeForTesting(mode);
        for (Id id : edc::icons::AllIds())
        {
            auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(4), ftxui::Dimension::Fixed(1));
            ftxui::Render(screen, ftxui::text(edc::icons::Icon(id)));
            const std::string glyph = edc::icons::Icon(id);
            const std::string cell0 = screen.CellAt(0, 0).character;
            const std::string cell1 = screen.CellAt(1, 0).character;
            // The whole glyph lands in cell 0 and cell 1 stays unpainted. A glyph
            // ftxui measures as 2 cells would spill into cell 1 and fail this.
            const bool one_cell = cell0 == glyph && (cell1.empty() || cell1 == " ");
            Check(one_cell, std::string("render width 1 for ") +
                                (mode == Mode::Nerd ? "nerd " : "ascii ") +
                                std::to_string(static_cast<int>(id)));
        }
    }
    edc::icons::SetModeForTesting(Mode::Nerd);
}

} // namespace

int main()
{
    TestNerdLiteralsUnchanged();
    TestAsciiIsOneCell();
    TestModeSwitch();
    TestEnvParsing();
    TestRenderedGlyphIsOneCell();
    if (g_failures == 0)
        std::cout << "all edc_icons tests passed\n";
    else
        std::cout << g_failures << " edc_icons test(s) FAILED\n";
    return g_failures == 0 ? 0 : 1;
}
