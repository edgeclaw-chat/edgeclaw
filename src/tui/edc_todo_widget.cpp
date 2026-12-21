#include "edc_todo_widget.hpp"
#include "edc_icons.hpp"
#include "edc_style.hpp"
#include "edc_text_util.hpp"
#include "ftxui/dom/elements.hpp"
#include <algorithm>
#include <string>

namespace edc
{

TodoWidget::TodoWidget()
{
}

void TodoWidget::SetItems(const std::vector<Item> &items, const std::string &task_id)
{
    const bool was_empty = items_.empty();
    items_ = items;
    task_id_ = task_id;
    completed_ = 0;
    for (const Item &item : items_)
    {
        if (item.status == "completed")
            completed_++;
    }

    if (was_empty && !items_.empty())
        collapsed_ = false;
}

void TodoWidget::SetOwnerState(const std::string &task_state)
{
    owner_state_ = task_state;
}

bool TodoWidget::OnEvent(::ftxui::Event event)
{
    if (!event.is_mouse())
        return false;

    if (event.mouse().button != ::ftxui::Mouse::Left || event.mouse().motion != ::ftxui::Mouse::Pressed)
        return false;

    if (header_box_.Contain(event.mouse().x, event.mouse().y))
    {
        collapsed_ = !collapsed_;
        return true;
    }
    return false;
}

int TodoWidget::RowWidth() const
{
    if (content_box_.x_min != 0 || content_box_.x_max != 0 || content_box_.y_min != 0 || content_box_.y_max != 0)
        return content_box_.x_max - content_box_.x_min + 1;
    return 34;
}

::ftxui::Element TodoWidget::RenderHeader()
{
    using namespace ::ftxui;

    const auto &pal = style::palette();

    constexpr int kRightPad = 2;
    const size_t total = items_.size();
    const int row_width = RowWidth();

    Elements header_row;
    {
        const std::string summary = std::to_string(completed_) + "/" + std::to_string(total);
        const std::string title = (collapsed_ ? "▸ " : "▾ ") + std::string(" Todos ");

        std::string id_text;
        if (!task_id_.empty() && total > 0)
        {
            const int room = row_width - kRightPad - StringWidth(summary) - StringWidth(title) - 1;
            if (room >= 3)
                id_text = " " + TruncateToWidth("#" + task_id_, room - 1);
        }

        Elements header;
        header.push_back(text(title) | bold | color(pal.accent));
        if (!id_text.empty())
        {
            header.push_back(text(id_text) | color(pal.accent));
        }
        header.push_back(filler());
        header.push_back(text(summary) | color(pal.accent) | bold);
        header.push_back(text(std::string(kRightPad, ' ')));
        header_row.push_back(hbox(std::move(header)) | reflect(header_box_));
    }

    if (collapsed_)
        return vbox(std::move(header_row)) | reflect(content_box_);
    header_row.push_back(separator() | color(pal.line_dim));
    return vbox(std::move(header_row)) | reflect(content_box_);
}

::ftxui::Element TodoWidget::RenderBody()
{
    using namespace ::ftxui;

    const auto &pal = style::palette();

    const ::ftxui::Color doing_tint =
        style::TaskStateFailed(owner_state_) ? style::TaskStateColor(pal, owner_state_) : pal.accent;

    constexpr int kRightPad = 2;
    const size_t total = items_.size();
    const size_t shown = std::min(total, kMaxVisibleRows);
    const int row_width = RowWidth();

    Elements lines;
    if (collapsed_)
        return vbox(std::move(lines)) | reflect(content_box_);
    if (items_.empty())
        lines.push_back(text("  (empty)") | dim | color(pal.text_dim));

    constexpr int kFixedCells = 6;
    const std::string cont_prefix(kFixedCells, ' ');

    for (size_t i = 0; i < shown; i++)
    {
        const Item &item = items_[i];
        const bool done = item.status == "completed";
        const bool doing = item.status == "in_progress";
        const bool cancelled = item.status == "cancelled";

        Element marker;
        if (doing)
            marker = text(std::string("  ") + icons::Icon(icons::Id::TodoInProgress) + "  ") |
                     color(doing_tint);
        else if (done)
            marker = text(std::string("  ") + icons::Icon(icons::Id::TodoCompleted) + "  ") |
                     color(pal.text_dim) | dim;
        else if (cancelled)
            marker = text(std::string("  ") + icons::Icon(icons::Id::TodoCancelled) + "  ") |
                     color(pal.text_dim) | dim;
        else
            marker = text(std::string("  ") + icons::Icon(icons::Id::TodoPending) + "  ") |
                     color(pal.text_dim) | dim;

        const int budget = row_width - kFixedCells - kRightPad;

        const bool has_tag = !item.priority.empty();
        bool dock_tag = false;
        int wrap_budget = budget;
        if (has_tag)
        {
            const int tagw = StringWidth("[" + item.priority + "]");
            constexpr int kTagGapCells = 2;
            constexpr int kMinTagLineBudget = 8;
            const int room = budget - tagw - kTagGapCells;
            dock_tag = room >= kMinTagLineBudget;
            if (dock_tag)
                wrap_budget = room;
        }
        std::vector<std::string> wrapped = WrapToWidth(item.content, budget);
        int used_budget = budget;
        if (dock_tag && !wrapped.empty() && StringWidth(wrapped[0]) > wrap_budget)
        {
            wrapped = WrapToWidth(item.content, wrap_budget);
            used_budget = wrap_budget;
        }
        if (wrapped.empty())
            wrapped.push_back(std::string());
        if (wrapped.size() > kMaxContentLines)
        {
            wrapped.resize(kMaxContentLines);
            std::string &last = wrapped.back();
            if (used_budget - StringWidth(last) >= 1)
                last += "…";
        }

        auto style_content = [&](Element e) -> Element {
            if (doing)
                return e | color(doing_tint);
            if (done || cancelled)
                return e | dim | strikethrough | color(pal.text_dim);
            return e | dim | color(pal.text_dim);
        };

        Elements item_lines;
        Elements first_children;
        first_children.push_back(std::move(marker));
        first_children.push_back(style_content(text(wrapped[0])) | flex);
        if (dock_tag)
        {
            first_children.push_back(style_content(text("[" + item.priority + "]")));
        }
        first_children.push_back(text(std::string(kRightPad, ' ')));
        item_lines.push_back(hbox(std::move(first_children)));
        for (size_t ln = 1; ln < wrapped.size(); ln++)
            item_lines.push_back(hbox({text(cont_prefix), style_content(text(wrapped[ln]))}));

        lines.push_back(vbox(std::move(item_lines)));
    }

    if (total > shown)
    {
        lines.push_back(text("  … +" + std::to_string(total - shown) + " more") | dim | color(pal.text_dim));
    }

    return vbox(std::move(lines)) | reflect(content_box_);
}

::ftxui::Element TodoWidget::OnRender()
{
    using namespace ::ftxui;

    return vbox({RenderHeader(), RenderBody()}) |
           borderStyled(::ftxui::BorderStyle::EMPTY) | bgcolor(style::palette().pane_bg);
}

}
