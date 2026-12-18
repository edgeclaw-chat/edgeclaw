#include "edc_keymap.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>

namespace edc::keymap
{

const char *ScopeName(Scope scope)
{
    switch (scope)
    {
    case Scope::Normal:
        return "normal";
    case Scope::Palette:
        return "palette";
    case Scope::History:
        return "history";
    case Scope::Modal:
        return "modal";
    }
    return "normal";
}

bool ParseScope(const std::string &name, Scope *out)
{
    if (name == "normal")
    {
        if (out)
            *out = Scope::Normal;
        return true;
    }
    if (name == "palette")
    {
        if (out)
            *out = Scope::Palette;
        return true;
    }
    if (name == "history")
    {
        if (out)
            *out = Scope::History;
        return true;
    }
    if (name == "modal")
    {
        if (out)
            *out = Scope::Modal;
        return true;
    }
    return false;
}

/* Compare an event against a named ftxui constant. Event::operator== compares the raw input
 * bytes, so this is exact and does not depend on character encoding. */
static bool Is(const ::ftxui::Event &e, const ::ftxui::Event &constant)
{
    return e == constant;
}

std::string Normalize(const ::ftxui::Event &event)
{
    using ::ftxui::Event;
    const std::string &in = event.input();

    // Printable characters and mouse are never mappable keys.
    if (event.is_character() || event.is_mouse())
        return "";

    // Control characters that ftxui reports as Special with a single raw byte.
    if (in.size() == 1)
    {
        const unsigned char c = static_cast<unsigned char>(in[0]);
        if (c == 27)
            return "<Esc>";
        if (c == 13 || c == 10)
            return "<CR>";
        if (c == 9)
            return "<Tab>";
        if (c == 8 || c == 127)
            return "<BS>";
        if (c >= 1 && c <= 26)
        {
            // Ctrl+letter: 1='A' ... 26='Z'. Uppercase to match the built-in chord table.
            char letter = static_cast<char>('A' + c - 1);
            return std::string("<C-") + letter + ">";
        }
        return "";
    }

    // Well-known named keys (ftxui parses the terminal bytes into these constants).
    if (Is(event, Event::Return)) return "<CR>";
    if (Is(event, Event::Tab)) return "<Tab>";
    if (Is(event, Event::Backspace)) return "<BS>";
    if (Is(event, Event::Delete)) return "<Del>";
    if (Is(event, Event::Escape)) return "<Esc>";
    if (Is(event, Event::ArrowUp)) return "<Up>";
    if (Is(event, Event::ArrowDown)) return "<Down>";
    if (Is(event, Event::ArrowLeft)) return "<Left>";
    if (Is(event, Event::ArrowRight)) return "<Right>";
    if (Is(event, Event::Home)) return "<Home>";
    if (Is(event, Event::End)) return "<End>";
    if (Is(event, Event::Insert)) return "<Ins>";
    if (Is(event, Event::PageUp)) return "<PageUp>";
    if (Is(event, Event::PageDown)) return "<PageDown>";
    if (Is(event, Event::TabReverse)) return "<S-Tab>";

    // Alt+Enter in all the encodings m419 documents: classic ESC+CR/LF, kitty CSI-u
    // (ESC[13;3u / ESC[10;3u, optional '>' prefix) and xterm modifyOtherKeys (ESC[27;3;13~).
    if (in.size() == 2 && in[0] == 27 && (in[1] == 13 || in[1] == 10))
        return "<A-CR>";
    if (in.size() >= 6 && in[0] == 27 && in[1] == '[')
    {
        size_t i = 2;
        if (in[i] == '>')
            ++i;
        // kitty uses ';' between key and modifier in the simple form, ':' in the extended form.
        const size_t semi = in.find_first_of(":;", i);
        if (semi != std::string::npos)
        {
            const std::string key = in.substr(i, semi - i);
            if ((key == "13" || key == "10"))
            {
                const size_t mod_end = in.find_first_of(":;u", semi + 1);
                if (mod_end != std::string::npos &&
                    in.compare(semi + 1, mod_end - semi - 1, "3") == 0 && in.back() == 'u')
                    return "<A-CR>";
            }
        }
        if (in.compare(0, 7, "\x1b[27;3;") == 0 && in.size() >= 10)
        {
            const std::string tail = in.substr(7);
            if (tail == "13~" || tail == "10~")
                return "<A-CR>";
        }

        // Ctrl+digit: the session jump keys <C-1>..<C-9>. Terminals send these as
        // ESC[1;5N (xterm/kitty modifyOtherKeys), ESC[1;5N~ (some xterm builds), or
        // CSI-u ESC[N;5u. FromChord("<C-N>") emits the first form. Match all three so the
        // binding actually resolves instead of being swallowed as an unknown escape.
        auto ctrl_digit = [&](char d) -> bool {
            if (d < '1' || d > '9')
                return false;
            return in == std::string("\x1b[1;5") + d ||
                   in == std::string("\x1b[1;5") + d + "~" ||
                   (in.size() == 6 && in[0] == 27 && in[1] == '[' && in[2] == d && in[3] == ';' &&
                    in[4] == '5' && in[5] == 'u');
        };
        for (char d = '1'; d <= '9'; d++)
            if (ctrl_digit(d))
                return std::string("<C-") + d + ">";
    }

    // Ctrl+letter / Alt+letter / Ctrl+Alt+letter constants ftxui exposes.
    struct Letter
    {
        const ::ftxui::Event *ctrl;
        const ::ftxui::Event *alt;
        const ::ftxui::Event *ctrl_alt;
        char lower;
    };
    static const Letter letters[] = {
        {&Event::CtrlA, &Event::AltA, &Event::CtrlAltA, 'a'}, {&Event::CtrlB, &Event::AltB, &Event::CtrlAltB, 'b'},
        {&Event::CtrlC, &Event::AltC, &Event::CtrlAltC, 'c'}, {&Event::CtrlD, &Event::AltD, &Event::CtrlAltD, 'd'},
        {&Event::CtrlE, &Event::AltE, &Event::CtrlAltE, 'e'}, {&Event::CtrlF, &Event::AltF, &Event::CtrlAltF, 'f'},
        {&Event::CtrlG, &Event::AltG, &Event::CtrlAltG, 'g'}, {&Event::CtrlH, &Event::AltH, &Event::CtrlAltH, 'h'},
        {&Event::CtrlI, &Event::AltI, &Event::CtrlAltI, 'i'}, {&Event::CtrlJ, &Event::AltJ, &Event::CtrlAltJ, 'j'},
        {&Event::CtrlK, &Event::AltK, &Event::CtrlAltK, 'k'}, {&Event::CtrlL, &Event::AltL, &Event::CtrlAltL, 'l'},
        {&Event::CtrlM, &Event::AltM, &Event::CtrlAltM, 'm'}, {&Event::CtrlN, &Event::AltN, &Event::CtrlAltN, 'n'},
        {&Event::CtrlO, &Event::AltO, &Event::CtrlAltO, 'o'}, {&Event::CtrlP, &Event::AltP, &Event::CtrlAltP, 'p'},
        {&Event::CtrlQ, &Event::AltQ, &Event::CtrlAltQ, 'q'}, {&Event::CtrlR, &Event::AltR, &Event::CtrlAltR, 'r'},
        {&Event::CtrlS, &Event::AltS, &Event::CtrlAltS, 's'}, {&Event::CtrlT, &Event::AltT, &Event::CtrlAltT, 't'},
        {&Event::CtrlU, &Event::AltU, &Event::CtrlAltU, 'u'}, {&Event::CtrlV, &Event::AltV, &Event::CtrlAltV, 'v'},
        {&Event::CtrlW, &Event::AltW, &Event::CtrlAltW, 'w'}, {&Event::CtrlX, &Event::AltX, &Event::CtrlAltX, 'x'},
        {&Event::CtrlY, &Event::AltY, &Event::CtrlAltY, 'y'}, {&Event::CtrlZ, &Event::AltZ, &Event::CtrlAltZ, 'z'},
    };
    for (const auto &l : letters)
    {
        const char upper = static_cast<char>(l.lower - 'a' + 'A');
        if (Is(event, *l.ctrl_alt))
            return std::string("<C-A-") + upper + ">";
        if (Is(event, *l.alt))
            return std::string("<A-") + upper + ">";
        if (Is(event, *l.ctrl))
            return std::string("<C-") + upper + ">";
    }

    // Function keys F1..F12.
    const ::ftxui::Event *fkeys[] = {&Event::F1, &Event::F2, &Event::F3, &Event::F4, &Event::F5, &Event::F6,
                                     &Event::F7, &Event::F8, &Event::F9, &Event::F10, &Event::F11, &Event::F12};
    for (int i = 0; i < 12; i++)
        if (Is(event, *fkeys[i]))
        {
            char buf[16];
            snprintf(buf, sizeof buf, "<F%d>", i + 1);
            return buf;
        }

    // Anything else (CSI-u for an unlisted key, focus/paste markers, cursor reports) is NOT
    // guessed: leaving it unmapped is safer than binding the wrong action (design doc risk).
    return "";
}

::ftxui::Event FromChord(const std::string &chord)
{
    using ::ftxui::Event;
    if (chord == "<CR>") return Event::Return;
    if (chord == "<Tab>") return Event::Tab;
    if (chord == "<BS>") return Event::Backspace;
    if (chord == "<Del>") return Event::Delete;
    if (chord == "<Esc>") return Event::Escape;
    if (chord == "<Up>") return Event::ArrowUp;
    if (chord == "<Down>") return Event::ArrowDown;
    if (chord == "<Left>") return Event::ArrowLeft;
    if (chord == "<Right>") return Event::ArrowRight;
    if (chord == "<Home>") return Event::Home;
    if (chord == "<End>") return Event::End;
    if (chord == "<Ins>") return Event::Insert;
    if (chord == "<PageUp>") return Event::PageUp;
    if (chord == "<PageDown>") return Event::PageDown;
    if (chord == "<S-Tab>") return Event::TabReverse;

    // <C-x> / <A-x> / <C-A-x> for letters a-z.
    if (chord.size() == 4 && chord[0] == '<' && chord[3] == '>' && chord[1] == 'C' && chord[2] >= 'A' &&
        chord[2] <= 'Z')
    {
        const struct
        {
            char upper;
            const ::ftxui::Event *ctrl;
        } table[] = {{'A', &Event::CtrlA}, {'B', &Event::CtrlB}, {'C', &Event::CtrlC}, {'D', &Event::CtrlD},
                     {'E', &Event::CtrlE}, {'F', &Event::CtrlF}, {'G', &Event::CtrlG}, {'H', &Event::CtrlH},
                     {'I', &Event::CtrlI}, {'J', &Event::CtrlJ}, {'K', &Event::CtrlK}, {'L', &Event::CtrlL},
                     {'M', &Event::CtrlM}, {'N', &Event::CtrlN}, {'O', &Event::CtrlO}, {'P', &Event::CtrlP},
                     {'Q', &Event::CtrlQ}, {'R', &Event::CtrlR}, {'S', &Event::CtrlS}, {'T', &Event::CtrlT},
                     {'U', &Event::CtrlU}, {'V', &Event::CtrlV}, {'W', &Event::CtrlW}, {'X', &Event::CtrlX},
                     {'Y', &Event::CtrlY}, {'Z', &Event::CtrlZ}};
        for (const auto &e : table)
            if (chord[2] == e.upper)
                return *e.ctrl;
    }
    if (chord.size() == 4 && chord[0] == '<' && chord[3] == '>' && chord[1] == 'A' && chord[2] >= 'A' &&
        chord[2] <= 'Z')
    {
        const struct
        {
            char upper;
            const ::ftxui::Event *alt;
        } table[] = {{'A', &Event::AltA}, {'B', &Event::AltB}, {'C', &Event::AltC}, {'D', &Event::AltD},
                     {'E', &Event::AltE}, {'F', &Event::AltF}, {'G', &Event::AltG}, {'H', &Event::AltH},
                     {'I', &Event::AltI}, {'J', &Event::AltJ}, {'K', &Event::AltK}, {'L', &Event::AltL},
                     {'M', &Event::AltM}, {'N', &Event::AltN}, {'O', &Event::AltO}, {'P', &Event::AltP},
                     {'Q', &Event::AltQ}, {'R', &Event::AltR}, {'S', &Event::AltS}, {'T', &Event::AltT},
                     {'U', &Event::AltU}, {'V', &Event::AltV}, {'W', &Event::AltW}, {'X', &Event::AltX},
                     {'Y', &Event::AltY}, {'Z', &Event::AltZ}};
        for (const auto &e : table)
            if (chord[2] == e.upper)
                return *e.alt;
    }

    // <C-PageDown> / <C-PageUp> / <C-1>..<C-9> have no direct ftxui Event constant; the window
    // handles those as Special byte sequences, so FromChord returns a synthetic Special here.
    // Callers that need to forward them compare against Normalize() output instead of an Event.
    if (chord == "<C-PageDown>") return Event::Special("\x1b[6;5~");
    if (chord == "<C-PageUp>") return Event::Special("\x1b[5;5~");
    if (chord.size() == 4 && chord[0] == '<' && chord[1] == 'C' && chord[2] >= '1' && chord[2] <= '9' &&
        chord[3] == '>')
    {
        char seq[16];
        snprintf(seq, sizeof seq, "\x1b[1;5%c", chord[2]);
        return Event::Special(seq);
    }
    return Event();
}

void Keymap::LoadFromDefaults()
{
    bindings_.clear();
    action_to_chord_.clear();
    help_.clear();

    int ndefs = 0;
    const struct edc_keybinding_default *defs = edc_keybinding_defaults(&ndefs);
    for (int i = 0; i < ndefs; i++)
        help_[defs[i].action_id] = defs[i].help;

    for (int i = 0; i < ndefs; i++)
    {
        Scope scope = Scope::Normal;
        ParseScope(defs[i].scope, &scope);
        bindings_[scope][defs[i].chord] = defs[i].action_id;
        action_to_chord_[Key(scope, defs[i].action_id)] = defs[i].chord;
    }
}

void Keymap::LoadFromStore()
{
    LoadFromDefaults();

    // Overlay the DB rows. A row with enabled=0 removes the binding; a rebind changes the chord.
    struct edc_keybinding_row *rows = NULL;
    int n = 0;
    if (!edc_state_store_keybinding_list(&rows, &n))
        return; // defaults already loaded
    for (int i = 0; i < n; i++)
    {
        Scope scope = Scope::Normal;
        if (!ParseScope(rows[i].scope, &scope))
            continue;
        // Find the action's default chord (or an existing binding) to remove the stale entry.
        for (auto it = bindings_[scope].begin(); it != bindings_[scope].end();)
        {
            if (it->second == rows[i].action_id)
                it = bindings_[scope].erase(it);
            else
                ++it;
        }
        action_to_chord_.erase(Key(scope, rows[i].action_id));
        if (!rows[i].enabled)
            continue;
        bindings_[scope][rows[i].chord] = rows[i].action_id;
        action_to_chord_[Key(scope, rows[i].action_id)] = rows[i].chord;
    }
    edc_keybinding_rows_free(rows, n);
}

std::string Keymap::Resolve(Scope scope, const std::string &chord) const
{
    auto s = bindings_.find(scope);
    if (s == bindings_.end())
        return "";
    auto it = s->second.find(chord);
    return it == s->second.end() ? "" : it->second;
}

std::string Keymap::ChordFor(Scope scope, const std::string &action) const
{
    auto it = action_to_chord_.find(Key(scope, action));
    return it == action_to_chord_.end() ? "" : it->second;
}

std::string Keymap::DefaultChordFor(const std::string &action)
{
    int n = 0;
    const struct edc_keybinding_default *defs = edc_keybinding_defaults(&n);
    for (int i = 0; i < n; i++)
        if (defs[i].action_id == action)
            return defs[i].chord;
    return "";
}

bool Keymap::IsStaleDefault(Scope scope, const std::string &chord) const
{
    int n = 0;
    const struct edc_keybinding_default *defs = edc_keybinding_defaults(&n);
    for (int i = 0; i < n; i++)
    {
        Scope def_scope = Scope::Normal;
        ParseScope(defs[i].scope, &def_scope);
        if (def_scope != scope || defs[i].chord != chord)
            continue;
        // This chord is the action's built-in default. If the action now sits on a different
        // chord (or is unbound), this key is stale and must not trigger the old behaviour.
        if (ChordFor(scope, defs[i].action_id) != defs[i].chord)
            return true;
    }
    return false;
}

std::vector<std::string> Keymap::Describe(Scope scope) const
{
    std::vector<std::string> lines;
    auto s = bindings_.find(scope);
    if (s == bindings_.end())
        return lines;
    std::vector<std::pair<std::string, std::string>> rows; // chord -> action
    for (const auto &kv : s->second)
        rows.emplace_back(kv.first, kv.second);
    std::sort(rows.begin(), rows.end());
    for (const auto &r : rows)
    {
        auto h = help_.find(r.second);
        lines.push_back(r.first + "  " + (h == help_.end() ? r.second : h->second));
    }
    return lines;
}

} // namespace edc::keymap
