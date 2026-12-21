#include "edc_update_dialog.hpp"

#include "edc_style.hpp"

#include "ftxui/component/event.hpp"
#include "ftxui/dom/elements.hpp"

#include <algorithm>
#include <string>

namespace edc::ui
{

namespace
{

constexpr int kDialogWidth = UpdateDialog::kContentWidth;
constexpr int kTextWidth = kDialogWidth - 2;
constexpr int kMaxDetailLines = 10;

enum class Tone
{
    Body,
    Accent,
};

::ftxui::Element Row(const std::string &s, Tone tone = Tone::Body)
{
    const auto &pal = style::palette();
    const ::ftxui::Color c = (tone == Tone::Accent) ? pal.accent : pal.text;
    return ::ftxui::text("  " + s) | ::ftxui::color(c);
}

std::string StripEscapes(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++)
    {
        if (static_cast<unsigned char>(s[i]) != 0x1B)
        {
            out += s[i];
            continue;
        }
        size_t j = i + 1;
        if (j >= s.size())
            break;
        if (s[j] == '[')
        {
            j++;
            while (j < s.size() && !(static_cast<unsigned char>(s[j]) >= 0x40 && static_cast<unsigned char>(s[j]) <= 0x7E))
                j++;
            i = (j < s.size()) ? j : s.size();
            continue;
        }
        if (s[j] == ']')
        {
            j++;
            while (j < s.size() && s[j] != '\x07')
            {
                if (s[j] == 0x1B && j + 1 < s.size() && s[j + 1] == '\\')
                {
                    j++;
                    break;
                }
                j++;
            }
            i = (j < s.size()) ? j : s.size();
            continue;
        }
        i = j;
    }
    return out;
}

void PushRow(::ftxui::Elements &rows, const std::string &raw, Tone tone = Tone::Body)
{
    const std::string s = StripEscapes(raw);
    if (s.empty())
    {
        rows.push_back(::ftxui::text(""));
        return;
    }

    size_t line_start = 0;
    while (line_start <= s.size())
    {
        const size_t nl = s.find('\n', line_start);
        const size_t line_end = (nl == std::string::npos) ? s.size() : nl;
        std::string line = s.substr(line_start, line_end - line_start);

        const size_t first = line.find_first_not_of(" \t");
        line = (first == std::string::npos) ? std::string() : line.substr(first);

        if (line.empty())
        {
            rows.push_back(::ftxui::text(""));
        }
        else
        {
            size_t pos = 0;
            while (pos < line.size())
            {
                size_t take = std::min(static_cast<size_t>(kTextWidth), line.size() - pos);
                if (pos + take < line.size())
                {
                    const size_t sp = line.rfind(' ', pos + take);
                    if (sp != std::string::npos && sp > pos)
                        take = sp - pos;
                    else
                    {
                        const size_t slash = line.rfind('/', pos + take);
                        if (slash != std::string::npos && slash > pos + take / 2)
                            take = slash + 1 - pos;
                    }
                }
                while (take > 1 && pos + take < line.size() &&
                       (static_cast<unsigned char>(line[pos + take]) & 0xC0) == 0x80)
                    take--;

                rows.push_back(Row(line.substr(pos, take), tone));
                pos += take;
                while (pos < line.size() && line[pos] == ' ')
                    pos++;
            }
        }

        if (nl == std::string::npos)
            break;
        line_start = nl + 1;
    }
}

}

UpdateDialog::UpdateDialog(StartFn on_start, HintFn on_hint, CancelFn on_cancel)
    : on_start_(std::move(on_start)), on_hint_(std::move(on_hint)), on_cancel_(std::move(on_cancel))
{
}

void UpdateDialog::Open(const std::string &tag, bool can_upgrade)
{
    open_ = true;
    tag_ = tag;
    detail_.clear();
    button_ = 0;
    state_ = can_upgrade ? State::CONFIRM : State::UNAVAILABLE;
}

void UpdateDialog::Close()
{
    open_ = false;
    state_ = State::CONFIRM;
    detail_.clear();
}

void UpdateDialog::OnResult(bool ok, const std::string &detail)
{
    if (state_ != State::RUNNING)
        return;
    state_ = ok ? State::DONE : State::FAILED;
    detail_ = detail;
    button_ = 0;
}

void UpdateDialog::Begin()
{
    if (state_ != State::CONFIRM)
        return;
    state_ = State::RUNNING;
    detail_.clear();
    if (on_start_)
        on_start_(tag_);
}

bool UpdateDialog::OnEvent(::ftxui::Event event)
{
    if (!open_)
        return false;

    using ::ftxui::Event;

    if (event == Event::Escape)
    {
        if (state_ == State::RUNNING && on_cancel_)
            on_cancel_();
        Close();
        return true;
    }

    switch (state_)
    {
    case State::CONFIRM:
        if (event == Event::ArrowLeft || event == Event::Character('h'))
        {
            button_ = 0;
            return true;
        }
        if (event == Event::ArrowRight || event == Event::Character('l'))
        {
            button_ = 1;
            return true;
        }
        if (event == Event::Tab)
        {
            button_ = 1 - button_;
            return true;
        }
        if (event == Event::Return)
        {
            if (button_ == 0)
                Begin();
            else
                Close();
            return true;
        }
        return false;

    case State::DONE:
    case State::FAILED:
    case State::UNAVAILABLE:
        if (event == Event::Return || event == Event::Character(' '))
        {
            Close();
            return true;
        }
        return false;

    case State::RUNNING:
    default:
        return false;
    }
}

::ftxui::Element UpdateDialog::ButtonsElement() const
{
    using namespace ::ftxui;
    const auto &pal = style::palette();

    auto chip = [&](const char *label, bool active) {
        Element e = text("  " + std::string(label) + "  ");
        return active ? (e | bold | bgcolor(pal.accent) | color(pal.dialog_bg)) : (e | color(pal.text));
    };

    switch (state_)
    {
    case State::CONFIRM:
        return hbox({filler(), chip("Update", button_ == 0), text("   "), chip("Cancel", button_ == 1), filler()});
    case State::DONE:
        return hbox({filler(), chip("Close", true), filler()});
    case State::FAILED:
    case State::UNAVAILABLE:
        return hbox({filler(), chip("Close", true), filler()});
    case State::RUNNING:
    default:
        return hbox({filler(), text("  working…  ") | color(pal.text_dim), filler()});
    }
}

::ftxui::Element UpdateDialog::Draw(const Frame &)
{
    using namespace ::ftxui;
    const auto &pal = style::palette();

    Elements rows;

    switch (state_)
    {
    case State::CONFIRM:
    {
        rows.push_back(hbox({Row("EdgeClaw ", Tone::Accent), text(tag_) | bold | color(pal.accent), filler()}));
        rows.push_back(separator() | color(pal.line_dim) | bgcolor(pal.dialog_bg));
        rows.push_back(Row("A newer release is available. Updating replaces this"));
        rows.push_back(Row("binary with the published one for your platform."));
        rows.push_back(text(""));
        rows.push_back(Row("Your conversations are kept, but the database is"));
        rows.push_back(Row("upgraded on first start -- and an older version will"));
        rows.push_back(Row("refuse it afterwards. This update cannot be undone."));
        break;
    }

    case State::RUNNING:
        rows.push_back(hbox({Row("Updating to ", Tone::Accent), text(tag_) | bold | color(pal.accent)}));
        rows.push_back(separator() | color(pal.line_dim) | bgcolor(pal.dialog_bg));
        rows.push_back(Row("Downloading and installing. This can take a moment."));
        break;

    case State::DONE:
        rows.push_back(hbox({Row("Updated to ", Tone::Accent), text(tag_) | bold | color(pal.accent)}));
        rows.push_back(separator() | color(pal.line_dim) | bgcolor(pal.dialog_bg));
        rows.push_back(Row("The new binary is in place."));
        rows.push_back(text(""));
        rows.push_back(Row("Quit and start EdgeClaw again to use it.") | bold);
        break;

    case State::FAILED:
    {
        rows.push_back(Row("Update failed", Tone::Accent));
        rows.push_back(separator() | color(pal.line_dim) | bgcolor(pal.dialog_bg));
        rows.push_back(Row("The update did not complete; this version is unchanged."));
        if (!detail_.empty())
        {
            rows.push_back(text(""));
            int shown = 0;
            size_t pos = 0;
            while (pos <= detail_.size() && shown < kMaxDetailLines)
            {
                const size_t nl = detail_.find('\n', pos);
                const std::string line =
                    detail_.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
                if (!line.empty())
                {
                    PushRow(rows, line);
                    shown++;
                }
                if (nl == std::string::npos)
                    break;
                pos = nl + 1;
            }
        }
        if (on_hint_)
        {
            rows.push_back(text(""));
            rows.push_back(Row("To update by hand:"));
            PushRow(rows, on_hint_());
        }
        break;
    }

    case State::UNAVAILABLE:
    default:
    {
        rows.push_back(hbox({Row("Update ", Tone::Accent), text(tag_) | bold | color(pal.accent), filler()}));
        rows.push_back(separator() | color(pal.line_dim) | bgcolor(pal.dialog_bg));
        rows.push_back(Row("This copy was not installed by the EdgeClaw installer,"));
        rows.push_back(Row("so it cannot update itself."));
        if (on_hint_)
        {
            rows.push_back(text(""));
            rows.push_back(Row("To update by hand:"));
            PushRow(rows, on_hint_());
        }
        break;
    }
    }

    rows.push_back(text(""));
    rows.push_back(separator() | color(pal.line_dim) | bgcolor(pal.dialog_bg));
    rows.push_back(ButtonsElement());

    return vbox(std::move(rows)) | size(WIDTH, EQUAL, kDialogWidth) | borderStyled(BorderStyle::EMPTY) |
           bgcolor(pal.dialog_bg);
}

}
