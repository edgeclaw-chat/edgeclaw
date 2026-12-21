#include "edc_clipboard.hpp"

#include "edc_style.hpp"

#include <cstdio>
#include <memory>
#include <vector>

namespace edc
{

std::string Osc52ClipboardSequence(const std::string &text)
{
    static constexpr char kBase64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    std::string encoded;
    encoded.reserve((text.size() + 2) / 3 * 4);
    for (size_t i = 0; i < text.size(); i += 3)
    {
        const size_t remaining = text.size() - i;
        const unsigned b0 = static_cast<unsigned char>(text[i]);
        const unsigned b1 = remaining > 1 ? static_cast<unsigned char>(text[i + 1]) : 0;
        const unsigned b2 = remaining > 2 ? static_cast<unsigned char>(text[i + 2]) : 0;
        const unsigned triple = (b0 << 16) | (b1 << 8) | b2;

        encoded += kBase64[(triple >> 18) & 0x3f];
        encoded += kBase64[(triple >> 12) & 0x3f];
        encoded += remaining > 1 ? kBase64[(triple >> 6) & 0x3f] : '=';
        encoded += remaining > 2 ? kBase64[triple & 0x3f] : '=';
    }

    return std::string("\x1b]52;c;") + encoded + '\a';
}

void CopyToClipboard(const std::string &text)
{
    const std::string sequence = Osc52ClipboardSequence(text);
    std::fwrite(sequence.data(), 1, sequence.size(), stdout);
    std::fflush(stdout);
}

namespace
{
class ToastFadeNode : public ::ftxui::Node
{
  public:
    ToastFadeNode(::ftxui::Element child, float fade) : Node({std::move(child)}), fade_(fade)
    {
    }

    void SetBox(::ftxui::Box box) override
    {
        Node::SetBox(box);
        children_[0]->SetBox(box);
    }

    void Render(::ftxui::Screen &screen) override
    {
        if (fade_ >= 1.0f)
            return;

        if (fade_ <= 0.0f)
        {
            Node::Render(screen);
            return;
        }

        const int columns = box_.x_max - box_.x_min + 1;
        const int rows = box_.y_max - box_.y_min + 1;
        if (columns <= 0 || rows <= 0)
            return;

        std::vector<::ftxui::Color> backdrop;
        backdrop.reserve(static_cast<size_t>(columns) * static_cast<size_t>(rows));
        for (int y = box_.y_min; y <= box_.y_max; y++)
            for (int x = box_.x_min; x <= box_.x_max; x++)
                backdrop.push_back(screen.CellAt(x, y).background_color);

        Node::Render(screen);

        size_t i = 0;
        for (int y = box_.y_min; y <= box_.y_max; y++)
        {
            for (int x = box_.x_min; x <= box_.x_max; x++)
            {
                ::ftxui::Cell &cell = screen.CellAt(x, y);
                const ::ftxui::Color &behind = backdrop[i++];
                cell.background_color = ::ftxui::Color::Interpolate(fade_, cell.background_color, behind);
                cell.foreground_color = ::ftxui::Color::Interpolate(fade_, cell.foreground_color, behind);
            }
        }
    }

  private:
    float fade_;
};
}

class TranslucentSurfaceNode : public ::ftxui::Node
{
  public:
    TranslucentSurfaceNode(::ftxui::Element child, float alpha) : Node({std::move(child)}), alpha_(alpha)
    {
    }

    void SetBox(::ftxui::Box box) override
    {
        Node::SetBox(box);
        children_[0]->SetBox(box);
    }

    void Render(::ftxui::Screen &screen) override
    {
        if (alpha_ >= 1.0f)
            return;
        if (alpha_ <= 0.0f)
        {
            Node::Render(screen);
            return;
        }

        const int columns = box_.x_max - box_.x_min + 1;
        const int rows = box_.y_max - box_.y_min + 1;
        if (columns <= 0 || rows <= 0)
            return;

        std::vector<::ftxui::Color> backdrop;
        backdrop.reserve(static_cast<size_t>(columns) * static_cast<size_t>(rows));
        for (int y = box_.y_min; y <= box_.y_max; y++)
            for (int x = box_.x_min; x <= box_.x_max; x++)
                backdrop.push_back(screen.CellAt(x, y).background_color);

        Node::Render(screen);

        size_t i = 0;
        for (int y = box_.y_min; y <= box_.y_max; y++)
        {
            for (int x = box_.x_min; x <= box_.x_max; x++)
            {
                ::ftxui::Cell &cell = screen.CellAt(x, y);
                cell.background_color = ::ftxui::Color::Interpolate(alpha_, cell.background_color, backdrop[i++]);
            }
        }
    }

  private:
    float alpha_;
};

::ftxui::Element ChipShell(const std::string &label)
{
    const auto &pal = style::palette();
    auto bar = ::ftxui::separatorHeavy() | ::ftxui::color(pal.user_rule);
    auto text = ::ftxui::text(label) | ::ftxui::bold | ::ftxui::color(pal.text);
    return ::ftxui::hbox({
               std::move(bar),
               ::ftxui::vbox({
                   ::ftxui::text(""),
                   std::move(text),
                   ::ftxui::text(""),
               }),
           }) |
           ::ftxui::bgcolor(style::notice_surface_bg(pal));
}

::ftxui::Element ChipMargin()
{
    return ::ftxui::text("") | ::ftxui::size(::ftxui::WIDTH, ::ftxui::EQUAL, 1);
}

::ftxui::Element ToastChipElement(const std::string &label, float fade, int rows_above)
{
    ::ftxui::Element chip = std::make_shared<ToastFadeNode>(ChipShell(label), fade);
    auto margin = ChipMargin();

    ::ftxui::Elements rows;
    for (int i = 0; i < kChipTopMargin + (rows_above > 0 ? rows_above : 0); i++)
        rows.push_back(::ftxui::text(""));
    rows.push_back(::ftxui::hbox({::ftxui::filler(), std::move(chip), std::move(margin)}));
    rows.push_back(::ftxui::filler());
    return ::ftxui::vbox(std::move(rows));
}

::ftxui::Element TranslucentChipElement(const std::string &label, float alpha)
{
    ::ftxui::Element chip = std::make_shared<TranslucentSurfaceNode>(ChipShell(label), alpha);
    auto margin = ChipMargin();
    return ::ftxui::vbox({
        ::ftxui::text(""),
        ::ftxui::hbox({::ftxui::filler(), std::move(chip), std::move(margin)}),
        ::ftxui::filler(),
    });
}

::ftxui::Element ClipboardToastElement(float fade, int rows_above)
{
    return ToastChipElement(" Copied to clipboard ", fade, rows_above);
}

bool IsSelectionDrag(int press_x, int press_y, int release_x, int release_y)
{
    return press_x != release_x || press_y != release_y;
}

void Toast::Raise(std::chrono::steady_clock::time_point now)
{
    until_ = now + kHold + kFade;
}

bool Toast::Visible(std::chrono::steady_clock::time_point now) const
{
    return now < until_;
}

float Toast::Fade(std::chrono::steady_clock::time_point now) const
{
    if (now >= until_)
        return 1.0f;

    const auto left = until_ - now;
    if (left >= kFade)
        return 0.0f;

    const auto left_ms = std::chrono::duration_cast<std::chrono::milliseconds>(left).count();
    return 1.0f - static_cast<float>(left_ms) / static_cast<float>(kFade.count());
}

}
