#pragma once

// Central definition of every glyph the TUI draws, with two renderings:
//   * Nerd  -- the private-use glyph from a Nerd Font (the historical look);
//   * ASCII -- a plain, single-cell character for terminals whose font has no
//              Nerd Font glyphs (PUA code points otherwise show as tofu boxes).
//
// Why centralise: these glyphs used to be hardcoded `constexpr` values scattered
// across five widgets, each assuming "one glyph == one terminal cell". A user
// without a Nerd Font saw tofu AND broken column alignment (0/2-wide cells shift
// the sidebar, footer and todo rows). Now there is ONE table and ONE mode switch:
// add/replace an icon here, every widget follows.
//
// Mode comes from the environment (mirroring EDGECLAW_THEME / EDGECLAW_COLOR):
//   EDGECLAW_ICONS=nerd   -- default, current behaviour;
//   EDGECLAW_ICONS=ascii  -- ASCII fallbacks;
//   anything else         -- treated as "nerd".
// It is read once on first use (a std::call_once cache), so it can be flipped by
// the caller's environment before the TUI starts but is stable across frames.
// Tests can force a mode with SetModeForTesting().
//
// Invariant: every ASCII fallback is exactly one byte / one terminal cell, so
// widgets that budget kMarkerCells / kFixedCells keep their layout in ASCII mode.
// Nerd glyphs are the legacy strings and are NOT guaranteed one cell by a font
// that lacks them -- that is precisely why ascii mode exists.
//
// All string literals use \xNN escapes rather than raw PUA bytes: the source
// stays 7-bit ASCII, so it cannot be mangled by an editor or a code-page build.

#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace edc::icons
{

enum class Mode
{
    Nerd,
    Ascii,
};

// The semantic id for every icon in the UI. One entry per meaning.
enum class Id
{
    // Footer / status bar.
    Folder,
    SandboxOn,
    SandboxOff,
    Context,
    ContextHigh,
    Model,
    Cache,
    Upload,
    Download,

    // Task tree markers (state / end reason / unread).
    StateDot,
    ActiveMarker,
    UnreadMarker,
    InterruptedMarker,
    StoppedMarker,
    SkippedMarker,
    BlockedMarker,
    IdleMarker,
    WaitingDepsMarker,
    ProcessingMarker,
    ToolCallingMarker,
    CompletedMarker,
    ErrorMarker,
    CancelledMarker,

    // Input mode badge.
    ModeText,
    ModeCommand,
    ModeLocalShell,
    ModeShell,
    ModeRejected,

    // Session tab, todo list.
    Session,
    TodoPending,
    TodoInProgress,
    TodoCompleted,
    TodoCancelled,
};

namespace detail
{

inline const char *Nerd(Id id)
{
    switch (id)
    {
    // Footer / status bar.
    case Id::Folder:          return "\xEF\x81\xBB";            // U+F07B nf-fa-folder
    case Id::SandboxOn:       return "\xF3\xB0\x95\xA5";        // U+F0565
    case Id::SandboxOff:      return "\xF3\xB0\xA6\x9E";        // U+F099E
    case Id::Context:         return "\xF3\xB0\x86\xBC";        // U+F01BC
    case Id::ContextHigh:     return "\xF3\xB1\x98\xBA";        // U+F163A
    case Id::Model:           return "\xEF\x83\xA7";            // U+F0E7
    case Id::Cache:           return "\xEF\x92\x9B";            // U+F49B
    case Id::Upload:          return "\xEF\x82\x93";            // U+F093
    case Id::Download:        return "\xEF\x80\x99";            // U+F019

    // Task tree markers.
    case Id::StateDot:        return "\xE2\x97\x8F";            // U+25CF (common Unicode, not PUA)
    case Id::ActiveMarker:    return "\xF3\xB0\x90\x8C";        // U+F040C
    case Id::UnreadMarker:    return "\xEF\x94\xAB";            // U+F52B
    case Id::InterruptedMarker: return "\xF3\xB0\x85\x99";      // U+F0159
    case Id::StoppedMarker:   return "\xF3\xB0\x99\xA6";        // U+F0666
    case Id::SkippedMarker:   return "\xEF\x94\x97";            // U+F517
    case Id::BlockedMarker:   return "\xF3\xB0\x8C\xBE";        // U+F033E
    case Id::IdleMarker:      return "\xF3\xB0\x9D\xA6";        // U+F0766
    case Id::WaitingDepsMarker: return "\xF3\xB0\x85\x90";      // U+F0150
    case Id::ProcessingMarker:  return "\xEF\x94\x9B";          // U+F51B
    case Id::ToolCallingMarker: return "\xF3\xB0\x96\xB7";      // U+F05B7
    case Id::CompletedMarker: return "\xEF\x81\x98";            // U+F058 nf-fa-check_circle
    case Id::ErrorMarker:     return "\xEE\x99\x94";            // U+E654
    case Id::CancelledMarker: return "\xF3\xB0\x9C\xBA";        // U+F073A

    // Input mode badge.
    case Id::ModeText:        return "\xF3\xB0\x86\x8E";        // U+F018E
    case Id::ModeCommand:     return "\xF3\xB0\x98\xB3";        // U+F0633
    case Id::ModeLocalShell:  return "\xEE\x9A\x91";            // U+E691
    case Id::ModeShell:       return "\xEE\x9E\x95";            // U+E795
    case Id::ModeRejected:    return "\xEE\x99\x94";            // U+E654

    // Session tab, todo list.
    case Id::Session:         return "\xF3\xB0\xAC\x9A";        // U+F0B1A
    case Id::TodoPending:     return "\xF3\xB0\x84\xB1";        // U+F0131
    case Id::TodoInProgress:  return "\xF3\xB0\xA1\x96";        // U+F0856
    case Id::TodoCompleted:   return "\xF3\xB0\x84\xB2";        // U+F0132
    case Id::TodoCancelled:   return "\xF3\xB0\x85\x98";        // U+F0158
    }
    return "";
}

// Every fallback is a single ASCII byte (one terminal cell).
inline const char *Ascii(Id id)
{
    switch (id)
    {
    // Footer / status bar.
    case Id::Folder:          return "#";  // directory
    case Id::SandboxOn:       return "+";  // sandbox enabled
    case Id::SandboxOff:      return "-";  // sandbox disabled
    case Id::Context:         return "c";  // context usage
    case Id::ContextHigh:     return "C";  // context near fold water line
    case Id::Model:           return "m";  // model name
    case Id::Cache:           return "%";  // cache hit rate
    case Id::Upload:          return "u";  // prompt/upload tokens
    case Id::Download:        return "d";  // completion/download tokens

    // Task tree markers.
    case Id::StateDot:        return "o";
    case Id::ActiveMarker:    return ">";
    case Id::UnreadMarker:    return "*";
    case Id::InterruptedMarker: return "i";
    case Id::StoppedMarker:   return "s";
    case Id::SkippedMarker:   return "/";
    case Id::BlockedMarker:   return "b";
    case Id::IdleMarker:      return ".";
    case Id::WaitingDepsMarker: return ":";
    case Id::ProcessingMarker:  return "~";
    case Id::ToolCallingMarker: return "t";
    case Id::CompletedMarker: return "v";
    case Id::ErrorMarker:     return "!";
    case Id::CancelledMarker: return "x";

    // Input mode badge.
    case Id::ModeText:        return ">";
    case Id::ModeCommand:     return ":";
    case Id::ModeLocalShell:  return "$";
    case Id::ModeShell:       return "#";
    case Id::ModeRejected:    return "!";

    // Session tab, todo list.
    case Id::Session:         return "@";
    case Id::TodoPending:     return ".";
    case Id::TodoInProgress:  return ">";
    case Id::TodoCompleted:   return "v";
    case Id::TodoCancelled:   return "x";
    }
    return "";
}

inline Mode &ModeSlot()
{
    static Mode mode = Mode::Nerd;
    return mode;
}

inline std::once_flag &InitFlag()
{
    static std::once_flag flag;
    return flag;
}

// Pure: "ascii" -> Ascii; everything else (nullptr, "nerd", typos, empty) -> Nerd.
inline Mode ModeFromString(const char *v)
{
    return (v && std::strncmp(v, "ascii", 5) == 0 && v[5] == '\0') ? Mode::Ascii : Mode::Nerd;
}

inline void InitFromEnv()
{
    ModeSlot() = ModeFromString(std::getenv("EDGECLAW_ICONS"));
}

} // namespace detail

// Parse the EDGECLAW_ICONS value (exposed for tests): "ascii" -> Ascii, else Nerd.
inline Mode ModeFromString(const char *value)
{
    return detail::ModeFromString(value);
}

inline void Init()
{
    std::call_once(detail::InitFlag(), detail::InitFromEnv);
}

inline Mode CurrentMode()
{
    Init();
    return detail::ModeSlot();
}

// The glyph for |id| in the active mode.
inline const char *Icon(Id id)
{
    Init();
    return CurrentMode() == Mode::Ascii ? detail::Ascii(id) : detail::Nerd(id);
}

// Explicit renderings, for code that needs a specific form regardless of mode
// (e.g. an assertion that compares against the nerd literal).
inline const char *IconNerd(Id id)
{
    return detail::Nerd(id);
}

inline const char *IconAscii(Id id)
{
    return detail::Ascii(id);
}

// Test hook: force a mode and suppress env detection. Not thread-safe with a
// concurrent render; intended for single-threaded unit tests only.
inline void SetModeForTesting(Mode mode)
{
    std::call_once(detail::InitFlag(), [] {}); // mark initialised: env must not override us
    detail::ModeSlot() = mode;
}

// Every semantic id, for exhaustive tests (e.g. "all ASCII fallbacks are one cell").
inline const std::vector<Id> &AllIds()
{
    static const std::vector<Id> ids = {
        Id::Folder, Id::SandboxOn, Id::SandboxOff, Id::Context, Id::ContextHigh, Id::Model, Id::Cache,
        Id::Upload, Id::Download, Id::StateDot, Id::ActiveMarker, Id::UnreadMarker, Id::InterruptedMarker,
        Id::StoppedMarker, Id::SkippedMarker, Id::BlockedMarker, Id::IdleMarker, Id::WaitingDepsMarker,
        Id::ProcessingMarker, Id::ToolCallingMarker, Id::CompletedMarker, Id::ErrorMarker, Id::CancelledMarker,
        Id::ModeText, Id::ModeCommand, Id::ModeLocalShell, Id::ModeShell, Id::ModeRejected, Id::Session,
        Id::TodoPending, Id::TodoInProgress, Id::TodoCompleted, Id::TodoCancelled,
    };
    return ids;
}

} // namespace edc::icons
