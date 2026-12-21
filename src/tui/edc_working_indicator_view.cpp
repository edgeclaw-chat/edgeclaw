#include "edc_working_indicator_view.hpp"

#include "edc_style.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <utility>

namespace edc::ui
{

namespace
{

constexpr int kBarCells = 10;
constexpr int kBarLit = 5;
constexpr long long kStepMs = 60;
constexpr int kRunFirst = -kBarLit;
constexpr int kRunLast = kBarCells;
constexpr int kRunPositions = kRunLast - kRunFirst + 1;
constexpr int kRunStart = 0;

struct BarState
{
    float pos;
    bool forward;
};

BarState BarAt(long long elapsed_ms)
{
    const float step = static_cast<float>(elapsed_ms < 0 ? 0 : elapsed_ms) / static_cast<float>(kStepMs);
    const float cycle = static_cast<float>(2 * (kRunPositions - 1));
    const float phase = std::fmod(static_cast<float>(kRunStart - kRunFirst) + step, cycle);
    if (phase < static_cast<float>(kRunPositions))
        return {static_cast<float>(kRunFirst) + phase, true};
    return {static_cast<float>(kRunFirst) + (cycle - phase), false};
}

::ftxui::Color UnlitColor(const style::Palette &pal)
{
    return pal.text_dim;
}

::ftxui::Element LitBlock(int tier, const style::Palette &pal)
{
    if (tier <= 2)
    {
        auto e = ::ftxui::text(style::kBlockGlyph) | ::ftxui::color(pal.accent);
        if (tier == 0)
            e = e | ::ftxui::bold;
        else if (tier == 2)
            e = e | ::ftxui::dim;
        return e;
    }
    auto e = ::ftxui::text(style::kBlockGlyph) | ::ftxui::color(pal.text_dim);
    if (tier >= 4)
        e = e | ::ftxui::dim;
    return e;
}

::ftxui::Element PartialLitBlock(int tier, float cover, const style::Palette &pal)
{
    const ::ftxui::Color lit = (tier <= 2) ? pal.accent : pal.text_dim;
    auto e = ::ftxui::text(style::kBlockGlyph) |
             ::ftxui::color(::ftxui::Color::Interpolate(cover, UnlitColor(pal), lit));
    if (tier == 0)
        e = e | ::ftxui::bold;
    else if (tier == 2 || tier == 4)
        e = e | ::ftxui::dim;
    return e;
}

::ftxui::Element OffBlock(const style::Palette &pal)
{
    return ::ftxui::text("⬝") | ::ftxui::color(pal.text_dim) | ::ftxui::dim;
}

}

::ftxui::Element WorkingIndicatorView::ElementAt(long long elapsed_ms)
{
    const auto &pal = style::palette();

    const BarState bar = BarAt(elapsed_ms);
    const float run_begin = bar.pos;
    const float run_end = bar.pos + static_cast<float>(kBarLit);

    ::ftxui::Elements row;
    row.reserve(static_cast<size_t>(kBarCells));
    for (int i = 0; i < kBarCells; i++)
    {
        const float cover = std::min(static_cast<float>(i + 1), run_end) - std::max(static_cast<float>(i), run_begin);
        if (cover <= 0.0f)
        {
            row.push_back(OffBlock(pal));
            continue;
        }

        const float into_run = static_cast<float>(i) - bar.pos;
        float depth = bar.forward ? (static_cast<float>(kBarLit - 1) - into_run) : into_run;
        depth = std::min(std::max(depth, 0.0f), static_cast<float>(kBarLit - 1));
        const int tier = static_cast<int>(std::lround(depth));

        if (cover >= 1.0f)
            row.push_back(LitBlock(tier, pal));
        else
            row.push_back(PartialLitBlock(tier, cover, pal));
    }
    return ::ftxui::hbox(std::move(row));
}

WorkingIndicatorView::WorkingIndicatorView(std::shared_ptr<const port::IClock> clock)
    : clock_(clock ? std::move(clock) : port::SystemClock::Shared())
{
}

void WorkingIndicatorView::Restart()
{
    started_ = clock_->now();
    running_ = true;
}

void WorkingIndicatorView::Stop()
{
    running_ = false;
}

long long WorkingIndicatorView::ElapsedMs() const
{
    if (!running_)
        return 0;
    const auto delta = clock_->now() - started_;
    return std::chrono::duration_cast<std::chrono::milliseconds>(delta).count();
}

::ftxui::Element WorkingIndicatorView::Draw(const Frame &)
{
    const long long ms = ElapsedMs();
    const auto &pal = style::palette();

    ::ftxui::Elements row = {
        ElementAt(ms),
        ::ftxui::text("  " + ElapsedLabel(ms)) | ::ftxui::color(pal.text_dim),
    };
    const std::string stop_note = hint_.empty() ? "Esc to stop" : hint_;
    row.push_back(::ftxui::text("  ·  " + stop_note) | ::ftxui::color(pal.text_dim));
    row.push_back(::ftxui::filler());
    if (right_)
        row.push_back(right_());
    return ::ftxui::hbox(std::move(row));
}

void WorkingIndicatorView::SetHint(std::string hint)
{
    hint_ = std::move(hint);
}

void WorkingIndicatorView::SetRight(std::function<::ftxui::Element()> right)
{
    right_ = std::move(right);
}

std::string WorkingIndicatorView::ElapsedLabel(long long elapsed_ms)
{
    if (elapsed_ms < 0)
        elapsed_ms = 0;
    const long long total_s = elapsed_ms / 1000;
    const long long h = total_s / 3600;
    const long long m = (total_s % 3600) / 60;
    const long long s = total_s % 60;

    char buf[32];
    if (h > 0)
        std::snprintf(buf, sizeof(buf), "%lldh%02lldm", h, m);
    else if (m > 0)
        std::snprintf(buf, sizeof(buf), "%lldm%02llds", m, s);
    else
        std::snprintf(buf, sizeof(buf), "%llds", s);
    return std::string(buf);
}

}

namespace edc
{
::ftxui::Element WorkingIndicatorElement(long long elapsed_ms)
{
    return ui::WorkingIndicatorView::ElementAt(elapsed_ms);
}
}
