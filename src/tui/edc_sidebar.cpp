#include "edc_sidebar.hpp"
#include "edc_style.hpp"
#include "ftxui/component/component.hpp"
#include "ftxui/dom/elements.hpp"

#include <algorithm>
#include <utility>

namespace edc::ui
{

namespace
{
constexpr int kTodosMaxShareNum = 2;
constexpr int kTodosMaxShareDen = 3;
}

SidebarView::SidebarView(std::shared_ptr<TaskWidget> task, std::shared_ptr<TodoWidget> todo)
{
    auto task_header = ::ftxui::Renderer(task, [task] { return task->RenderHeader(); });
    auto task_body = ::ftxui::Renderer(task, [task] { return task->RenderBody(); });
    auto todo_header = ::ftxui::Renderer(todo, [todo] { return todo->RenderHeader(); });
    auto todo_body = ::ftxui::Renderer(todo, [todo] { return todo->RenderBody(); });

    tasks_ = std::make_shared<ScrollView>(task_body,
                                          ScrollOptions{ScrollMode::kFitContent,   false,
                                                        /*follow_tail=*/true,
                                                        /*focusable=*/false},
                                          task_header);
    todos_ = std::make_shared<ScrollView>(todo_body,
                                          ScrollOptions{ScrollMode::kFitContent,   false,
                                                        /*follow_tail=*/false,
                                                        /*focusable=*/false},
                                          todo_header);

    auto tasks = tasks_;
    auto todos = todos_;
    auto pane_box = std::make_shared<::ftxui::Box>();
    pane_box->y_min = 1;
    pane_box->y_max = 0;
    container_ = ::ftxui::Container::Vertical({tasks, todos});
    auto container = container_;
    pane_ = ::ftxui::Renderer(container, [tasks, todos, pane_box] {
        ::ftxui::Element todo_element = todos->Render() | ::ftxui::borderStyled(::ftxui::BorderStyle::EMPTY);
        const int pane_height = pane_box->y_max - pane_box->y_min + 1;
        if (pane_height > 0)
        {
            const int cap = std::max(1, pane_height * kTodosMaxShareNum / kTodosMaxShareDen);
            todo_element = std::move(todo_element) | ::ftxui::size(::ftxui::HEIGHT, ::ftxui::LESS_THAN, cap);
        }

        const auto &pal = style::palette();
        ::ftxui::Elements col = {tasks->Render() | ::ftxui::borderStyled(::ftxui::BorderStyle::EMPTY),
                                 ::ftxui::separator() | ::ftxui::color(pal.line_dim),
                                 std::move(todo_element)};
        return ::ftxui::vbox(std::move(col)) | ::ftxui::bgcolor(pal.pane_bg) | ::ftxui::flex |
               ::ftxui::reflect(*pane_box);
    });
}

::ftxui::Element SidebarView::Draw(const Frame &)
{
    return pane_->Render();
}

bool SidebarView::OnEvent(::ftxui::Event event)
{
    return container_->OnEvent(event);
}

}
