#pragma once

#include "edc_scroll_view.hpp"
#include "edc_task_widget.hpp"
#include "edc_todo_widget.hpp"
#include "edc_widget.hpp" /* ui::Widget */

#include "ftxui/component/component_base.hpp"

#include <memory>

namespace edc::ui
{

class SidebarView : public Widget
{
  public:
    SidebarView(std::shared_ptr<TaskWidget> task, std::shared_ptr<TodoWidget> todo);

    const std::shared_ptr<ScrollView> &tasks() const
    {
        return tasks_;
    }
    const std::shared_ptr<ScrollView> &todos() const
    {
        return todos_;
    }

    ::ftxui::Component pane() const
    {
        return pane_;
    }

    bool OnEvent(::ftxui::Event event) override;

  protected:
    ::ftxui::Element Draw(const Frame &frame) override;

  private:
    std::shared_ptr<ScrollView> tasks_;
    std::shared_ptr<ScrollView> todos_;
    ::ftxui::Component container_;
    ::ftxui::Component pane_;
};

}
