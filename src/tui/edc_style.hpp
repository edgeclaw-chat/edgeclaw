#pragma once

#include "edc_theme.hpp"

#include <cmath>
#include <cstring>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/color.hpp>
#include <memory>
#include <string>

namespace edc
{
namespace style
{

struct Palette
{
    ::ftxui::Color window_bg;
    ::ftxui::Color pane_bg;
    ::ftxui::Color text_dim;
    ::ftxui::Color text;
    ::ftxui::Color line_dim;
    ::ftxui::Color dialog_bg;

    ::ftxui::Color accent;
    ::ftxui::Color ok;
    ::ftxui::Color warn;
    ::ftxui::Color error;
    ::ftxui::Color interrupted;
    ::ftxui::Color thought_open;
    ::ftxui::Color thought_closed;

    ::ftxui::Color prompt;
    ::ftxui::Color user_rule;

    ::ftxui::Color md_h1;
    ::ftxui::Color md_h1_bg;
    ::ftxui::Color md_h2;
    ::ftxui::Color md_h3;
    ::ftxui::Color md_h4;
    ::ftxui::Color md_h5;
    ::ftxui::Color md_h6;
    ::ftxui::Color md_code;
    ::ftxui::Color md_code_inline;
    ::ftxui::Color md_code_bg;
    ::ftxui::Color md_rule;
    ::ftxui::Color md_quote;
    ::ftxui::Color md_list;
    ::ftxui::Color md_link;
    ::ftxui::Color md_table_head;

    ::ftxui::Color paste_text;
    ::ftxui::Color paste_surface;
    ::ftxui::Color mention_text;

    ::ftxui::Color syntax_comment;
    ::ftxui::Color syntax_keyword;
    ::ftxui::Color syntax_string;
    ::ftxui::Color syntax_number;
    ::ftxui::Color syntax_function;
    ::ftxui::Color syntax_variable;
    ::ftxui::Color syntax_type;
    ::ftxui::Color syntax_operator;
    ::ftxui::Color syntax_constant;
    ::ftxui::Color syntax_punctuation;

    ::ftxui::Color diff_add_bg;
    ::ftxui::Color diff_del_bg;
};

constexpr double kMinSurfaceSeparation = 1.25;

inline const Palette &dark_palette()
{
    static const Palette k = {
        ::ftxui::Color::RGB(14, 15, 13),
        ::ftxui::Color::RGB(39, 40, 34),
        ::ftxui::Color::RGB(117, 113, 94),
        ::ftxui::Color::RGB(248, 248, 242),
        ::ftxui::Color::RGB(73, 72, 62),
        ::ftxui::Color::RGB(62, 61, 50),
        ::ftxui::Color::RGB(102, 217, 239),
        ::ftxui::Color::RGB(166, 226, 46),
        ::ftxui::Color::RGB(230, 219, 116),
        ::ftxui::Color::RGB(249, 38, 114),
        ::ftxui::Color::RGB(253, 151, 31),
        ::ftxui::Color::RGB(230, 219, 116),
        ::ftxui::Color::RGB(138, 131, 69),
        ::ftxui::Color::RGB(102, 217, 239),
        ::ftxui::Color::RGB(102, 217, 239),
        ::ftxui::Color::RGB(39, 40, 34),
        ::ftxui::Color::RGB(249, 38, 114),
        ::ftxui::Color::RGB(230, 219, 116),
        ::ftxui::Color::RGB(253, 151, 31),
        ::ftxui::Color::RGB(102, 217, 239),
        ::ftxui::Color::RGB(174, 129, 255),
        ::ftxui::Color::RGB(166, 226, 46),
        ::ftxui::Color::RGB(248, 248, 242),
        ::ftxui::Color::RGB(174, 129, 255),
        ::ftxui::Color::RGB(62, 61, 50),
        ::ftxui::Color::RGB(73, 72, 62),
        ::ftxui::Color::RGB(117, 113, 94),
        ::ftxui::Color::RGB(249, 38, 114),
        ::ftxui::Color::RGB(102, 217, 239),
        ::ftxui::Color::RGB(230, 219, 116),
        ::ftxui::Color::RGB(255, 198, 109),
        ::ftxui::Color::RGB(59, 50, 38),
        ::ftxui::Color::RGB(249, 38, 114),
        ::ftxui::Color::RGB(117, 113, 94),
        ::ftxui::Color::RGB(249, 38, 114),
        ::ftxui::Color::RGB(230, 219, 116),
        ::ftxui::Color::RGB(174, 129, 255),
        ::ftxui::Color::RGB(166, 226, 46),
        ::ftxui::Color::RGB(248, 248, 242),
        ::ftxui::Color::RGB(102, 217, 239),
        ::ftxui::Color::RGB(249, 38, 114),
        ::ftxui::Color::RGB(174, 129, 255),
        ::ftxui::Color::RGB(117, 113, 94),
        ::ftxui::Color::RGB(24, 38, 30),
        ::ftxui::Color::RGB(36, 25, 28),
    };
    return k;
}

inline const Palette &light_palette()
{
    static const Palette k = {
        ::ftxui::Color::RGB(223, 223, 223),
        ::ftxui::Color::RGB(255, 255, 255),
        ::ftxui::Color::RGB(159, 159, 143),
        ::ftxui::Color::RGB(0, 0, 0),
        ::ftxui::Color::RGB(204, 204, 204),
        ::ftxui::Color::RGB(226, 226, 226),
        ::ftxui::Color::RGB(40, 198, 228),
        ::ftxui::Color::RGB(106, 175, 25),
        ::ftxui::Color::RGB(253, 151, 31),
        ::ftxui::Color::RGB(249, 38, 114),
        ::ftxui::Color::RGB(253, 151, 31),
        ::ftxui::Color::RGB(138, 131, 69),
        ::ftxui::Color::RGB(168, 154, 94),
        ::ftxui::Color::RGB(40, 198, 228),
        ::ftxui::Color::RGB(40, 198, 228),
        ::ftxui::Color::RGB(248, 248, 240),
        ::ftxui::Color::RGB(249, 38, 114),
        ::ftxui::Color::RGB(242, 90, 0),
        ::ftxui::Color::RGB(253, 151, 31),
        ::ftxui::Color::RGB(40, 198, 228),
        ::ftxui::Color::RGB(174, 129, 255),
        ::ftxui::Color::RGB(106, 175, 25),
        ::ftxui::Color::RGB(0, 0, 0),
        ::ftxui::Color::RGB(174, 129, 255),
        ::ftxui::Color::RGB(237, 237, 237),
        ::ftxui::Color::RGB(224, 224, 224),
        ::ftxui::Color::RGB(159, 159, 143),
        ::ftxui::Color::RGB(249, 38, 114),
        ::ftxui::Color::RGB(40, 198, 228),
        ::ftxui::Color::RGB(242, 90, 0),
        ::ftxui::Color::RGB(138, 90, 0),
        ::ftxui::Color::RGB(255, 240, 209),
        ::ftxui::Color::RGB(249, 38, 114),
        ::ftxui::Color::RGB(159, 159, 143),
        ::ftxui::Color::RGB(249, 38, 114),
        ::ftxui::Color::RGB(138, 90, 0),
        ::ftxui::Color::RGB(174, 60, 180),
        ::ftxui::Color::RGB(106, 175, 25),
        ::ftxui::Color::RGB(0, 0, 0),
        ::ftxui::Color::RGB(40, 138, 170),
        ::ftxui::Color::RGB(249, 38, 114),
        ::ftxui::Color::RGB(174, 60, 180),
        ::ftxui::Color::RGB(159, 159, 143),
        ::ftxui::Color::RGB(218, 251, 225),
        ::ftxui::Color::RGB(255, 235, 233),
    };
    return k;
}

class IPalette
{
  public:
    virtual ~IPalette() = default;
    virtual const Palette &colors() const = 0;
};

inline std::shared_ptr<const IPalette> &palette_provider_slot()
{
    static std::shared_ptr<const IPalette> provider;
    return provider;
}

inline void SetPaletteProvider(std::shared_ptr<const IPalette> provider)
{
    palette_provider_slot() = std::move(provider);
}

inline const Palette &palette()
{
    if (const std::shared_ptr<const IPalette> &provider = palette_provider_slot())
        return provider->colors();
    return theme::IsLight() ? light_palette() : dark_palette();
}

inline ::ftxui::Color SyntaxColor(const Palette &pal, const char *name)
{
    if (!name)
        return pal.md_code;
    if (strcmp(name, "comment") == 0) return pal.syntax_comment;
    if (strcmp(name, "keyword") == 0) return pal.syntax_keyword;
    if (strcmp(name, "string") == 0)  return pal.syntax_string;
    if (strcmp(name, "number") == 0)  return pal.syntax_number;
    if (strcmp(name, "function") == 0) return pal.syntax_function;
    if (strcmp(name, "variable") == 0) return pal.syntax_variable;
    if (strcmp(name, "type") == 0)    return pal.syntax_type;
    if (strcmp(name, "operator") == 0) return pal.syntax_operator;
    if (strcmp(name, "constant") == 0) return pal.syntax_constant;
    if (strcmp(name, "punctuation") == 0) return pal.syntax_punctuation;
    return pal.md_code;
}

inline ::ftxui::Element split_gutter()
{
    return ::ftxui::hbox({
        ::ftxui::text(" "),
        ::ftxui::text("│") | ::ftxui::color(palette().line_dim),
    });
}

constexpr float kInputFrameFade = 0.55f;

inline ::ftxui::Color input_frame_color(const Palette &pal)
{
    return ::ftxui::Color::Interpolate(kInputFrameFade, pal.accent, ::ftxui::Color::RGB(0, 0, 0));
}

constexpr float kFrameDimFade = 0.82f;
inline ::ftxui::Color input_frame_color_dim(const Palette &pal)
{
    return ::ftxui::Color::Interpolate(kFrameDimFade, pal.accent, ::ftxui::Color::RGB(0, 0, 0));
}

constexpr float kInputPromptFade = 0.72f;

inline ::ftxui::Color input_prompt_color(const Palette &pal)
{
    return ::ftxui::Color::Interpolate(kInputPromptFade, pal.accent, ::ftxui::Color::RGB(0, 0, 0));
}

constexpr float kBadgeTextFade = 0.35f;
inline ::ftxui::Color badge_text_color(const Palette &pal)
{
    return ::ftxui::Color::Interpolate(kBadgeTextFade, pal.text, pal.text_dim);
}

inline ::ftxui::Color input_frame_ink()
{
    return ::ftxui::Color::RGB(0, 0, 0);
}

inline ::ftxui::Color input_paste_text()
{
    return palette().paste_text;
}

inline ::ftxui::Color input_mention_text()
{
    return palette().mention_text;
}

inline ::ftxui::Color input_paste_surface()
{
    return palette().paste_surface;
}

inline bool TaskStateProcessing(const std::string &state)
{
    return state == "LLM_PROCESSING" || state == "TOOL_CALLING";
}

inline bool TaskStateFailed(const std::string &state)
{
    return state == "ERROR";
}

inline ::ftxui::Color TaskStateColor(const Palette &pal, const std::string &state)
{
    if (state == "COMPLETED")
        return pal.ok;
    if (TaskStateFailed(state))
        return pal.error;
    if (TaskStateProcessing(state))
        return pal.accent;
    if (state == "INTERRUPTED")
        return pal.interrupted;
    if (state == "CANCELLED")
        return pal.text_dim;
    return pal.warn;
}

inline bool IsTaskStateName(const std::string &s)
{
    return s == "COMPLETED" || s == "ERROR" || s == "INTERRUPTED" || s == "CANCELLED" ||
           s == "IDLE" || s == "WAITING_DEPS" || s == "WAITING_INPUT" || TaskStateProcessing(s);
}

constexpr const char *kBlockGlyph = "■";

constexpr long long kBreathPeriodMs = 1800;

inline float breath_phase(long long elapsed_ms)
{
    long long phase = elapsed_ms % kBreathPeriodMs;
    if (phase < 0)
        phase += kBreathPeriodMs;
    constexpr double kPi = 3.14159265358979323846;
    const double radians = 2.0 * kPi * static_cast<double>(phase) / static_cast<double>(kBreathPeriodMs);
    return 0.5f * (1.0f - static_cast<float>(std::cos(radians)));
}

constexpr float kNoticeSurfaceFadeDark = 0.14f;
constexpr float kNoticeSurfaceFadeLight = 0.34f;

inline ::ftxui::Color notice_surface_bg(const Palette &pal)
{
    const float fade = theme::IsLight() ? kNoticeSurfaceFadeLight : kNoticeSurfaceFadeDark;
    return ::ftxui::Color::Interpolate(fade, pal.pane_bg, pal.accent);
}

constexpr float kBreathDimFade = 0.85f;

inline ::ftxui::Color breath_dim(const Palette &pal)
{
    return ::ftxui::Color::Interpolate(kBreathDimFade, pal.accent, pal.pane_bg);
}

inline ::ftxui::Color breath_accent(long long elapsed_ms)
{
    const Palette &pal = palette();
    const float phase = breath_phase(elapsed_ms);
    if (phase <= 0.0f)
        return breath_dim(pal);
    if (phase >= 1.0f)
        return pal.accent;
    return ::ftxui::Color::Interpolate(phase, breath_dim(pal), pal.accent);
}

inline ::ftxui::Color breath(const ::ftxui::Color &base, long long elapsed_ms)
{
    const Palette &pal = palette();
    const float phase = breath_phase(elapsed_ms);
    const ::ftxui::Color dim = ::ftxui::Color::Interpolate(kBreathDimFade, base, pal.pane_bg);
    if (phase <= 0.0f)
        return dim;
    if (phase >= 1.0f)
        return base;
    return ::ftxui::Color::Interpolate(phase, dim, base);
}

}
}
