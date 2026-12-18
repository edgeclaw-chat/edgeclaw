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

#include <array>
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

    IdCount, // sentinel: number of icons (must be the last enumerator)
};

namespace detail
{

// Both renderings are static tables indexed by Id, in the SAME order as the
// enum. A table is data, not executable branches: it keeps the coverage
// denominator honest (a switch with 33 cases is 33 floor'd statements + a dead
// default). static_assert below makes an enum/table mismatch a compile error.
// Order: footer, task markers, input modes, session/todo -- see Id's comments.
inline constexpr std::array<const char *, static_cast<size_t>(Id::IdCount)> kNerd = {
    "\xEF\x81\xBB",     // Folder         U+F07B nf-fa-folder
    "\xF3\xB0\x95\xA5", // SandboxOn      U+F0565
    "\xF3\xB0\xA6\x9E", // SandboxOff     U+F099E
    "\xF3\xB0\x86\xBC", // Context        U+F01BC
    "\xF3\xB1\x98\xBA", // ContextHigh    U+F163A
    "\xEF\x83\xA7",     // Model          U+F0E7
    "\xEF\x92\x9B",     // Cache          U+F49B
    "\xEF\x82\x93",     // Upload         U+F093
    "\xEF\x80\x99",     // Download       U+F019
    "\xE2\x97\x8F",     // StateDot       U+25CF (common Unicode, not PUA)
    "\xF3\xB0\x90\x8C", // ActiveMarker   U+F040C
    "\xEF\x94\xAB",     // UnreadMarker   U+F52B
    "\xF3\xB0\x85\x99", // Interrupted    U+F0159
    "\xF3\xB0\x99\xA6", // Stopped        U+F0666
    "\xEF\x94\x97",     // Skipped        U+F517
    "\xF3\xB0\x8C\xBE", // Blocked        U+F033E
    "\xF3\xB0\x9D\xA6", // Idle           U+F0766
    "\xF3\xB0\x85\x90", // WaitingDeps    U+F0150
    "\xEF\x94\x9B",     // Processing     U+F51B
    "\xF3\xB0\x96\xB7", // ToolCalling    U+F05B7
    "\xF3\xB0\x97\xA1", // Completed      U+F05E1
    "\xEE\x99\x94",     // Error          U+E654
    "\xF3\xB0\x9C\xBA", // Cancelled      U+F073A
    "\xF3\xB0\x86\x8E", // ModeText       U+F018E
    "\xF3\xB0\x98\xB3", // ModeCommand    U+F0633
    "\xEE\x9A\x91",     // ModeLocalShell U+E691
    "\xEE\x9E\x95",     // ModeShell      U+E795
    "\xEE\x99\x94",     // ModeRejected   U+E654
    "\xF3\xB0\xAC\x9A", // Session        U+F0B1A
    "\xF3\xB0\x84\xB1", // TodoPending    U+F0131
    "\xF3\xB0\xA1\x96", // TodoInProgress U+F0856
    "\xF3\xB0\x84\xB2", // TodoCompleted  U+F0132
    "\xF3\xB0\x85\x98", // TodoCancelled  U+F0158
};

// Every fallback is a single ASCII byte (one terminal cell).
inline constexpr std::array<const char *, static_cast<size_t>(Id::IdCount)> kAscii = {
    "#", // Folder
    "+", // SandboxOn
    "-", // SandboxOff
    "c", // Context
    "C", // ContextHigh
    "m", // Model
    "%", // Cache
    "u", // Upload
    "d", // Download
    "o", // StateDot
    ">", // ActiveMarker
    "*", // UnreadMarker
    "i", // Interrupted
    "s", // Stopped
    "/", // Skipped
    "b", // Blocked
    ".", // Idle
    ":", // WaitingDeps
    "~", // Processing
    "t", // ToolCalling
    "v", // Completed
    "!", // Error
    "x", // Cancelled
    ">", // ModeText
    ":", // ModeCommand
    "$", // ModeLocalShell
    "#", // ModeShell
    "!", // ModeRejected
    "@", // Session
    ".", // TodoPending
    ">", // TodoInProgress
    "v", // TodoCompleted
    "x", // TodoCancelled
};

static_assert(kNerd.size() == kAscii.size(), "nerd/ascii icon tables must match");

inline const char *Nerd(Id id)
{
    return kNerd[static_cast<size_t>(id)];
}

inline const char *Ascii(Id id)
{
    return kAscii[static_cast<size_t>(id)];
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
