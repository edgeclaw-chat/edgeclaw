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
// Single source of truth for the TUI look: every widget draws from
// style::palette(). Two palettes (dark/light); palette() picks one from the
// terminal background edc_theme resolved at startup.
namespace style
{

// Semantic colour roles, not raw values.
struct Palette
{
    // The backdrop: whatever the panes do not cover. A borderless layout spends this
    // colour on one job only -- the gutter between two panes -- so it is the only thing
    // that says "two panes meet here". It therefore has to be a visible step away from
    // pane_bg, which the old #1E1F1C was not: it sat 1.11:1 from #272822, under the
    // threshold of a perceptible edge, and a terminal themed after Monokai has #272822
    // as its own background -- so panes, gutter and terminal collapsed into one flat
    // field with no component boundaries left. Every surface pair is now kept at or
    // above kMinSurfaceSeparation (see the note on the palettes).
    ::ftxui::Color window_bg;
    ::ftxui::Color pane_bg;
    ::ftxui::Color text_dim;
    // Always explicit on both palettes: inheriting the terminal's default
    // foreground would pair a light terminal's black with the dark palette's
    // near-black pane.
    ::ftxui::Color text;
    // Rules and hairlines: the section rules, the todo header rule, the markdown
    // rule, and the split's one-cell divider. It has to stay readable on BOTH the
    // pane and the gutter, since the divider is drawn in the gutter and the section
    // rules on the pane.
    ::ftxui::Color line_dim;
    // The raised surface: modals and popups float over a pane, so this is the tone
    // that tells them apart from what is underneath (1.36:1 dark, 1.30:1 light). It
    // was white on the light palette, i.e. identical to the pane, which left every
    // popup with no surface of its own.
    ::ftxui::Color dialog_bg;

    ::ftxui::Color accent;         // cyan: headers, in_progress, spinner
    ::ftxui::Color ok;             // green: success/COMPLETED, nothing else
    ::ftxui::Color warn;           // yellow: foreground group, IDLE/WAITING
    ::ftxui::Color error;          // ERROR, i.e. it failed by itself
    ::ftxui::Color interrupted;    // INTERRUPTED: the loop stopped under it, not a failure
    ::ftxui::Color thought_open;   // expanded "Thought" toggle
    ::ftxui::Color thought_closed; // collapsed "Thought" toggle

    ::ftxui::Color prompt;    // the "❯ " input prompt glyph
    ::ftxui::Color user_rule; // heavy rule marking user messages

    // Markdown syntax mapping (Monokai). No role uses green -- that is Palette::ok.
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
    ::ftxui::Color md_table_head; // table header row text / separator

    // Input-box CONTENT colours. They were function-local hard-coded RGB until the
    // theming provider arrived: leaving them there meant an imported theme repainted
    // every widget but the two tokens in the input line. They are slots now so a
    // custom palette owns them too (see edc_colorscheme's role table).
    ::ftxui::Color paste_text;    // folded `[Pasted #n]` chip glyphs
    ::ftxui::Color paste_surface; // the chip's own surface
    ::ftxui::Color mention_text;  // an `@file` reference

    // Syntax highlighting colours for fenced code blocks. One slot per
    // edc_syntax_group (see src/common/edc_syntax.h); SyntaxColor() maps a
    // group name to its slot. Kept last so the existing aggregate initialisers
    // below only need the new values appended, in the same order.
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

    // Row backgrounds for unified-diff code blocks: added lines green-tinted,
    // removed lines red-tinted, like opencode's diff renderable. Kept last so
    // the aggregate initialisers below only append two values.
    ::ftxui::Color diff_add_bg;
    ::ftxui::Color diff_del_bg;
};

// Function-local statics on purpose: ftxui::Color::RGB() resolves against the
// current terminal (Terminal::ColorSupport()), which is not ready during C++
// static initialization -- a file-scope object would run before main() and can
// crash.

// Smallest contrast ratio allowed between a surface and the surface drawn on top of
// it (pane on backdrop, hairline on either). Below this a boundary stops being an
// edge and becomes a rumour: 1.11:1 was invisible, 1.25:1 reads as a step on an
// ordinary panel. Asserted in tests/test_theme.cpp.
constexpr double kMinSurfaceSeparation = 1.25;

// The original Monokai, for dark terminals.
inline const Palette &dark_palette()
{
    static const Palette k = {
        // Not Monokai's #272822: the backdrop has to be its own, darker tone so the
        // panes and the split gutter stay distinguishable (1.29:1 against the pane).
        ::ftxui::Color::RGB(14, 15, 13),    // window_bg
        ::ftxui::Color::RGB(39, 40, 34),    // pane_bg
        ::ftxui::Color::RGB(117, 113, 94),  // text_dim
        ::ftxui::Color::RGB(248, 248, 242), // text
        ::ftxui::Color::RGB(73, 72, 62),    // line_dim
        ::ftxui::Color::RGB(62, 61, 50),    // dialog_bg
        ::ftxui::Color::RGB(102, 217, 239), // accent
        ::ftxui::Color::RGB(166, 226, 46),  // ok
        ::ftxui::Color::RGB(230, 219, 116), // warn
        ::ftxui::Color::RGB(249, 38, 114),  // error
        ::ftxui::Color::RGB(253, 151, 31),  // interrupted (Monokai orange)
        ::ftxui::Color::RGB(230, 219, 116), // thought_open
        ::ftxui::Color::RGB(138, 131, 69),  // thought_closed
        ::ftxui::Color::RGB(102, 217, 239), // prompt
        ::ftxui::Color::RGB(102, 217, 239), // user_rule
        ::ftxui::Color::RGB(39, 40, 34),    // md_h1
        ::ftxui::Color::RGB(249, 38, 114),  // md_h1_bg
        ::ftxui::Color::RGB(230, 219, 116), // md_h2
        ::ftxui::Color::RGB(253, 151, 31),  // md_h3
        ::ftxui::Color::RGB(102, 217, 239), // md_h4
        ::ftxui::Color::RGB(174, 129, 255), // md_h5
        ::ftxui::Color::RGB(166, 226, 46),  // md_h6
        ::ftxui::Color::RGB(248, 248, 242), // md_code
        ::ftxui::Color::RGB(174, 129, 255), // md_code_inline
        ::ftxui::Color::RGB(62, 61, 50),    // md_code_bg
        ::ftxui::Color::RGB(73, 72, 62),    // md_rule
        ::ftxui::Color::RGB(117, 113, 94),  // md_quote
        ::ftxui::Color::RGB(249, 38, 114),  // md_list
        ::ftxui::Color::RGB(102, 217, 239), // md_link
        ::ftxui::Color::RGB(230, 219, 116), // md_table_head
        ::ftxui::Color::RGB(255, 198, 109), // paste_text (was input_paste_text())
        ::ftxui::Color::RGB(59, 50, 38),    // paste_surface
        ::ftxui::Color::RGB(249, 38, 114),  // mention_text (keyword pink)
        ::ftxui::Color::RGB(117, 113, 94),  // syntax_comment
        ::ftxui::Color::RGB(249, 38, 114),  // syntax_keyword (Monokai pink)
        ::ftxui::Color::RGB(230, 219, 116), // syntax_string (yellow-green)
        ::ftxui::Color::RGB(174, 129, 255), // syntax_number (purple)
        ::ftxui::Color::RGB(166, 226, 46),  // syntax_function (green)
        ::ftxui::Color::RGB(248, 248, 242), // syntax_variable (foreground)
        ::ftxui::Color::RGB(102, 217, 239), // syntax_type (cyan)
        ::ftxui::Color::RGB(249, 38, 114),  // syntax_operator
        ::ftxui::Color::RGB(174, 129, 255), // syntax_constant
        ::ftxui::Color::RGB(117, 113, 94),  // syntax_punctuation
        ::ftxui::Color::RGB(24, 38, 30),    // diff_add_bg: GitHub dark diff green (rgb(24,38,30))
        ::ftxui::Color::RGB(36, 25, 28),    // diff_del_bg: GitHub dark diff red (rgb(36,25,28))
    };
    return k;
}

// Monokai Light, used verbatim: https://github.com/rjfranco/monokai-light
// Its syntax colours sit at 2.0-3.8:1 on white (below WCAG AA) -- that is the
// look, not an oversight. The Thought toggle keeps the dark palette's yellow
// hue at an intensity that survives a white surface.
inline const Palette &light_palette()
{
    static const Palette k = {
        // Darkened from Monokai Light's inactiveSelection #EDEDED, which sat only
        // 1.17:1 from the white pane -- the same "one flat field" failure the dark
        // palette had. 1.32:1 against the pane, and line_dim is a step below both.
        ::ftxui::Color::RGB(223, 223, 223), // window_bg
        ::ftxui::Color::RGB(255, 255, 255), // pane_bg
        ::ftxui::Color::RGB(159, 159, 143), // text_dim
        ::ftxui::Color::RGB(0, 0, 0),       // text
        // Monokai Light's invisibles is #E0E0E0, i.e. exactly the backdrop: a rule in
        // that colour vanishes into the gutter and is barely there on white. One step
        // down (1.61:1 on the pane, 1.21:1 on the gutter) makes rules read as lines.
        ::ftxui::Color::RGB(204, 204, 204), // line_dim
        ::ftxui::Color::RGB(226, 226, 226), // dialog_bg (raised surface, not the pane)
        ::ftxui::Color::RGB(40, 198, 228),  // accent
        ::ftxui::Color::RGB(106, 175, 25),  // ok
        ::ftxui::Color::RGB(253, 151, 31),  // warn
        ::ftxui::Color::RGB(249, 38, 114),  // error
        ::ftxui::Color::RGB(253, 151, 31),  // interrupted (Monokai orange)
        ::ftxui::Color::RGB(138, 131, 69),  // thought_open
        ::ftxui::Color::RGB(168, 154, 94),  // thought_closed
        ::ftxui::Color::RGB(40, 198, 228),  // prompt
        ::ftxui::Color::RGB(40, 198, 228),  // user_rule
        ::ftxui::Color::RGB(248, 248, 240), // md_h1
        ::ftxui::Color::RGB(249, 38, 114),  // md_h1_bg
        ::ftxui::Color::RGB(242, 90, 0),    // md_h2
        ::ftxui::Color::RGB(253, 151, 31),  // md_h3
        ::ftxui::Color::RGB(40, 198, 228),  // md_h4
        ::ftxui::Color::RGB(174, 129, 255), // md_h5
        ::ftxui::Color::RGB(106, 175, 25),  // md_h6
        ::ftxui::Color::RGB(0, 0, 0),       // md_code
        ::ftxui::Color::RGB(174, 129, 255), // md_code_inline
        ::ftxui::Color::RGB(237, 237, 237), // md_code_bg
        ::ftxui::Color::RGB(224, 224, 224), // md_rule
        ::ftxui::Color::RGB(159, 159, 143), // md_quote
        ::ftxui::Color::RGB(249, 38, 114),  // md_list
        ::ftxui::Color::RGB(40, 198, 228),  // md_link
        ::ftxui::Color::RGB(242, 90, 0),    // md_table_head
        ::ftxui::Color::RGB(138, 90, 0),    // paste_text (was input_paste_text())
        ::ftxui::Color::RGB(255, 240, 209), // paste_surface
        ::ftxui::Color::RGB(249, 38, 114),  // mention_text (keyword pink)
        ::ftxui::Color::RGB(159, 159, 143), // syntax_comment
        ::ftxui::Color::RGB(249, 38, 114),  // syntax_keyword
        ::ftxui::Color::RGB(138, 90, 0),    // syntax_string (dark ochre, legible on white)
        ::ftxui::Color::RGB(174, 60, 180),  // syntax_number (purple)
        ::ftxui::Color::RGB(106, 175, 25),  // syntax_function (green)
        ::ftxui::Color::RGB(0, 0, 0),       // syntax_variable (foreground)
        ::ftxui::Color::RGB(40, 138, 170),  // syntax_type (darker cyan)
        ::ftxui::Color::RGB(249, 38, 114),  // syntax_operator
        ::ftxui::Color::RGB(174, 60, 180),  // syntax_constant
        ::ftxui::Color::RGB(159, 159, 143), // syntax_punctuation
        ::ftxui::Color::RGB(218, 251, 225), // diff_add_bg: GitHub light diff green (#dafbe1)
        ::ftxui::Color::RGB(255, 235, 233), // diff_del_bg: GitHub light diff red   (#ffebe9)
    };
    return k;
}

// Palette port: the render layer takes colours from palette(). Tests install a
// fixed provider to render (or replay) with a known palette without depending
// on the terminal; a provider, once installed, wins over the theme.
class IPalette
{
  public:
    virtual ~IPalette() = default;
    virtual const Palette &colors() const = 0;
};

// Function-local static + inline: one slot per process (same object as palette()).
inline std::shared_ptr<const IPalette> &palette_provider_slot()
{
    static std::shared_ptr<const IPalette> provider;
    return provider;
}

// Install a provider; nullptr restores the built-in theme selection.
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

// Colour for one syntax group. |name| is the capture group name produced by
// edc_syntax_group_name() in the C highlighter ("keyword", "function", ...).
// Unknown names fall back to the plain code colour, so a new grammar capture
// group can never crash rendering.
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

// ── The borderless split's seam ──────────────────────────────
// One cell of backdrop plus one hairline: the only boundary the borderless layout
// draws. Neither pane carries a frame, so this is what has to survive -- and pure
// tonal contrast did not: the old two-blank-cell separator was painted in window_bg,
// 1.11:1 from pane_bg, which reads as nothing (and as exactly nothing on a terminal
// themed after Monokai, where pane_bg IS the terminal's own background). Hence the
// hairline, in the same dim rule colour the section headers, the todo header and the
// input box already wear. It is also ResizableSplit's drag handle, so a visible mark
// is honest: that column is grabbable.
inline ::ftxui::Element split_gutter()
{
    return ::ftxui::hbox({
        ::ftxui::text(" "),
        ::ftxui::text("│") | ::ftxui::color(palette().line_dim),
    });
}

// ── The input box's accents ──────────────────────────────────
// ── The input box's colours ─────────────────────────────────
// One hue, two steps of brightness, both derived from the theme accent rather than hard-coded,
// so the box follows the colour scheme.
//
// The plain accent is Monokai's #66D9EF (an INK colour, meant for small text): as a full-width
// rule and a filled badge it reads as neon. So the frame -- both rules and the badge's fill --
// wears it mixed 0.55 of the way to black in linear light, which is roughly half its
// luminance: still clearly the scheme's blue, no longer a lamp, and black glyphs still clear
// ~6:1 on it.
constexpr float kInputFrameFade = 0.55f;

inline ::ftxui::Color input_frame_color(const Palette &pal)
{
    return ::ftxui::Color::Interpolate(kInputFrameFade, pal.accent, ::ftxui::Color::RGB(0, 0, 0));
}

// The same accent mixed much further towards black: the "off" state of the input-frame badge.
// Used for inactive session tabs so both states are the same hue at two brightnesses.
constexpr float kFrameDimFade = 0.82f;
inline ::ftxui::Color input_frame_color_dim(const Palette &pal)
{
    return ::ftxui::Color::Interpolate(kFrameDimFade, pal.accent, ::ftxui::Color::RGB(0, 0, 0));
}

// The prompt glyph sits one step darker again: a single cell at the badge's brightness reads as
// a lamp next to dim body text, and the glyph only has to mark where typing starts.
constexpr float kInputPromptFade = 0.72f;

inline ::ftxui::Color input_prompt_color(const Palette &pal)
{
    // Note: Color::Interpolate blends in LINEAR light, so these fractions are considerably
    // larger than the sRGB result suggests (0.4 yields RGB(82,172,189) -- barely darker).
    // Interpolating towards Color::RGB(0,0,0), NOT towards Color::Black(): a Palette1 colour
    // makes Interpolate return one of its arguments instead of mixing, and NOT towards
    // window_bg either -- on the light palette that is white, i.e. it would brighten the glyph.
    return ::ftxui::Color::Interpolate(kInputPromptFade, pal.accent, ::ftxui::Color::RGB(0, 0, 0));
}

// Ink for the mode badge, which sits on `notice_surface_bg` (a faint accent wash).
// The wash is dark on the dark palette and near-white on the light one, so the ink has
// to move the OPPOSITE way to stay legible: full accent on dark (~4.3:1), and accent
// mixed 0.72 toward black on light (~4.8:1). A single fade cannot do both -- on the
// dark wash darkening the accent kills the contrast.
constexpr float kBadgeInkFadeLight = 0.72f;
inline ::ftxui::Color badge_ink_color(const Palette &pal)
{
    return theme::IsLight()
               ? ::ftxui::Color::Interpolate(kBadgeInkFadeLight, pal.accent, ::ftxui::Color::RGB(0, 0, 0))
               : pal.accent;
}

// The badge's glyphs: pure black on the accent fill (~12:1 on the dark palette's cyan, ~9:1 on
// the light one's deeper blue). Fixed black rather than a palette slot on purpose -- the fill
// is light in both themes, so black is the ink that always works.
inline ::ftxui::Color input_frame_ink()
{
    return ::ftxui::Color::RGB(0, 0, 0);
}

// ── The input box's token colours ───────────────────────────
// Two kinds of atomic token live in the draft: a folded paste block (a chip: bytes behind it)
// and an `@file` mention (a reference). They are two different things and must not look alike.
//
// Why a WARM hue for the paste chip, in a UI whose chrome is cyan/green/yellow/orange/pink/
// olive (see the notes on Palette): a folded block exists ONLY in the input line -- a bubble
// shows the expanded text, never the chip -- and no status colour is ever painted there. So
// the local context is free, and amber gives the one thing the palette's own hues cannot: a
// colour that is neither the chrome accent (cyan, which marks references and headers) nor the
// markdown inline-code purple (which the replies are full of). Two tokens side by side --
// `@a.c` in keyword pink, `[Pasted #1]` amber on its own surface -- read as two kinds at a
// glance instead of as one long highlight.
//
// Deliberately NOT a Palette slot: this is a piece of CONTENT (like the markdown syntax
// colours), not a semantic role of the chrome, and it follows the theme on its own below.
inline ::ftxui::Color input_paste_text()
{
    return palette().paste_text;
}

// An `@file` mention wears the KEYWORD colour (Monokai's pink). Same reasoning as the paste
// chip above: a mention only ever appears in the input line, where no status colour is
// painted, so reusing the error/pink hue carries no risk here -- and it is exactly the hue a
// reader already associates with "keyword". No underline: the colour says it, and an
// underlined token next to a solid chip reads as two decorations instead of two kinds.
inline ::ftxui::Color input_mention_text()
{
    return palette().mention_text;
}

inline ::ftxui::Color input_paste_surface()
{
    return palette().paste_surface;
}

// One vocabulary for the scheduler's task-state names. The task tree paints its markers with
// this table, the todo list takes the failure colour of its current step from it, and a reply
// that carries a state as a `code span` is coloured by it (see markdown.cpp), so the three
// cannot drift apart.
//
// Processing = working right now (the states edc_task_is_running marks).
inline bool TaskStateProcessing(const std::string &state)
{
    return state == "LLM_PROCESSING" || state == "TOOL_CALLING";
}

inline bool TaskStateFailed(const std::string &state)
{
    return state == "ERROR";
}

// Map a scheduler task-state name to the colour of its marker.
inline ::ftxui::Color TaskStateColor(const Palette &pal, const std::string &state)
{
    if (state == "COMPLETED")
        return pal.ok;
    if (TaskStateFailed(state))
        return pal.error;
    if (TaskStateProcessing(state))
        return pal.accent;
    if (state == "INTERRUPTED")
        return pal.interrupted; // orange: the loop stopped underneath it -- not a failure
    if (state == "CANCELLED")
        return pal.text_dim;
    // IDLE / WAITING_DEPS / WAITING_INPUT
    return pal.warn;
}

// Is |s| one of the scheduler's task-state names? Used where a reply carries a state as an
// inline code span: markdown colours such a span by its state instead of by the code-chip
// colour, so `/task list` is scannable without inventing any new markup.
inline bool IsTaskStateName(const std::string &s)
{
    return s == "COMPLETED" || s == "ERROR" || s == "INTERRUPTED" || s == "CANCELLED" ||
           s == "IDLE" || s == "WAITING_DEPS" || s == "WAITING_INPUT" || TaskStateProcessing(s);
}

// The working bar's lit cell and a processing task's sidebar marker are the
// same block, so "working now" reads as one signal.
constexpr const char *kBlockGlyph = "■";

// Period matches the working bar's full sweep in TUIWindow
// (2 * (kRunPositions - 1) * kStepMs = 1800 ms) so the sidebar and footer
// animate at the same rate. The clock is the window's animation time in ms.
constexpr long long kBreathPeriodMs = 1800;

// Breathing curve at |elapsed_ms| in [0, 1]: 1-cos, dim at both ends, brightest
// mid-cycle.
inline float breath_phase(long long elapsed_ms)
{
    long long phase = elapsed_ms % kBreathPeriodMs;
    if (phase < 0)
        phase += kBreathPeriodMs; // a momentarily negative clock must not rewind
    constexpr double kPi = 3.14159265358979323846;
    const double radians = 2.0 * kPi * static_cast<double>(phase) / static_cast<double>(kBreathPeriodMs);
    return 0.5f * (1.0f - static_cast<float>(std::cos(radians)));
}

// The notice chip's surface: a faint accent wash over the pane, so the
// "Copied to clipboard" toast and the standing update notice read as a distinct
// raised field instead of vanishing into the chat (dialog_bg was only ~1.2:1
// from the pane). Derived from the theme accent, so it follows every theme.
// Interpolation is in gamma-2.2 light, where the same fraction lifts a dark pane
// far more than a white one -- hence two fractions for the two palettes.
constexpr float kNoticeSurfaceFadeDark = 0.14f;
constexpr float kNoticeSurfaceFadeLight = 0.34f;

inline ::ftxui::Color notice_surface_bg(const Palette &pal)
{
    const float fade = theme::IsLight() ? kNoticeSurfaceFadeLight : kNoticeSurfaceFadeDark;
    return ::ftxui::Color::Interpolate(fade, pal.pane_bg, pal.accent);
}

// Fraction the accent fades towards the pane surface at the trough; the bright
// end is exactly the theme accent.
constexpr float kBreathDimFade = 0.85f;

inline ::ftxui::Color breath_dim(const Palette &pal)
{
    return ::ftxui::Color::Interpolate(kBreathDimFade, pal.accent, pal.pane_bg);
}

// The accent mid-breath: the dim end and the plain accent, nothing brighter.
// The extremes are returned exactly rather than interpolated into, because
// ftxui's per-channel gamma round-trip lands a unit low at t = 0 and t = 1.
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

// Breathe |base| itself: dim end is |base| faded kBreathDimFade toward the pane, bright end is
// |base| unchanged. Same curve/period as breath_accent, but keyed off any colour -- used by the
// busy session icon so it pulses in its own hue rather than switching to the accent hue.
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

} // namespace style
} // namespace edc
