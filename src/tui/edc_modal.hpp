#pragma once

#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/color.hpp"

namespace edc
{

::ftxui::Element ModalOverlay(::ftxui::Element backdrop, ::ftxui::Element panel, int panel_width,
                              ::ftxui::Color ground, ::ftxui::Color panel_bg);

}
