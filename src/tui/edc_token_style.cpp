#include "edc_token_style.hpp"

#include "edc_mention.h"
#include "edc_mention_boundary.hpp"

#include "edc_payload.h"
#include "edc_style.hpp"
#include <cstring>

namespace edc
{
namespace
{
bool IsSpace(char c)
{
    return edc_mention_is_space(c);
}

bool IsDigit(char c)
{
    return c >= '0' && c <= '9';
}

std::function<bool(const std::string &)> &mention_path_check_slot()
{
    static std::function<bool(const std::string &)> check;
    return check;
}

bool IsTrailingPunct(char c)
{
    return edc_mention_is_trailing_punct(c);
}

size_t PasteLabelAt(const std::string &text, size_t at)
{
    static const char kPrefix[] = "[Pasted #";
    const size_t prefix_len = sizeof(kPrefix) - 1;
    if (text.compare(at, prefix_len, kPrefix) != 0)
        return 0;

    size_t p = at + prefix_len;
    if (p >= text.size() || !IsDigit(text[p]))
        return 0;
    while (p < text.size() && IsDigit(text[p]))
        p++;

    if (text.compare(p, 4, " \xc2\xb7 ") != 0)
        return 0;
    p += 4;

    if (p >= text.size() || !IsDigit(text[p]))
        return 0;
    while (p < text.size() && IsDigit(text[p]))
        p++;

    if (text.compare(p, 5, " line") != 0)
        return 0;
    p += 5;
    if (p < text.size() && text[p] == 's')
        p++;
    if (p >= text.size() || text[p] != ']')
        return 0;
    return p + 1 - at;
}

size_t MentionAt(const std::string &text, size_t at, bool *self_closed)
{
    const size_t len = edc_mention_parse(text.c_str(), at, nullptr, self_closed);
    return len;
}
}

static bool ClosedAfter(const std::string &text, size_t end, bool end_closes)
{
    if (end >= text.size())
        return end_closes;
    return IsSpace(text[end]) || IsTrailingPunct(text[end]);
}

std::vector<TokenSpan> ScanTokens(const std::string &text, bool end_closes)
{
    std::vector<TokenSpan> spans;
    const size_t n = text.size();
    size_t i = 0;
    while (i < n)
    {
        if (text[i] == '\\' && i + 1 < n)
        {
            i += 2;
            continue;
        }
        if (text[i] == '[')
        {
            if (const size_t len = PasteLabelAt(text, i))
            {
                spans.push_back({i, len, true, ClosedAfter(text, i + len, end_closes)});
                i += len;
                continue;
            }
        }
        if (mention_is_start(text, i))
        {
            bool self_closed = false;
            if (const size_t len = MentionAt(text, i, &self_closed))
            {
                spans.push_back({i, len, false, ClosedAfter(text, i + len, end_closes || self_closed)});
                i += len;
                continue;
            }
        }
        i++;
    }
    return spans;
}

std::string FoldPastedText(std::string text, const std::string &payload_json)
{
    struct edc_payload *payload = edc_payload_from_json(payload_json.c_str());
    if (edc_payload_empty(payload))
    {
        edc_payload_free(payload);
        return text;
    }
    size_t from = 0;
    for (int i = 0; i < payload->n; ++i)
    {
        const char *key = payload->items[i].key;
        const char *bytes = payload->items[i].text;
        if (!key || !*key || !bytes || !*bytes)
            continue;
        const size_t at = text.find(bytes, from);
        if (at == std::string::npos)
            continue;
        text.replace(at, strlen(bytes), key);
        from = at + strlen(key);
    }
    edc_payload_free(payload);
    return text;
}

std::string MentionPath(const std::string &token_text)
{
    char *name = edc_mention_name(token_text.c_str(), 0);
    if (!name)
        return token_text;
    std::string out(name);
    free(name);
    return out;
}

void SetMentionPathCheck(MentionPathCheck check)
{
    mention_path_check_slot() = std::move(check);
}

bool MentionIsMarked(const TokenSpan &span, const std::string &token_text)
{
    if (span.paste)
        return true;
    if (!span.closed)
        return false;
    const MentionPathCheck &check = mention_path_check_slot();
    return check && check(MentionPath(token_text));
}

::ftxui::Element StyleToken(::ftxui::Element element, bool paste)
{
    if (paste)
        return element | ::ftxui::color(style::input_paste_text()) | ::ftxui::bgcolor(style::input_paste_surface());
    return element | ::ftxui::color(style::input_mention_text());
}

}
