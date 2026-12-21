#pragma once

#include <string_view>

#include <ftxui/screen/terminal.hpp>

namespace edc
{
namespace theme
{

enum class Mode
{
    kDark,
    kLight,
};

bool ParseMode(std::string_view name, Mode &out);

void SetMode(Mode mode);
bool IsLight();

void Init();

enum class ColorDepth
{
    kUnset,
    kPalette16,
    kPalette256,
    kTrueColor,
};

bool ParseColorDepth(std::string_view name, ColorDepth &out);

ColorDepth DetectColorDepth(std::string_view colorterm,
                            std::string_view term,
                            std::string_view term_program,
                            std::string_view lc_terminal,
                            std::string_view wt_session,
                            std::string_view conemu_ansi,
                            bool windows_console);

void InitColorSupport();

::ftxui::Terminal::Color GetColorSupport();

bool ParseOsc11(std::string_view buffer, unsigned char &r, unsigned char &g, unsigned char &b);

bool IsLightBackground(unsigned char r, unsigned char g, unsigned char b);

bool QueryTerminalBackground(int fd, int timeout_ms, unsigned char &r, unsigned char &g, unsigned char &b);

}
}
