#pragma once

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

enum class Id
{
    Folder,
    SandboxOn,
    SandboxOff,
    Context,
    ContextHigh,
    Model,
    Cache,
    Upload,
    Download,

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

    ModeText,
    ModeCommand,
    ModeLocalShell,
    ModeShell,
    ModeRejected,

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
    case Id::Folder:          return "\xEF\x81\xBB";
    case Id::SandboxOn:       return "\xF3\xB0\x95\xA5";
    case Id::SandboxOff:      return "\xF3\xB0\xA6\x9E";
    case Id::Context:         return "\xF3\xB0\x86\xBC";
    case Id::ContextHigh:     return "\xF3\xB1\x98\xBA";
    case Id::Model:           return "\xEF\x83\xA7";
    case Id::Cache:           return "\xEF\x92\x9B";
    case Id::Upload:          return "\xEF\x82\x93";
    case Id::Download:        return "\xEF\x80\x99";

    case Id::StateDot:        return "\xE2\x97\x8F";
    case Id::ActiveMarker:    return "\xF3\xB0\x90\x8C";
    case Id::UnreadMarker:    return "\xEF\x94\xAB";
    case Id::InterruptedMarker: return "\xF3\xB0\x85\x99";
    case Id::StoppedMarker:   return "\xF3\xB0\x99\xA6";
    case Id::SkippedMarker:   return "\xEF\x94\x97";
    case Id::BlockedMarker:   return "\xF3\xB0\x8C\xBE";
    case Id::IdleMarker:      return "\xF3\xB0\x9D\xA6";
    case Id::WaitingDepsMarker: return "\xF3\xB0\x85\x90";
    case Id::ProcessingMarker:  return "\xEF\x94\x9B";
    case Id::ToolCallingMarker: return "\xF3\xB0\x96\xB7";
    case Id::CompletedMarker: return "\xEF\x81\x98";
    case Id::ErrorMarker:     return "\xEE\x99\x94";
    case Id::CancelledMarker: return "\xF3\xB0\x9C\xBA";

    case Id::ModeText:        return "\xF3\xB0\x86\x8E";
    case Id::ModeCommand:     return "\xF3\xB0\x98\xB3";
    case Id::ModeLocalShell:  return "\xEE\x9A\x91";
    case Id::ModeShell:       return "\xEE\x9E\x95";
    case Id::ModeRejected:    return "\xEE\x99\x94";

    case Id::Session:         return "\xF3\xB0\xAC\x9A";
    case Id::TodoPending:     return "\xF3\xB0\x84\xB1";
    case Id::TodoInProgress:  return "\xF3\xB0\xA1\x96";
    case Id::TodoCompleted:   return "\xF3\xB0\x84\xB2";
    case Id::TodoCancelled:   return "\xF3\xB0\x85\x98";
    }
    return "";
}

inline const char *Ascii(Id id)
{
    switch (id)
    {
    case Id::Folder:          return "#";
    case Id::SandboxOn:       return "+";
    case Id::SandboxOff:      return "-";
    case Id::Context:         return "c";
    case Id::ContextHigh:     return "C";
    case Id::Model:           return "m";
    case Id::Cache:           return "%";
    case Id::Upload:          return "u";
    case Id::Download:        return "d";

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

    case Id::ModeText:        return ">";
    case Id::ModeCommand:     return ":";
    case Id::ModeLocalShell:  return "$";
    case Id::ModeShell:       return "#";
    case Id::ModeRejected:    return "!";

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

inline Mode ModeFromString(const char *v)
{
    return (v && std::strncmp(v, "ascii", 5) == 0 && v[5] == '\0') ? Mode::Ascii : Mode::Nerd;
}

inline void InitFromEnv()
{
    ModeSlot() = ModeFromString(std::getenv("EDGECLAW_ICONS"));
}

}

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

inline const char *Icon(Id id)
{
    Init();
    return CurrentMode() == Mode::Ascii ? detail::Ascii(id) : detail::Nerd(id);
}

inline const char *IconNerd(Id id)
{
    return detail::Nerd(id);
}

inline const char *IconAscii(Id id)
{
    return detail::Ascii(id);
}

inline void SetModeForTesting(Mode mode)
{
    std::call_once(detail::InitFlag(), [] {});
    detail::ModeSlot() = mode;
}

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

}
