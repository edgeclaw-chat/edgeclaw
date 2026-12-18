/* test_keymap: canonical chord normalization + default binding resolution.
 *
 * Pure C++ test (no terminal, no store): Normalize must map the same physical key to the same
 * canonical chord across terminal encodings (classic ESC, kitty CSI-u, xterm modifyOtherKeys for
 * Alt+Enter), and must NOT guess unmappable events. Keymap default resolution / reverse lookup /
 * help generation are checked against the built-in table. The DB override overlay is covered by
 * test_keybindings (CRUD) since that half needs a real store.
 */

#include "edc_keymap.hpp"

#include <ftxui/component/event.hpp>
#include <cstdio>
#include <string>

using edc::keymap::FromChord;
using edc::keymap::Keymap;
using edc::keymap::Normalize;
using edc::keymap::ParseScope;
using edc::keymap::Scope;
using edc::keymap::ScopeName;
using ::ftxui::Event;

static int g_failed = 0, g_passed = 0;
#define CHECK(c, m)                                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(c))                                                                                                      \
        {                                                                                                              \
            std::fprintf(stderr, "    FAIL: %s\n", m);                                                                \
            g_failed++;                                                                                                \
        }                                                                                                              \
        else                                                                                                           \
            g_passed++;                                                                                                \
    } while (0)

static void test_normalize_named(void)
{
    std::printf("\n-- named keys normalize to canonical chords --\n");
    CHECK(Normalize(Event::Return) == "<CR>", "Return -> <CR>");
    CHECK(Normalize(Event::Tab) == "<Tab>", "Tab -> <Tab>");
    CHECK(Normalize(Event::Backspace) == "<BS>", "Backspace -> <BS>");
    CHECK(Normalize(Event::Delete) == "<Del>", "Delete -> <Del>");
    CHECK(Normalize(Event::Escape) == "<Esc>", "Escape -> <Esc>");
    CHECK(Normalize(Event::ArrowUp) == "<Up>", "Up");
    CHECK(Normalize(Event::ArrowDown) == "<Down>", "Down");
    CHECK(Normalize(Event::ArrowLeft) == "<Left>", "Left");
    CHECK(Normalize(Event::ArrowRight) == "<Right>", "Right");
    CHECK(Normalize(Event::Home) == "<Home>", "Home");
    CHECK(Normalize(Event::End) == "<End>", "End");
    CHECK(Normalize(Event::PageUp) == "<PageUp>", "PageUp");
    CHECK(Normalize(Event::PageDown) == "<PageDown>", "PageDown");
    CHECK(Normalize(Event::CtrlN) == "<C-N>", "Ctrl+N -> <C-N>");
    CHECK(Normalize(Event::AltA) == "<A-A>", "Alt+A -> <A-A>");
    CHECK(Normalize(Event::F1) == "<F1>", "F1");
}

static void test_normalize_alt_enter(void)
{
    std::printf("\n-- Alt+Enter across encodings --\n");
    CHECK(Normalize(Event::Special(std::string("\x1b", 1) + "\r")) == "<A-CR>", "classic ESC+CR");
    CHECK(Normalize(Event::Special("\x1b\n")) == "<A-CR>", "classic ESC+LF");
    CHECK(Normalize(Event::Special("\x1b[13;3u")) == "<A-CR>", "kitty CSI-u 13;3u");
    CHECK(Normalize(Event::Special("\x1b[>13:3u")) == "<A-CR>", "kitty extended with '>' and ':'");
    CHECK(Normalize(Event::Special("\x1b[27;3;13~")) == "<A-CR>", "xterm modifyOtherKeys");
}

static void test_normalize_ctrl_digit(void)
{
    std::printf("\n-- Ctrl+digit session-jump keys across encodings --\n");
    // xterm/kitty modifyOtherKeys (the form FromChord emits), the '~' variant, and CSI-u.
    CHECK(Normalize(Event::Special("\x1b[1;5" "1")) == "<C-1>", "ESC[1;51 -> <C-1>");
    CHECK(Normalize(Event::Special("\x1b[1;5" "9")) == "<C-9>", "ESC[1;59 -> <C-9>");
    CHECK(Normalize(Event::Special("\x1b[1;5" "5")) == "<C-5>", "ESC[1;55 -> <C-5>");
    CHECK(Normalize(Event::Special("\x1b[1;5" "3" "~")) == "<C-3>", "ESC[1;53~ -> <C-3>");
    CHECK(Normalize(Event::Special("\x1b[2;5u")) == "<C-2>", "CSI-u ESC[2;5u -> <C-2>");
    // Non-digit and out-of-range must not be guessed.
    CHECK(Normalize(Event::Special("\x1b[1;5" "0")).empty(), "Ctrl+0 is not a jump key");
}

static void test_normalize_unmappable(void)
{
    std::printf("\n-- unmappable events are not guessed --\n");
    CHECK(Normalize(Event::Character("a")).empty(), "printable char is not a chord");
    CHECK(Normalize(Event::Special("\x1b[I")).empty(), "focus-in is not a chord");
    CHECK(Normalize(Event::Special("\x1b[200~")).empty(), "paste marker is not a chord");
}

static void test_from_chord_roundtrip(void)
{
    std::printf("\n-- FromChord round-trips named keys --\n");
    const Event named[] = {Event::Return, Event::Tab, Event::Backspace, Event::Delete, Event::Escape,
                           Event::ArrowUp, Event::ArrowDown, Event::ArrowLeft, Event::ArrowRight,
                           Event::Home, Event::End, Event::PageUp, Event::PageDown};
    for (const auto &e : named)
        CHECK(Normalize(FromChord(Normalize(e))) == Normalize(e), "chord -> event -> chord is stable");
}

static void test_defaults(void)
{
    std::printf("\n-- default bindings resolve / reverse / describe --\n");
    Keymap km;
    km.LoadFromDefaults();
    CHECK(!km.empty(), "keymap loaded");
    CHECK(km.Resolve(Scope::Normal, "<C-N>") == edc::keymap::action::kSessionNext,
          "default next-tab binding resolves");
    CHECK(km.Resolve(Scope::Normal, "<C-P>") == edc::keymap::action::kSessionPrev,
          "default prev-tab binding resolves");
    CHECK(km.Resolve(Scope::Normal, "<C-PageDown>").empty(), "Ctrl+PageDown is no longer bound");
    CHECK(km.Resolve(Scope::Normal, "<C-PageUp>").empty(), "Ctrl+PageUp is no longer bound");
    CHECK(km.Resolve(Scope::Normal, "<C-1>").empty(), "Ctrl+digit jump shortcuts are removed");
    CHECK(km.Resolve(Scope::Normal, "<CR>") == edc::keymap::action::kSubmit, "submit default resolves");
    CHECK(km.Resolve(Scope::Palette, "<Up>") == "palette.up", "palette scope has its own binding");
    CHECK(km.ChordFor(Scope::Normal, edc::keymap::action::kSessionNext) == "<C-N>", "reverse lookup works");
    CHECK(km.DefaultChordFor("submit") == "<CR>", "default chord lookup works");
    CHECK(!km.IsStaleDefault(Scope::Normal, "<CR>"), "an unmodified default is not stale");

    auto help = km.Describe(Scope::Normal);
    bool found = false;
    for (const auto &line : help)
        if (line.find("Next session tab") != std::string::npos)
            found = true;
    CHECK(found, "help text describes the next-tab action");

    /* Every help line must be sorted by chord (Describe sorts for stable display). */
    bool sorted = true;
    for (size_t i = 1; i < help.size(); i++)
        if (help[i - 1] > help[i])
            sorted = false;
    CHECK(sorted, "help lines are sorted by chord");
}

// Every single-byte control code Normalize handles: named ones, the Ctrl+letter range, and the
// unmapped boundaries. A raw Special byte is how the terminal parser reports C0 controls.
static void test_normalize_control_bytes(void)
{
    std::printf("\n-- single-byte control chords --\n");
    CHECK(Normalize(Event::Special(std::string("\x1b", 1))) == "<Esc>", "0x1b Esc");
    CHECK(Normalize(Event::Special(std::string("\r", 1))) == "<CR>", "0x0d CR");
    CHECK(Normalize(Event::Special(std::string("\n", 1))) == "<CR>", "0x0a LF also CR");
    CHECK(Normalize(Event::Special(std::string("\t", 1))) == "<Tab>", "0x09 Tab");
    CHECK(Normalize(Event::Special(std::string("\x08", 1))) == "<BS>", "0x08 BS");
    CHECK(Normalize(Event::Special(std::string("\x7f", 1))) == "<BS>", "0x7f DEL also BS");
    // Ctrl+A..Ctrl+Z (0x01..0x1a) -> <C-A>..<C-Z>. Bytes that ftxui parses as named keys
    // (BS=0x08, TAB=0x09, CR=0x0a/0x0d, ESC=0x1b) are handled by the named-key path instead.
    for (int c = 1; c <= 26; c++)
    {
        if (c == 8 || c == 9 || c == 10 || c == 13)
            continue;
        char raw = static_cast<char>(c);
        char want[8];
        std::snprintf(want, sizeof want, "<C-%c>", static_cast<char>('A' + c - 1));
        CHECK(Normalize(Event::Special(std::string(&raw, 1))) == want, "ctrl letter byte");
    }
    // Other single bytes are not guessed.
    CHECK(Normalize(Event::Special(std::string("\x1f", 1))).empty(), "0x1f unmapped");
    CHECK(Normalize(Event::Special(std::string("\x02", 1))) == "<C-B>", "0x02 is Ctrl+B");
}

// All ftxui Ctrl/Alt/CtrlAlt letter events and F1..F12, plus Insert/TabReverse.
static void test_normalize_all_letters_and_functions(void)
{
    std::printf("\n-- all letter/function constants --\n");
    CHECK(Normalize(Event::Insert) == "<Ins>", "Insert");
    CHECK(Normalize(Event::TabReverse) == "<S-Tab>", "TabReverse");
    const ::ftxui::Event *fkeys[] = {&::ftxui::Event::F1,  &::ftxui::Event::F2,  &::ftxui::Event::F3,
                                     &::ftxui::Event::F4,  &::ftxui::Event::F5,  &::ftxui::Event::F6,
                                     &::ftxui::Event::F7,  &::ftxui::Event::F8,  &::ftxui::Event::F9,
                                     &::ftxui::Event::F10, &::ftxui::Event::F11, &::ftxui::Event::F12};
    for (int i = 0; i < 12; i++)
    {
        char want[8];
        std::snprintf(want, sizeof want, "<F%d>", i + 1);
        CHECK(Normalize(*fkeys[i]) == want, "function key");
    }
    // Representative Alt and CtrlAlt letters (the table is uniform; a few are enough to walk it).
    CHECK(Normalize(::ftxui::Event::AltZ) == "<A-Z>", "AltZ");
    CHECK(Normalize(::ftxui::Event::CtrlAltA) == "<C-A-A>", "CtrlAltA");
}

static void test_from_chord_named_all(void)
{
    std::printf("\n-- FromChord every named key --\n");
    CHECK(FromChord("<Ins>") == ::ftxui::Event::Insert, "Ins");
    CHECK(FromChord("<S-Tab>") == ::ftxui::Event::TabReverse, "S-Tab");
    CHECK(FromChord("<C-PageDown>").input() == std::string("\x1b[6;5~"), "C-PageDown synthetic");
    CHECK(FromChord("<C-PageUp>").input() == std::string("\x1b[5;5~"), "C-PageUp synthetic");
    CHECK(FromChord("<bogus>") == ::ftxui::Event(), "unknown chord -> empty event");
    // Hyphenated letter/digit chords are not understood by FromChord (its letter/digit tables
    // expect the old 4-byte form). They are never used for input-class defaults, but exercise the
    // size guards so the unmapped path is pinned.
    CHECK(FromChord("<C-A>") == ::ftxui::Event(), "hyphenated ctrl-letter not mapped");
    CHECK(FromChord("<A-B>") == ::ftxui::Event(), "hyphenated alt-letter not mapped");
    CHECK(FromChord("<C-1>") == ::ftxui::Event(), "hyphenated ctrl-digit not mapped");
}

static void test_scope_helpers(void)
{
    std::printf("\n-- scope name / parse --\n");
    CHECK(std::string(ScopeName(Scope::Normal)) == "normal", "Normal name");
    CHECK(std::string(ScopeName(Scope::Palette)) == "palette", "Palette name");
    CHECK(std::string(ScopeName(Scope::History)) == "history", "History name");
    CHECK(std::string(ScopeName(Scope::Modal)) == "modal", "Modal name");
    Scope s = Scope::Normal;
    CHECK(ParseScope("palette", &s) && s == Scope::Palette, "parse palette");
    CHECK(ParseScope("history", &s) && s == Scope::History, "parse history");
    CHECK(ParseScope("modal", &s) && s == Scope::Modal, "parse modal");
    CHECK(!ParseScope("bogus", &s), "parse invalid");
    CHECK(ParseScope("normal", nullptr), "parse normal with null out");
}

int main(void)
{
    test_normalize_named();
    test_normalize_alt_enter();
    test_normalize_ctrl_digit();
    test_normalize_control_bytes();
    test_normalize_all_letters_and_functions();
    test_normalize_unmappable();
    test_from_chord_roundtrip();
    test_from_chord_named_all();
    test_scope_helpers();
    test_defaults();
    std::printf("\n%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
