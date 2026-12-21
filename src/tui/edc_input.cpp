#include "edc_input.hpp"

#include "edc_icons.hpp"
#include "edc_style.hpp"
#include "edc_token_style.hpp"
#include "edc_text_util.hpp"
#include <algorithm>
#include <cstring>
#include <ftxui/component/component_base.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/component/mouse.hpp>
#include <ftxui/dom/elements.hpp>
#include <string>
#include <utility>
#include <vector>

namespace edc
{
namespace
{
constexpr size_t kMaxHistory = 500;

int GlyphLenAt(const std::string &s, int at, int limit)
{
    if (at >= limit)
        return 0;
    size_t len = Utf8SeqLen(static_cast<unsigned char>(s[at]));
    if (at + static_cast<int>(len) > limit)
        len = static_cast<size_t>(limit - at);
    return len > 0 ? static_cast<int>(len) : 1;
}

int SnapToBoundary(const std::string &s, int at)
{
    if (at <= 0)
        return 0;
    if (at > static_cast<int>(s.size()))
        at = static_cast<int>(s.size());
    while (at > 0 && at < static_cast<int>(s.size()) && (static_cast<unsigned char>(s[at]) & 0xC0) == 0x80)
        at--;
    return at;
}

int PrevGlyph(const std::string &s, int pos)
{
    if (pos <= 0)
        return 0;
    int p = pos - 1;
    while (p > 0 && (static_cast<unsigned char>(s[p]) & 0xC0) == 0x80)
        --p;
    return p;
}
}

EdcInput::EdcInput(std::string *content, std::string placeholder, int max_visible_rows)
    : content_(content), placeholder_(std::move(placeholder)), max_visible_rows_(std::max(1, max_visible_rows))
{
    box_.x_min = 0;
    box_.x_max = -1;
    box_.y_min = 0;
    box_.y_max = -1;
}

EdcInput::~EdcInput()
{
    edc_payload_free(blocks_);
    edc_payload_free(draft_payload_);
}

void EdcInput::InvalidateExpansion()
{
    ++expanded_epoch_;
}

const std::string &EdcInput::ExpandedDraft() const
{
    if (expanded_at_ == expanded_epoch_)
        return expanded_cache_;
    if (edc_payload_empty(blocks_))
    {
        expanded_cache_ = *content_;
    }
    else
    {
        char *expanded = edc_payload_expand(content_->c_str(), blocks_);
        expanded_cache_.assign(expanded ? expanded : "", expanded ? strlen(expanded) : 0);
        edc_payload_string_free(expanded);
    }
    expanded_at_ = expanded_epoch_;
    return expanded_cache_;
}

void EdcInput::InsertPasteBlock(const std::string &label, const std::string &text)
{
    if (label.empty())
        return;
    StopBrowsing();
    if (!blocks_)
        blocks_ = edc_payload_new();
    edc_payload_set(blocks_, label.c_str(), text.c_str());

    const std::string inserted = label + " ";
    content_->insert(static_cast<size_t>(cursor_), inserted);
    cursor_ += static_cast<int>(inserted.size());
    desired_col_ = -1;
    InvalidateExpansion();
}

void EdcInput::ClearPasteBlocks()
{
    edc_payload_free(blocks_);
    blocks_ = nullptr;
    InvalidateExpansion();
}

bool EdcInput::HasBlock(const std::string &label) const
{
    return edc_payload_get(blocks_, label.c_str()) != NULL;
}

void EdcInput::RestoreBlocks(const struct edc_payload *blocks)
{
    if (edc_payload_empty(blocks))
        return;
    if (!blocks_)
        blocks_ = edc_payload_new();
    for (int i = 0; i < blocks->n; ++i)
        edc_payload_set(blocks_, blocks->items[i].key, blocks->items[i].text);
    InvalidateExpansion();
}

const struct edc_payload *EdcInput::DraftPayload() const
{
    if (draft_at_ == expanded_epoch_)
        return draft_payload_;

    edc_payload_free(draft_payload_);
    draft_payload_ = nullptr;
    if (!edc_payload_empty(blocks_))
    {
        for (int i = 0; i < blocks_->n; ++i)
        {
            if (content_->find(blocks_->items[i].key) == std::string::npos)
                continue;
            if (!draft_payload_)
                draft_payload_ = edc_payload_new();
            edc_payload_set(draft_payload_, blocks_->items[i].key, blocks_->items[i].text);
        }
    }
    draft_at_ = expanded_epoch_;
    return draft_payload_;
}

bool EdcInput::HasUnresolvedBlocks() const
{
    for (const Token &token : Tokens())
    {
        if (!token.paste)
            continue;
        const std::string key =
            content_->substr(static_cast<size_t>(token.begin), static_cast<size_t>(token.end - token.begin));
        if (!edc_payload_get(blocks_, key.c_str()))
            return true;
    }
    return false;
}

void EdcInput::RemoveHistoryEntry(const std::string &entry)
{
    for (size_t i = 0; i < history_.size(); ++i)
    {
        if (history_[i] != entry)
            continue;
        history_.erase(history_.begin() + static_cast<long>(i));
        if (browsing_)
        {
            if (history_pos_ > i)
                --history_pos_;
            else if (history_pos_ == i)
                history_pos_ = std::min(history_.size(), i);
        }
        return;
    }
}

const std::vector<EdcInput::Token> &EdcInput::Tokens() const
{
    if (tokens_at_ == expanded_epoch_)
        return tokens_cache_;

    tokens_cache_.clear();
    for (const TokenSpan &span : ScanTokens(*content_, /*end_closes=*/false))
    {
        const int begin = static_cast<int>(span.begin);
        const int end = static_cast<int>(span.begin + span.len);
        const bool accepted = !span.paste && IsAcceptedMentionAt(begin, end);
        if (!span.paste && !span.closed && !accepted)
            continue;
        const std::string text = content_->substr(span.begin, span.len);
        tokens_cache_.push_back({begin, end, span.paste, MentionIsMarked(span, text)});
    }
    tokens_at_ = expanded_epoch_;
    return tokens_cache_;
}

const EdcInput::Token *EdcInput::TokenStartingAt(int at) const
{
    for (const Token &token : Tokens())
        if (token.begin == at)
            return &token;
    return nullptr;
}

const EdcInput::Token *EdcInput::TokenEndingAt(int at) const
{
    for (const Token &token : Tokens())
        if (token.end == at)
            return &token;
    return nullptr;
}

std::string InputModeLabel(edc_input_mode mode)
{
    switch (mode)
    {
    case EDC_INPUT_COMMAND:
        return "command";
    case EDC_INPUT_LOCALSHELL:
        return "local shell";
    case EDC_INPUT_SHELL:
        return "shell";
    case EDC_INPUT_REJECTED:
        return "syntax error";
    case EDC_INPUT_TEXT:
    default:
        return "message";
    }
}

std::string InputModeIcon(edc_input_mode mode)
{
    switch (mode)
    {
    case EDC_INPUT_COMMAND:
        return icons::Icon(icons::Id::ModeCommand);
    case EDC_INPUT_LOCALSHELL:
        return icons::Icon(icons::Id::ModeLocalShell);
    case EDC_INPUT_SHELL:
        return icons::Icon(icons::Id::ModeShell);
    case EDC_INPUT_REJECTED:
        return icons::Icon(icons::Id::ModeRejected);
    case EDC_INPUT_TEXT:
    default:
        return icons::Icon(icons::Id::ModeText);
    }
}

void EdcInput::Reset()
{
    cursor_ = 0;
    scroll_ = 0;
    desired_col_ = -1;
    hovered_ = false;
    accepted_mention_text_.clear();
    accepted_mention_begin_ = accepted_mention_end_ = -1;
    StopBrowsing();
    InvalidateExpansion();
}

void EdcInput::ReplaceAll(const std::string &text)
{
    *content_ = text;
    cursor_ = static_cast<int>(content_->size());
    scroll_ = 0;
    desired_col_ = -1;
    accepted_mention_text_.clear();
    accepted_mention_begin_ = accepted_mention_end_ = -1;
    StopBrowsing();
    InvalidateExpansion();
}

void EdcInput::SetCursor(int offset)
{
    cursor_ = SnapToBoundary(*content_, offset);
    desired_col_ = -1;
}

void EdcInput::ReplaceRange(int begin, int end, const std::string &text)
{
    if (begin > end)
    {
        const int t = begin;
        begin = end;
        end = t;
    }
    begin = SnapToBoundary(*content_, begin);
    end = SnapToBoundary(*content_, end);

    content_->replace(static_cast<size_t>(begin), static_cast<size_t>(end - begin), text);
    cursor_ = begin + static_cast<int>(text.size());
    desired_col_ = -1;
    StopBrowsing();
    InvalidateExpansion();
}

void EdcInput::SetCompletingMention(int begin, int end)
{
    completing_begin_ = begin;
    completing_end_ = end;
}

void EdcInput::MarkMentionAccepted(int begin, int end)
{
    if (begin < 0 || end < begin || end > static_cast<int>(content_->size()))
    {
        accepted_mention_text_.clear();
        accepted_mention_begin_ = accepted_mention_end_ = -1;
        return;
    }
    accepted_mention_begin_ = begin;
    accepted_mention_end_ = end;
    accepted_mention_text_ = content_->substr(static_cast<size_t>(begin), static_cast<size_t>(end - begin));
}

bool EdcInput::IsAcceptedMentionAt(int begin, int cursor) const
{
    if (begin < 0 || cursor < begin || accepted_mention_begin_ != begin)
        return false;
    return accepted_mention_text_.size() == static_cast<size_t>(cursor - begin) &&
           content_->compare(static_cast<size_t>(begin), static_cast<size_t>(cursor - begin),
                             accepted_mention_text_) == 0;
}

void EdcInput::UpdateCompletionRange(int begin, int cursor)
{
    for (const Token &token : Tokens())
    {
        if (!token.paste && token.begin == begin && token.end == cursor)
        {
            completing_begin_ = completing_end_ = -1;
            return;
        }
    }
    if (IsAcceptedMentionAt(begin, cursor))
    {
        completing_begin_ = completing_end_ = -1;
        return;
    }
    completing_begin_ = begin;
    completing_end_ = cursor;
}

bool EdcInput::IsCompleting(const Token &token) const
{
    return completing_begin_ >= 0 && token.begin >= completing_begin_ && token.end <= completing_end_;
}

void EdcInput::AddHistory(const std::string &entry)
{
    StopBrowsing();
    if (entry.empty())
        return;
    if (!history_.empty() && history_.back() == entry)
        return;
    history_.push_back(entry);
    if (history_.size() > kMaxHistory)
        history_.erase(history_.begin());
}

void EdcInput::ClearHistory()
{
    StopBrowsing();
    history_.clear();
}

void EdcInput::StopBrowsing()
{
    browsing_ = false;
    history_pos_ = history_.size();
    draft_.clear();
    prefix_.clear();
    draft_cursor_ = 0;
}

bool EdcInput::MatchesPrefix(size_t index) const
{
    return history_[index].compare(0, prefix_.size(), prefix_) == 0;
}

int EdcInput::WrapColumns() const
{
    if (box_.x_min <= box_.x_max)
    {
        const int w = box_.x_max - box_.x_min + 1;
        return std::max(1, w - 1);
    }
    return 40;
}

EdcInput::Layout EdcInput::MakeLayout(const std::string &content, int cols)
{
    Layout layout;
    const int n = static_cast<int>(content.size());
    int line_begin = 0;
    for (int i = 0; i <= n; ++i)
    {
        if (i < n && content[i] != '\n')
            continue;
        Logical log;
        log.begin = line_begin;
        log.end = i;
        log.first_row = static_cast<int>(layout.rows.size());
        if (log.begin == log.end)
        {
            layout.rows.push_back({log.begin, log.begin});
            log.row_count = 1;
        }
        else
        {
            const std::string seg = content.substr(log.begin, log.end - log.begin);
            const std::vector<std::pair<int, int>> spans = VisualWrapRows(seg, cols);
            for (const auto &sp : spans)
                layout.rows.push_back({log.begin + sp.first, log.begin + sp.second});
            log.row_count = static_cast<int>(layout.rows.size()) - log.first_row;
            if (log.row_count == 0)
            {
                layout.rows.push_back({log.begin, log.begin});
                log.row_count = 1;
            }
        }
        layout.lines.push_back(log);
        line_begin = i + 1;
    }
    return layout;
}

int EdcInput::FindCaretRow(const Layout &layout, int offset, int *lo)
{
    *lo = offset;
    if (layout.rows.empty())
        return -1;

    for (size_t i = 0; i < layout.rows.size(); ++i)
    {
        const Row &r = layout.rows[i];
        if (offset >= r.begin && offset <= r.end)
            return static_cast<int>(i);
    }

    for (size_t i = 0; i < layout.rows.size(); ++i)
    {
        if (offset < layout.rows[i].begin)
        {
            if (i == 0)
            {
                *lo = layout.rows[0].begin;
                return 0;
            }
            *lo = layout.rows[i - 1].end;
            return static_cast<int>(i - 1);
        }
    }
    *lo = layout.rows.back().end;
    return static_cast<int>(layout.rows.size()) - 1;
}

int EdcInput::ColumnAt(const std::string &content, const Layout &layout, int row, int offset)
{
    if (row < 0 || row >= static_cast<int>(layout.rows.size()))
        return 0;
    const Row &r = layout.rows[row];
    offset = std::max(r.begin, std::min(offset, r.end));
    return StringWidth(content.substr(r.begin, offset - r.begin));
}

int EdcInput::OffsetAtColumn(const std::string &content, const Layout &layout, int row, int column)
{
    if (row < 0 || row >= static_cast<int>(layout.rows.size()))
        return row < 0 ? 0 : static_cast<int>(content.size());
    const Row &r = layout.rows[row];
    if (column <= 0)
        return r.begin;
    int width = 0;
    int off = r.begin;
    while (off < r.end)
    {
        const int len = GlyphLenAt(content, off, r.end);
        if (len == 0)
            break;
        const int w = StringWidth(content.substr(off, len));
        if (width + w > column)
            break;
        width += w;
        off += len;
    }
    return off;
}

int EdcInput::CaretColumn()
{
    const Layout layout = MakeLayout(*content_, WrapColumns());
    if (layout.rows.empty())
        return 0;
    int lo = cursor_;
    const int row = FindCaretRow(layout, cursor_, &lo);
    return ColumnAt(*content_, layout, row, lo);
}

::ftxui::Element EdcInput::RowElement(const Row &row, int caret_at, bool is_focused,
                                      const ::ftxui::Decorator &caret) const
{
    struct Run
    {
        bool token;
        bool paste;
        int begin;
        int end;
    };
    std::vector<Run> runs;
    int p = row.begin;
    while (p < row.end)
    {
        int block_end = 0;
        bool is_paste = false;
        const Token *token = TokenStartingAt(p);
        if (token)
        {
            block_end = token->end;
            is_paste = token->paste;
        }
        if (block_end > p && block_end <= row.end)
        {
            const bool marked = !token || token->paste || token->marked;
            runs.push_back({marked, is_paste, p, block_end});
            p = block_end;
            continue;
        }
        const int len = GlyphLenAt(*content_, p, row.end);
        if (len <= 0)
            break;
        if (!runs.empty() && !runs.back().token)
            runs.back().end = p + len;
        else
            runs.push_back({false, false, p, p + len});
        p += len;
    }
    if (runs.empty())
        runs.push_back({false, false, row.begin, row.end});

    ::ftxui::Elements parts;
    const int caret_pos = (caret_at < 0) ? -1 : std::max(row.begin, std::min(caret_at, row.end));

    auto push_text = [&](int a, int b, bool token, bool paste) {
        if (b <= a)
            return;
        ::ftxui::Element e =
            ::ftxui::text(content_->substr(static_cast<size_t>(a), static_cast<size_t>(b - a)));
        if (token)
            e = StyleToken(e, paste);
        else
            e = e | ::ftxui::color(style::palette().text);
        parts.push_back(e);
    };

    for (const Run &run : runs)
    {
        if (caret_pos < 0 || caret_pos < run.begin || caret_pos > run.end)
        {
            push_text(run.begin, run.end, run.token, run.paste);
            continue;
        }
        if (caret_pos == run.end)
        {
            push_text(run.begin, run.end, run.token, run.paste);
            parts.push_back(::ftxui::text(is_focused ? " " : "") | caret);
            continue;
        }
        const int len = GlyphLenAt(*content_, caret_pos, run.end);
        push_text(run.begin, caret_pos, run.token, run.paste);
        parts.push_back(
            ::ftxui::text(content_->substr(static_cast<size_t>(caret_pos), static_cast<size_t>(len))) | caret);
        push_text(caret_pos + len, run.end, run.token, run.paste);
    }
    return ::ftxui::hbox(std::move(parts));
}

::ftxui::Element EdcInput::OnRender()
{
    const bool is_focused = Focused();
    const ::ftxui::Decorator caret = (!is_focused && !hovered_)
                                         ? ::ftxui::Decorator(::ftxui::focus)
                                         : ::ftxui::Decorator(::ftxui::focusCursorBlockBlinking);

    if (content_->empty())
    {
        ::ftxui::Element e = ::ftxui::text(placeholder_) | ::ftxui::dim;
        if (is_focused || hovered_)
            e = e | caret;
        return e | ::ftxui::xflex | ::ftxui::reflect(box_);
    }

    const int cols = WrapColumns();
    const Layout layout = MakeLayout(*content_, cols);
    if (layout.rows.empty())
        return ::ftxui::text(placeholder_) | ::ftxui::dim | ::ftxui::xflex | ::ftxui::reflect(box_);

    const int total = static_cast<int>(layout.rows.size());
    int caret_lo = cursor_;
    const int caret_row = FindCaretRow(layout, cursor_, &caret_lo);

    if (total <= max_visible_rows_)
    {
        scroll_ = 0;
    }
    else if (caret_row < scroll_)
    {
        scroll_ = caret_row;
    }
    else if (caret_row >= scroll_ + max_visible_rows_)
    {
        scroll_ = caret_row - max_visible_rows_ + 1;
    }
    scroll_ = std::max(0, std::min(scroll_, total - max_visible_rows_));

    const int visible = std::min(max_visible_rows_, total - scroll_);
    ::ftxui::Elements elements;
    elements.reserve(static_cast<size_t>(visible));
    for (int i = 0; i < visible; ++i)
    {
        const int row_index = scroll_ + i;
        const Row &r = layout.rows[row_index];
        const int caret_at = (row_index == caret_row) ? caret_lo : -1;
        elements.push_back(RowElement(r, caret_at, is_focused, caret));
    }

    return ::ftxui::vbox(std::move(elements)) | ::ftxui::xflex | ::ftxui::reflect(box_);
}

bool EdcInput::OnEvent(::ftxui::Event event)
{
    cursor_ = std::max(0, std::min(cursor_, static_cast<int>(content_->size())));

    if (event.is_character())
        return HandleCharacter(event.character());
    if (event == ::ftxui::Event::Return)
    {
        return false;
    }
    if (event.is_mouse())
        return HandleMouse(event);
    if (event == ::ftxui::Event::Backspace)
        return HandleBackspace();
    if (event == ::ftxui::Event::Delete)
        return HandleDelete();
    if (event == ::ftxui::Event::ArrowLeft)
        return MoveLeft();
    if (event == ::ftxui::Event::ArrowRight)
        return MoveRight();
    if (event == ::ftxui::Event::ArrowUp)
        return HandleUp();
    if (event == ::ftxui::Event::ArrowDown)
        return HandleDown();
    if (event == ::ftxui::Event::Home)
        return HandleHome();
    if (event == ::ftxui::Event::End)
        return HandleEnd();
    if (event == ::ftxui::Event::Insert)
        return HandleInsert();
    return false;
}

bool EdcInput::HandleCharacter(const std::string &character)
{
    if (character.empty())
        return true;
    StopBrowsing();
    if (!insert_mode_ && cursor_ < static_cast<int>(content_->size()) && (*content_)[cursor_] != '\n')
    {
        const int len = GlyphLenAt(*content_, cursor_, static_cast<int>(content_->size()));
        content_->erase(cursor_, static_cast<size_t>(len));
        content_->insert(cursor_, character);
        cursor_ += static_cast<int>(character.size());
        desired_col_ = -1;
        InvalidateExpansion();
        return true;
    }
    content_->insert(cursor_, character);
    cursor_ += static_cast<int>(character.size());
    desired_col_ = -1;
    InvalidateExpansion();
    return true;
}

bool EdcInput::HandleBackspace()
{
    if (cursor_ == 0)
        return false;
    StopBrowsing();
    const Token *token = TokenEndingAt(cursor_);
    if (token && !IsCompleting(*token))
    {
        const std::string key =
            content_->substr(static_cast<size_t>(token->begin), static_cast<size_t>(token->end - token->begin));
        const int begin = token->begin;
        const bool paste = token->paste;
        content_->erase(static_cast<size_t>(begin), static_cast<size_t>(cursor_ - begin));
        cursor_ = begin;
        desired_col_ = -1;
        if (paste)
            edc_payload_remove(blocks_, key.c_str());
        InvalidateExpansion();
        return true;
    }
    const int p = PrevGlyph(*content_, cursor_);
    content_->erase(static_cast<size_t>(p), static_cast<size_t>(cursor_ - p));
    cursor_ = p;
    desired_col_ = -1;
    InvalidateExpansion();
    return true;
}

bool EdcInput::HandleDelete()
{
    if (cursor_ >= static_cast<int>(content_->size()))
        return false;
    StopBrowsing();
    const Token *token = TokenStartingAt(cursor_);
    if (token && !IsCompleting(*token))
    {
        const std::string key =
            content_->substr(static_cast<size_t>(token->begin), static_cast<size_t>(token->end - token->begin));
        const int end = token->end;
        const bool paste = token->paste;
        content_->erase(static_cast<size_t>(cursor_), static_cast<size_t>(end - cursor_));
        desired_col_ = -1;
        if (paste)
            edc_payload_remove(blocks_, key.c_str());
        InvalidateExpansion();
        return true;
    }
    const int len = GlyphLenAt(*content_, cursor_, static_cast<int>(content_->size()));
    if (len == 0)
        return false;
    content_->erase(cursor_, static_cast<size_t>(len));
    desired_col_ = -1;
    InvalidateExpansion();
    return true;
}

bool EdcInput::HandleInsert()
{
    insert_mode_ = !insert_mode_;
    return true;
}

bool EdcInput::MoveLeft()
{
    if (cursor_ == 0)
        return false;
    const Token *token = TokenEndingAt(cursor_);
    if (token && !IsCompleting(*token))
    {
        cursor_ = token->begin;
        desired_col_ = -1;
        return true;
    }
    cursor_ = PrevGlyph(*content_, cursor_);
    desired_col_ = -1;
    return true;
}

bool EdcInput::MoveRight()
{
    if (cursor_ >= static_cast<int>(content_->size()))
        return false;
    const Token *token = TokenStartingAt(cursor_);
    if (token && !IsCompleting(*token))
    {
        cursor_ = token->end;
        desired_col_ = -1;
        return true;
    }
    const int len = GlyphLenAt(*content_, cursor_, static_cast<int>(content_->size()));
    cursor_ += len;
    desired_col_ = -1;
    return true;
}

bool EdcInput::MoveUp()
{
    if (cursor_ == 0)
        return false;
    const Layout layout = MakeLayout(*content_, WrapColumns());
    if (layout.rows.empty())
        return false;
    int lo = cursor_;
    const int row = FindCaretRow(layout, cursor_, &lo);
    const int col = ColumnAt(*content_, layout, row, lo);
    if (desired_col_ < 0)
        desired_col_ = col;
    if (row == 0)
    {
        cursor_ = 0;
        desired_col_ = -1;
        return true;
    }
    cursor_ = OffsetAtColumn(*content_, layout, row - 1, desired_col_);
    return true;
}

bool EdcInput::MoveDown()
{
    if (cursor_ >= static_cast<int>(content_->size()))
        return false;
    const Layout layout = MakeLayout(*content_, WrapColumns());
    if (layout.rows.empty())
        return false;
    int lo = cursor_;
    const int row = FindCaretRow(layout, cursor_, &lo);
    const int col = ColumnAt(*content_, layout, row, lo);
    if (desired_col_ < 0)
        desired_col_ = col;
    if (row + 1 < static_cast<int>(layout.rows.size()))
    {
        cursor_ = OffsetAtColumn(*content_, layout, row + 1, desired_col_);
    }
    else
    {
        cursor_ = static_cast<int>(content_->size());
        desired_col_ = -1;
    }
    return true;
}

bool EdcInput::HandleUp()
{
    if (browsing_)
        return HistoryPrev();
    if (history_.empty())
        return MoveUp();
    const Layout layout = MakeLayout(*content_, WrapColumns());
    int lo = cursor_;
    const int row = FindCaretRow(layout, cursor_, &lo);
    if (row > 0)
        return MoveUp();
    return HistoryPrev() || MoveUp();
}

bool EdcInput::HandleDown()
{
    if (browsing_)
        return HistoryNext();
    return MoveDown();
}

bool EdcInput::HistoryPrev()
{
    if (history_.empty())
        return false;
    if (!browsing_)
    {
        prefix_ = *content_;
        bool any_match = false;
        for (size_t i = 0; i < history_.size() && !any_match; ++i)
            any_match = MatchesPrefix(i);
        if (!any_match)
            return false;
        draft_ = *content_;
        draft_cursor_ = cursor_;
        browsing_ = true;
        history_pos_ = history_.size();
    }
    for (size_t i = history_pos_; i > 0; --i)
    {
        if (!MatchesPrefix(i - 1))
            continue;
        RecallHistory(i - 1);
        return true;
    }
    return true;
}

bool EdcInput::HistoryNext()
{
    if (!browsing_)
        return false;
    for (size_t i = history_pos_ + 1; i < history_.size(); ++i)
    {
        if (!MatchesPrefix(i))
            continue;
        RecallHistory(i);
        return true;
    }
    *content_ = draft_;
    cursor_ = std::min(draft_cursor_, static_cast<int>(content_->size()));
    InvalidateExpansion();
    if (recall_hook_)
        recall_hook_(*content_);
    StopBrowsing();
    scroll_ = 0;
    desired_col_ = -1;
    return true;
}

void EdcInput::RecallHistory(size_t index)
{
    history_pos_ = index;
    *content_ = history_[index];
    accepted_mention_text_.clear();
    accepted_mention_begin_ = accepted_mention_end_ = -1;
    InvalidateExpansion();
    if (recall_hook_)
        recall_hook_(*content_);
    cursor_ = static_cast<int>(content_->size());
    desired_col_ = -1;
}

bool EdcInput::HandleHome()
{
    cursor_ = 0;
    desired_col_ = -1;
    return true;
}

bool EdcInput::HandleEnd()
{
    cursor_ = static_cast<int>(content_->size());
    desired_col_ = -1;
    return true;
}

bool EdcInput::HandleMouse(::ftxui::Event event)
{
    hovered_ = box_.Contain(event.mouse().x, event.mouse().y) && CaptureMouse(event);
    if (!hovered_)
        return false;
    if (event.mouse().button != ::ftxui::Mouse::Left)
        return false;
    if (event.mouse().motion != ::ftxui::Mouse::Pressed)
        return false;

    TakeFocus();

    if (content_->empty())
    {
        cursor_ = 0;
        desired_col_ = -1;
        return true;
    }

    const Layout layout = MakeLayout(*content_, WrapColumns());
    if (layout.rows.empty())
        return false;

    const int visible = std::min(max_visible_rows_, static_cast<int>(layout.rows.size()) - scroll_);
    int vrow = event.mouse().y - box_.y_min;
    vrow = std::max(0, std::min(vrow, std::max(0, visible - 1)));
    const int row = scroll_ + vrow;
    cursor_ = OffsetAtColumn(*content_, layout, row, std::max(0, event.mouse().x - box_.x_min));
    desired_col_ = -1;
    return true;
}

}
