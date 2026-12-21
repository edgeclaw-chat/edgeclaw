#pragma once

#include "edc_colorscheme.h"
#include "edc_style.hpp"

#include <memory>
#include <string>

namespace edc::theme
{

class FixedSchemePalette : public style::IPalette
{
  public:
    explicit FixedSchemePalette(style::Palette p) : palette_(std::move(p)) {}
    const style::Palette &colors() const override
    {
        return palette_;
    }

  private:
    style::Palette palette_;
};

style::Palette PaletteFromScheme(const edc_colorscheme &cs, const style::Palette &base, bool base_light);

std::shared_ptr<FixedSchemePalette> InstallScheme(const std::string &edc_home, const std::string &name);

void ClearScheme();

}
