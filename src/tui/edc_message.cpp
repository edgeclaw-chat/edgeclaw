#include "edc_message.hpp"
#include "edc_api.h"
#include "edc_style.hpp"
#include "edc_text_util.hpp"
#include "edc_token_style.hpp"
#include "ftxui/component/event.hpp"
#include "ftxui/component/mouse.hpp"
#include "ftxui/dom/elements.hpp"
#include "markdown.hpp"

#include <algorithm>

namespace edc
{

namespace
{
constexpr int kUserRuleChrome = 3;

::ftxui::Element WrappedText(const std::string &text, int cols)
{
    if (cols <= 0)
        return ::ftxui::paragraph(text);

    ::ftxui::Elements rows;
    const std::vector<std::string> lines = VisualWrapLines(text, cols);
    rows.reserve(lines.size());
    for (const std::string &line : lines)
        rows.push_back(::ftxui::text(line));

    if (rows.size() == 1)
        return std::move(rows.front());
    return ::ftxui::vbox(std::move(rows));
}
::ftxui::Element WrappedTokenText(const std::string &text, int cols)
{
    if (cols <= 0)
        return ::ftxui::paragraph(text);

    ::ftxui::Elements rows;
    const std::vector<std::string> lines = VisualWrapLines(text, cols);
    rows.reserve(lines.size());
    for (const std::string &line : lines)
    {
        const std::vector<TokenSpan> spans = ScanTokens(line, /*end_closes=*/true);
        if (spans.empty())
        {
            rows.push_back(::ftxui::text(line));
            continue;
        }
        ::ftxui::Elements parts;
        size_t at = 0;
        for (const TokenSpan &span : spans)
        {
            if (span.begin > at)
                parts.push_back(::ftxui::text(line.substr(at, span.begin - at)));
            const std::string token_text = line.substr(span.begin, span.len);
            if (MentionIsMarked(span, token_text))
                parts.push_back(StyleToken(::ftxui::text(token_text), span.paste));
            else
                parts.push_back(::ftxui::text(token_text));
            at = span.begin + span.len;
        }
        if (at < line.size())
            parts.push_back(::ftxui::text(line.substr(at)));
        rows.push_back(::ftxui::hbox(std::move(parts)));
    }

    if (rows.size() == 1)
        return std::move(rows.front());
    return ::ftxui::vbox(std::move(rows));
}
}

Message::Message(const std::string_view content, time_t ts, const std::string_view task_id)
    : content_(content), ts_(ts), task_id_(task_id)
{
}

void Message::SetRenderWidth(int cols)
{
    if (cols == render_width_)
        return;
    render_width_ = cols;
    OnWidthChanged();
}

void Message::OnWidthChanged()
{
    body_ = nullptr;
}

bool Message::OnEvent(ftxui::Event)
{
    return false;
}

::ftxui::Element Message::OnRender()
{
    if (!body_)
    {
        const auto &pal = style::palette();
        body_ = RenderMarkdown(content_, BodyWidth());
        body_ = body_ | ::ftxui::borderStyled(::ftxui::BorderStyle::EMPTY) | ::ftxui::bgcolor(pal.pane_bg) |
                ::ftxui::color(pal.text);
    }

    return body_;
}

ThoughtMessage::ThoughtMessage(const std::string_view content, time_t ts, const std::string_view task_id)
    : Message(content, ts, task_id)
{
}

bool ThoughtMessage::OnEvent(ftxui::Event event)
{
    if (event.is_mouse())
    {
        if (event.mouse().button == ::ftxui::Mouse::Left && event.mouse().motion == ::ftxui::Mouse::Pressed &&
            HitBox().Contain(event.mouse().x, event.mouse().y))
        {
            thought_expanded_ = !thought_expanded_;
            body_ = nullptr;
            return true;
        }
        return false;
    }

    if (event == ftxui::Event::Return)
    {
        thought_expanded_ = !thought_expanded_;
        body_ = nullptr;
        return true;
    }
    return false;
}

::ftxui::Element ThoughtMessage::OnRender()
{
    if (body_)
        return body_;

    auto arrow = thought_expanded_ ? "-" : "+";
    const auto &pal = style::palette();
    auto applied_color = thought_expanded_ ? pal.thought_open : pal.thought_closed;
    std::string label_text = " " + std::string(arrow) + " Thought";
    auto label = ::ftxui::text(label_text) | ::ftxui::color(applied_color) | ::ftxui::bold | ::ftxui::reflect(HitBox());

    if (!thought_expanded_)
    {
        body_ = std::move(label);
        return body_;
    }

    auto body = WrappedText(content_, BodyWidth()) | ::ftxui::color(pal.text_dim) |
                ::ftxui::borderStyled(::ftxui::BorderStyle::EMPTY);

    body_ = ::ftxui::vbox({std::move(label), std::move(body)});
    return body_;
}

UserMessage::UserMessage(const std::string_view content, time_t ts, const std::string_view task_id)
    : Message(content, ts, task_id)
{
}

::ftxui::Element UserMessage::OnRender()
{
    if (body_)
        return body_;

    const auto &pal = style::palette();
    auto body = WrappedTokenText(content_, BodyWidth(kUserRuleChrome));
    auto header = ::ftxui::separatorHeavy() | ::ftxui::color(pal.user_rule);

    body_ = ::ftxui::hbox({header, body | ::ftxui::borderStyled(::ftxui::BorderStyle::EMPTY)}) |
            ::ftxui::bgcolor(pal.pane_bg) | ::ftxui::color(pal.text);
    return body_;
}

bool UserMessage::OnEvent(ftxui::Event)
{
    return false;
}

namespace
{
size_t CountLines(const std::string &text)
{
    if (text.empty())
        return 0;
    size_t count = 1;
    for (char c : text)
        if (c == '\n')
            count++;
    if (!text.empty() && text.back() == '\n')
        count--;
    return count;
}

std::string FirstLines(const std::string &text, size_t max_lines)
{
    size_t end = std::string::npos;
    size_t newlines_seen = 0;
    for (size_t i = 0; i < text.size(); i++)
    {
        if (text[i] == '\n')
        {
            newlines_seen++;
            if (newlines_seen == max_lines)
            {
                end = i;
                break;
            }
        }
    }
    if (end == std::string::npos)
        return text;
    return text.substr(0, end);
}
}

ToolMessage::ToolMessage(const std::string_view header, const std::string_view content, time_t ts, bool markdown,
                         const std::string_view task_id, const std::string_view highlight_lang)
    : Message(content, ts, task_id), header_(header), highlight_lang_(highlight_lang), markdown_(markdown),
      line_count_(CountLines(content_))
{
}

void ToolMessage::OnWidthChanged()
{
    Message::OnWidthChanged();
    md_body_ = nullptr;
}

bool ToolMessage::OnEvent(::ftxui::Event event)
{
    if (event.is_mouse())
    {
        if (event.mouse().button == ::ftxui::Mouse::Left && event.mouse().motion == ::ftxui::Mouse::Pressed &&
            HitBox().Contain(event.mouse().x, event.mouse().y))
        {
            expanded_ = !expanded_;
            body_ = nullptr;
            return true;
        }
        return false;
    }

    if (event == ftxui::Event::Return)
    {
        expanded_ = !expanded_;
        body_ = nullptr;
        return true;
    }
    return false;
}

::ftxui::Element ToolMessage::OnRender()
{
    if (body_)
        return body_;

    const auto &pal = style::palette();

    const bool truncated = !expanded_ && line_count_ > kPreviewLines;
    const bool toggleable = expanded_ || line_count_ > kPreviewLines;

    ::ftxui::Elements children;
    if (!header_.empty())
    {
        children.push_back(::ftxui::paragraph(header_) | ::ftxui::color(pal.text_dim));
        children.push_back(::ftxui::separatorEmpty());
    }

    ::ftxui::Element body;
    if (markdown_ && !truncated)
    {
        if (!md_body_)
        {
            md_body_ = RenderMarkdown(content_, BodyWidth());
        }
        body = md_body_;
    }
    else if (!truncated)
    {
        body = !highlight_lang_.empty()
                   ? HighlightedCode(content_, highlight_lang_.c_str()) | ::ftxui::flex
                   : WrappedText(content_, BodyWidth());
    }
    else
    {
        if (!preview_ready_)
        {
            preview_ = FirstLines(content_, kPreviewLines);
            if (!preview_.empty())
                preview_ += "\n";
            preview_ready_ = true;
        }
        if (!highlight_lang_.empty())
        {
            std::string code = preview_;
            if (!code.empty() && code.back() == '\n')
                code.pop_back();
            body = ::ftxui::vbox({HighlightedCode(code, highlight_lang_.c_str()),
                                  ::ftxui::text("...") | ::ftxui::color(pal.text)});
        }
        else
        {
            body = WrappedText(preview_ + "...", BodyWidth());
        }
    }

    children.push_back(body);
    if (toggleable)
    {
        const char *label = expanded_ ? " - Collapse " : " + Click to expand ";
        auto toggle = ::ftxui::text(label) | ::ftxui::bold |
                      ::ftxui::bgcolor(pal.dialog_bg) | ::ftxui::color(pal.accent) |
                      ::ftxui::reflect(HitBox());
        auto footer = ::ftxui::hbox({std::move(toggle)});
        children.push_back(std::move(footer));
    }

    body_ = ::ftxui::vbox(children) | ::ftxui::borderStyled(::ftxui::BorderStyle::EMPTY) |
            ::ftxui::bgcolor(pal.pane_bg) | ::ftxui::color(pal.text);
    return body_;
}

std::shared_ptr<Message> MakeChatBubble(const std::string &kind, const std::string &header,
                                        const std::string &content, const std::string &task_id, int render_pref,
                                        time_t ts, const std::string &highlight_lang)
{
    if (kind == "user")
        return std::make_shared<UserMessage>(content, ts, task_id);

    if (kind == "tool")
    {
        if (render_pref == EDC_APP_RENDER_MARKDOWN)
        {
            if (!header.empty())
                return std::make_shared<ToolMessage>(header, content, ts, /*markdown=*/true, task_id);
            return std::make_shared<Message>(content, ts, task_id);
        }
        return std::make_shared<ToolMessage>(header, content, ts, /*markdown=*/false, task_id, highlight_lang);
    }

    if (kind == "thought")
        return std::make_shared<ThoughtMessage>(content, ts, task_id);

    return std::make_shared<Message>(content, ts, task_id);
}

}
