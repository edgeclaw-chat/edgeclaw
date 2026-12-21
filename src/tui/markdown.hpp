#pragma once
#include <ftxui/dom/elements.hpp>
#include <string_view>

namespace edc
{

ftxui::Element RenderMarkdown(std::string_view md, int wrap_cols = 0);

ftxui::Element HighlightedCode(std::string_view code, const char *lang, const char *indent = "");

}
