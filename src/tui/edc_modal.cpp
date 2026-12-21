#include "edc_modal.hpp"

#include "ftxui/screen/screen.hpp"
#include "ftxui/screen/string.hpp"

#include <algorithm>

namespace edc
{

namespace
{

class ModalOverlayNode : public ::ftxui::Node
{
  public:
    ModalOverlayNode(::ftxui::Element backdrop, ::ftxui::Element panel, int panel_width,
                     ::ftxui::Color ground, ::ftxui::Color panel_bg)
        : Node({std::move(backdrop), std::move(panel)}),
          panel_width_(panel_width),
          ground_(ground),
          panel_bg_(panel_bg)
    {
    }

    void SetBox(::ftxui::Box box) override
    {
        Node::SetBox(box);
        children_[0]->SetBox(box);
        const int left_pad = std::max(0, (box.x_max - box.x_min + 1 - panel_width_) / 2);
        ::ftxui::Box panel_box = box;
        panel_box.x_min = box.x_min + left_pad;
        panel_box.x_max = std::min(box.x_max, panel_box.x_min + panel_width_ - 1);
        children_[1]->SetBox(panel_box);
    }

    void ComputeRequirement() override
    {
        ::ftxui::Node::ComputeRequirement();

        const auto &panel = children_[1]->requirement().focused;
        if (panel.enabled)
            requirement_.focused = panel;
    }

    void Render(::ftxui::Screen &screen) override
    {
        children_[0]->Render(screen);
        for (int y = box_.y_min; y <= box_.y_max; y++)
            for (int x = box_.x_min; x <= box_.x_max; x++)
                screen.CellAt(x, y).background_color = ground_;

        children_[1]->Render(screen);

        const int edge = PanelLeft();
        if (edge > box_.x_min)
        {
            for (int y = box_.y_min; y <= box_.y_max; y++)
            {
                if (screen.CellAt(edge, y).background_color != panel_bg_)
                    continue;
                ::ftxui::Cell &before = screen.CellAt(edge - 1, y);
                if (!before.character.empty() && ::ftxui::string_width(before.character) == 2)
                {
                    before.character = " ";
                    before.background_color = ground_;
                }
            }
        }
    }

  private:
    int PanelLeft() const
    {
        const int width = box_.x_max - box_.x_min + 1;
        return box_.x_min + std::max(0, (width - panel_width_) / 2);
    }

    int panel_width_;
    ::ftxui::Color ground_;
    ::ftxui::Color panel_bg_;
};

}

::ftxui::Element ModalOverlay(::ftxui::Element backdrop, ::ftxui::Element panel, int panel_width,
                              ::ftxui::Color ground, ::ftxui::Color panel_bg)
{
    auto centred = ::ftxui::vbox({::ftxui::filler(), std::move(panel) | ::ftxui::clear_under,
                                  ::ftxui::filler()});
    return std::make_shared<ModalOverlayNode>(std::move(backdrop), std::move(centred), panel_width, ground, panel_bg);
}

}
