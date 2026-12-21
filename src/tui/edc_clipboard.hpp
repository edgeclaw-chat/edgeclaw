#pragma once

#include "edc_style.hpp"
#include <chrono>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/color.hpp>
#include <ftxui/screen/screen.hpp>
#include <string>

namespace edc
{

std::string Osc52ClipboardSequence(const std::string &text);

void CopyToClipboard(const std::string &text);

bool IsSelectionDrag(int press_x, int press_y, int release_x, int release_y);

::ftxui::Element ToastChipElement(const std::string &label, float fade, int rows_above = 0);

::ftxui::Element ClipboardToastElement(float fade, int rows_above = 0);

::ftxui::Element TranslucentChipElement(const std::string &label, float alpha);

constexpr int kChipRows = 3;

constexpr int kChipTopMargin = 1;

class Toast
{
  public:
    static constexpr auto kHold = std::chrono::milliseconds(1400);
    static constexpr auto kFade = std::chrono::milliseconds(600);

    void Raise(std::chrono::steady_clock::time_point now);

    bool Visible(std::chrono::steady_clock::time_point now) const;

    float Fade(std::chrono::steady_clock::time_point now) const;

  private:
    std::chrono::steady_clock::time_point until_;
};

using ClipboardToast = Toast;

}
