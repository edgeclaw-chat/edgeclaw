#pragma once

#include "ftxui/component/component_base.hpp"
#include "ftxui/component/event.hpp"
#include "ftxui/screen/box.hpp"
#include <string>
#include <vector>

namespace edc
{
class TodoWidget : public ::ftxui::ComponentBase
{
  public:
    struct Item
    {
        std::string content;
        std::string status;
        std::string priority;
    };

    TodoWidget();

    void SetItems(const std::vector<Item> &items, const std::string &task_id);

    void SetOwnerState(const std::string &task_state);

    ::ftxui::Element RenderHeader();
    ::ftxui::Element RenderBody();
    ::ftxui::Element OnRender() override;
    bool OnEvent(::ftxui::Event) override;
    bool Focusable() const override
    {
        return false;
    }

  private:
    int RowWidth() const;

    std::vector<Item> items_;
    int completed_ = 0;
    std::string task_id_;

    bool collapsed_ = true;

    std::string owner_state_;

    ::ftxui::Box header_box_;

    static constexpr size_t kMaxVisibleRows = 10;

    static constexpr size_t kMaxContentLines = 4;

    ::ftxui::Box content_box_;
};
}
