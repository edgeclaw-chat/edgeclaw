#pragma once

#include "edc_task_snapshot.hpp"
#include "edc_task_tree_model.hpp"
#include "ftxui/component/component_base.hpp"
#include "ftxui/component/event.hpp"
#include "ftxui/screen/box.hpp"
#include <memory>
#include <string>
#include <vector>

namespace edc
{
class TaskWidget : public ::ftxui::ComponentBase
{
  public:
    TaskWidget();
    explicit TaskWidget(std::shared_ptr<model::TaskTreeModel> tree);

    void SetSnapshot(const TaskSnapshot *snap);

    const std::shared_ptr<model::TaskTreeModel> &model() const
    {
        return tree_;
    }

    void SetBreath(long long elapsed_ms);

    bool HasProcessingTask() const;

    std::vector<std::string> TakeFinished();

    ::ftxui::Element RenderHeader();
    ::ftxui::Element RenderBody();

    ::ftxui::Element OnRender() override;
    bool OnEvent(::ftxui::Event event) override;

    bool Focusable() const override
    {
        return false;
    }

  private:
    int RowWidth() const;

    std::shared_ptr<model::TaskTreeModel> tree_;

    long long breath_ms_ = 0;

    ::ftxui::Box section_header_box_;

    std::vector<::ftxui::Box> group_header_boxes_;

    ::ftxui::Box content_box_;
};
}
