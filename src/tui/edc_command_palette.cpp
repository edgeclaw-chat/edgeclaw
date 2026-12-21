#include "edc_command_palette.hpp"

#include "edc_mention_boundary.hpp"
#include "edc_style.hpp"

#include <algorithm>
#include <utility>

namespace edc::model
{

namespace
{

std::vector<CommandFact> Prefixed(const std::vector<CommandFact> &rows, const std::string &prefix)
{
    std::vector<CommandFact> out;
    for (const CommandFact &r : rows)
    {
        if (r.text.size() >= prefix.size() && r.text.compare(0, prefix.size(), prefix) == 0)
            out.push_back(r);
    }
    return out;
}

int CountTokens(const std::string &s)
{
    int n = 0;
    bool in = false;
    for (char c : s)
    {
        if (c == ' ')
            in = false;
        else if (!in)
        {
            in = true;
            n++;
        }
    }
    return n;
}

std::vector<std::string> WordsOf(const std::string &cmd)
{
    const size_t cut = cmd.find_first_of("<|[");
    const std::string head = (cut == std::string::npos) ? cmd : cmd.substr(0, cut);

    std::vector<std::string> words;
    std::string word;
    for (char c : head)
    {
        if (c == ' ')
        {
            if (!word.empty())
            {
                words.push_back(word);
                word.clear();
            }
        }
        else
        {
            word += c;
        }
    }
    if (!word.empty())
        words.push_back(word);
    return words;
}

bool IsPlaceholderRow(const CommandFact &r)
{
    return r.text.find_first_of("<|[") != std::string::npos;
}

std::string CommonPrefix(const std::string &a, const std::string &b)
{
    size_t n = 0;
    while (n < a.size() && n < b.size() && a[n] == b[n])
        n++;
    return a.substr(0, n);
}

std::string LiteralOf(const std::string &cmd)
{
    const size_t cut = cmd.find_first_of("<|[");
    std::string head = (cut == std::string::npos) ? cmd : cmd.substr(0, cut);
    while (!head.empty() && head.back() == ' ')
        head.pop_back();
    return head;
}

std::string CompletionOf(const std::string &cmd)
{
    return LiteralOf(cmd) + " ";
}

}

void CommandPalette::SetSource(std::vector<CommandFact> families, std::vector<CommandFact> commands)
{
    families_ = std::move(families);
    commands_ = std::move(commands);
}

void CommandPalette::SetArgSource(std::string head, std::vector<CommandFact> rows)
{
    arg_head_ = std::move(head);
    arg_rows_ = std::move(rows);
}

void CommandPalette::SetFileSource(std::vector<CommandFact> rows)
{
    file_rows_ = std::move(rows);
}

void CommandPalette::SetShellOptionSource(std::vector<CommandFact> rows)
{
    shell_option_rows_ = std::move(rows);
}

namespace
{
size_t MentionRangeSuffix(const std::string &text)
{
    const size_t hash = text.rfind('#');
    if (hash == std::string::npos)
        return 0;
    size_t i = hash + 1;
    const size_t first = i;
    while (i < text.size() && text[i] >= '0' && text[i] <= '9')
        i++;
    if (i == first)
        return 0;
    if (i < text.size() && text[i] == '-')
    {
        i++;
        const size_t second = i;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9')
            i++;
        if (i == second)
            return 0;
    }
    return i == text.size() ? text.size() - hash : 0;
}

bool IsMentionSpace(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

bool MentionNeedsQuotes(const std::string &path)
{
    for (char c : path)
        if (IsMentionSpace(c) || c == '#')
            return true;
    return false;
}

}

CommandPalette::MentionHit CommandPalette::ParseMention(const std::string &content, int cursor)
{
    MentionHit hit;
    if (cursor < 0 || cursor > static_cast<int>(content.size()))
        cursor = static_cast<int>(content.size());
    if (cursor == 0)
        return hit;

    const size_t at = content.rfind('@', static_cast<size_t>(cursor) - 1);
    if (at == std::string::npos || static_cast<int>(at) >= cursor)
        return hit;
    if (!edc::mention_is_start(content, at))
        return hit;

    const size_t caret = static_cast<size_t>(cursor);
    size_t body = at + 1;

    char quote = 0;
    if (body < caret && content[body] == '$' && body + 1 < caret && content[body + 1] == '\'')
    {
        quote = '\'';
        body += 2;
    }
    else if (body < caret && (content[body] == '"' || content[body] == '\''))
    {
        quote = content[body];
        body++;
    }

    if (quote)
    {
        for (size_t i = body; i < caret; i++)
        {
            if (quote == '"' && content[i] == '\\' && i + 1 < caret)
            {
                i++;
                continue;
            }
            if (content[i] == quote)
                return hit;
        }
        hit.active = true;
        hit.begin = static_cast<int>(at);
        hit.quoted = true;
        hit.quote = quote;
        hit.query = content.substr(body, caret - body);
        return hit;
    }

    for (size_t i = body; i < caret; i++)
        if (IsMentionSpace(content[i]))
            return hit;

    hit.active = true;
    hit.begin = static_cast<int>(at);
    hit.query = content.substr(body, caret - body);

    const size_t range_len = MentionRangeSuffix(hit.query);
    if (range_len > 0)
    {
        hit.range = hit.query.substr(hit.query.size() - range_len);
        hit.query.resize(hit.query.size() - range_len);
    }
    return hit;
}

std::string CommandPalette::MentionInsert() const
{
    if (items_.empty() || selected_ < 0 || selected_ >= static_cast<int>(items_.size()))
        return "";
    const model::CommandFact &item = items_[static_cast<size_t>(selected_)];

    const std::string &row = item.text;
    const bool dir = !row.empty() && row.back() == '/';
    const bool finishes = item.mention_completes || !dir;

    bool quoted = mention_quoted_ || MentionNeedsQuotes(row);
    char quote = mention_quote_ ? mention_quote_ : '"';
    if (!mention_quoted_)
        quote = row.find('"') == std::string::npos ? '"' : '\'';

    std::string path = row;
    if (quoted && quote == '"')
    {
        std::string escaped;
        for (char c : path)
        {
            if (c == '"' || c == '\\')
                escaped += '\\';
            escaped += c;
        }
        path = escaped;
    }

    std::string out = "@";
    if (quoted)
        out += quote;
    out += path;
    if (quoted && finishes)
        out += quote;
    out += mention_range_;
    if (finishes)
        out += ' ';
    return out;
}

bool CommandPalette::Update(const std::string &content, int cursor)
{
    if (content != content_)
        navigated_ = false;
    content_ = content;
    cursor_ = cursor;

    if (closed_by_user_ && content == closed_content_)
    {
        open_ = false;
        return false;
    }
    closed_by_user_ = false;

    items_.clear();
    selected_ = 0;

    const MentionHit hit = ParseMention(content, cursor);
    if (hit.active)
    {
        mode_ = Mode::Mention;
        trigger_ = hit.begin;
        mention_quoted_ = hit.quoted;
        mention_quote_ = hit.quote;
        mention_range_ = hit.range;
        items_ = file_rows_;
        open_ = !items_.empty();
        return open_;
    }
    mode_ = Mode::Command;

    if (content_.empty() || content_.find('\n') != std::string::npos)
    {
        open_ = false;
        return false;
    }

    const bool shell_line = content_[0] == '"' || content_[0] == '\'' || content_[0] == '+';
    if (shell_line && !shell_option_rows_.empty())
    {
        const size_t sp = content_.rfind(' ');
        const std::string word = (sp == std::string::npos) ? content_ : content_.substr(sp + 1);
        if (!word.empty() && word[0] == '-')
        {
            mode_ = Mode::ShellOption;
            items_.clear();
            for (const CommandFact &r : shell_option_rows_)
                if (r.text.compare(0, word.size(), word) == 0)
                    items_.push_back(r);
            open_ = !items_.empty();
            return open_;
        }
        open_ = false;
        return false;
    }

    if (content_[0] != '/')
    {
        open_ = false;
        return false;
    }

    const bool head_word = !arg_rows_.empty() && content_.compare(0, arg_head_.size(), arg_head_) == 0;
    const bool past_head =
        head_word && content_.size() > arg_head_.size() && content_[arg_head_.size()] == ' ';
    if (past_head)
    {
        items_ = Prefixed(arg_rows_, content_);
        open_ = !items_.empty();
        return open_;
    }

    if (content_.back() == ' ')
    {
        items_ = Prefixed(commands_, content_);
    }
    else
    {
        std::vector<CommandFact> hits = Prefixed(commands_, content_);
        if (CountTokens(content_) <= 1)
        {
            std::vector<CommandFact> fams = Prefixed(families_, content_);
            if (!fams.empty() && (fams.size() > 1 || hits.empty()))
                hits.swap(fams);
        }
        items_ = std::move(hits);
    }

    if (head_word && content_ == arg_head_)
    {
        items_.erase(std::remove_if(items_.begin(), items_.end(), IsPlaceholderRow), items_.end());
        for (const CommandFact &r : arg_rows_)
            items_.push_back(r);
    }

    open_ = !items_.empty();
    return open_;
}

void CommandPalette::MoveUp()
{
    if (!open_)
        return;
    navigated_ = true;
    if (selected_ > 0)
        selected_--;
}

void CommandPalette::MoveDown()
{
    if (!open_)
        return;
    navigated_ = true;
    if (selected_ + 1 < static_cast<int>(items_.size()))
        selected_++;
}

void CommandPalette::Close()
{
    open_ = false;
    navigated_ = false;
    closed_by_user_ = true;
    closed_content_ = content_;
}

std::string CommandPalette::WordCompletion() const
{
    const size_t sp = content_.rfind(' ');
    const std::string typed = (sp == std::string::npos) ? std::string() : content_.substr(0, sp + 1);

    int index = 0;
    bool in = false;
    for (char c : typed)
    {
        if (c == ' ')
            in = false;
        else if (!in)
        {
            in = true;
            index++;
        }
    }

    std::string common;
    bool first = true;
    bool whole = true;
    for (const CommandFact &item : items_)
    {
        const std::vector<std::string> words = WordsOf(item.text);
        if (static_cast<int>(words.size()) <= index)
            return content_;
        if (first)
        {
            common = words[index];
            first = false;
        }
        else
        {
            common = CommonPrefix(common, words[index]);
        }
        if (common != words[index])
            whole = false;
    }
    if (common.empty())
        return content_;

    const std::string grown = typed + common + (whole ? " " : "");
    return grown == content_ ? content_ : grown;
}

std::string CommandPalette::Accept() const
{
    if (!open_ || items_.empty())
        return content_;

    if (mode_ == Mode::ShellOption)
    {
        const size_t sp = content_.rfind(' ');
        const std::string prefix = (sp == std::string::npos) ? std::string() : content_.substr(0, sp + 1);
        const std::string typed = (sp == std::string::npos) ? content_ : content_.substr(sp + 1);

        std::string common;
        bool whole = true;
        bool first = true;
        for (const CommandFact &r : items_)
        {
            const std::string lit = LiteralOf(r.text);
            if (first)
            {
                common = lit;
                first = false;
            }
            else
            {
                common = CommonPrefix(common, lit);
                if (common != lit)
                    whole = false;
            }
        }
        if (common.size() > typed.size() && common.compare(0, typed.size(), typed) == 0)
            return prefix + common + (whole ? " " : "");
        return prefix + CompletionOf(items_[selected_].text);
    }

    if (mode_ == Mode::Mention)
        return MentionInsert();

    const std::string word = WordCompletion();
    if (word != content_)
        return word;

    return CompletionOf(items_[selected_].text);
}

std::string CommandPalette::AcceptSelected() const
{
    if (!open_ || items_.empty())
        return content_;

    if (mode_ == Mode::ShellOption)
    {
        const size_t sp = content_.rfind(' ');
        const std::string prefix = (sp == std::string::npos) ? std::string() : content_.substr(0, sp + 1);
        return prefix + CompletionOf(items_[selected_].text);
    }

    if (mode_ == Mode::Mention)
        return MentionInsert();

    return CompletionOf(items_[selected_].text);
}

bool CommandPalette::HasMore() const
{
    return open_ && !items_.empty() && Accept() != content_;
}

}

namespace edc::ui
{

::ftxui::Element CommandPaletteElement(const ::edc::model::CommandPalette &palette, int max_rows)
{
    using namespace ::ftxui;

    const style::Palette &pal = style::palette();
    const std::vector<::edc::model::CommandFact> &items = palette.items();
    const int count = static_cast<int>(items.size());
    if (count == 0)
        return text("");
    if (max_rows < 1)
        max_rows = 1;

    int first = 0;
    if (count > max_rows)
    {
        first = palette.selected() - max_rows + 1;
        if (first < 0)
            first = 0;
        if (first > count - max_rows)
            first = count - max_rows;
    }

    Elements rows;
    for (int i = first; i < count && i < first + max_rows; i++)
    {
        std::string line = "  " + items[i].text;
        if (!items[i].brief.empty())
            line += "  " + items[i].brief;

        Element row = text(line) | xflex;
        if (i == palette.selected())
            row = row | color(pal.accent) | bold;
        else
            row = row | color(pal.text);
        rows.push_back(row);
    }

    const char *hint = (palette.mode() == ::edc::model::CommandPalette::Mode::Mention)
                           ? "  @ files · Tab: enter directory / complete · Esc close"
                           : "  ↑↓ move · Tab complete · Esc close";
    rows.push_back(text(hint) | xflex | color(pal.text_dim));
    return vbox(std::move(rows)) | bgcolor(pal.dialog_bg);
}

}
