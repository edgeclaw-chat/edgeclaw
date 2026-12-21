#pragma once

#include <ftxui/dom/elements.hpp>
#include <functional>
#include <string>
#include <vector>

namespace edc
{

struct TokenSpan
{
    size_t begin = 0;
    size_t len = 0;
    bool paste = false;
    bool closed = false;
};

std::vector<TokenSpan> ScanTokens(const std::string &text, bool end_closes = true);

std::string MentionPath(const std::string &token_text);

using MentionPathCheck = std::function<bool(const std::string &)>;
void SetMentionPathCheck(MentionPathCheck check);

bool MentionIsMarked(const TokenSpan &span, const std::string &token_text);

std::string FoldPastedText(std::string text, const std::string &payload_json);

::ftxui::Element StyleToken(::ftxui::Element element, bool paste);

}
