#include "edc_task_widget.hpp"
#include "edc_icons.hpp"
#include "edc_style.hpp"
#include "edc_text_util.hpp"
#include "ftxui/component/mouse.hpp"
#include "ftxui/dom/elements.hpp"
#include <cstdio>
#include <memory>
#include <utility>

namespace edc
{

namespace
{

bool StateIsProcessing(const std::string &state)
{
    return style::TaskStateProcessing(state);
}

const char *StateDot()
{
    return icons::Icon(icons::Id::StateDot);
}
const char *ActiveMarker()
{
    return icons::Icon(icons::Id::ActiveMarker);
}
const char *UnreadMarker()
{
    return icons::Icon(icons::Id::UnreadMarker);
}
const char *InterruptedMarker()
{
    return icons::Icon(icons::Id::InterruptedMarker);
}
const char *StoppedMarker()
{
    return icons::Icon(icons::Id::StoppedMarker);
}
const char *SkippedMarker()
{
    return icons::Icon(icons::Id::SkippedMarker);
}
const char *BlockedMarker()
{
    return icons::Icon(icons::Id::BlockedMarker);
}
const char *IdleMarker()
{
    return icons::Icon(icons::Id::IdleMarker);
}
const char *WaitingDepsMarker()
{
    return icons::Icon(icons::Id::WaitingDepsMarker);
}
const char *ProcessingMarker()
{
    return icons::Icon(icons::Id::ProcessingMarker);
}
const char *ToolCallingMarker()
{
    return icons::Icon(icons::Id::ToolCallingMarker);
}
const char *CompletedMarker()
{
    return icons::Icon(icons::Id::CompletedMarker);
}
const char *ErrorMarker()
{
    return icons::Icon(icons::Id::ErrorMarker);
}
const char *CancelledMarker()
{
    return icons::Icon(icons::Id::CancelledMarker);
}
constexpr int kMarkerCells = 1;

const char *EndMarker(const std::string &end, const std::string &state)
{
    if (end == "INTERRUPTED" || (end.empty() && state == "INTERRUPTED"))
        return InterruptedMarker();
    if (end == "STOPPED")
        return StoppedMarker();
    if (end == "SKIPPED")
        return SkippedMarker();
    if (end == "BLOCKED")
        return BlockedMarker();
    return nullptr;
}

const char *StateMarker(const std::string &state)
{
    if (state == "IDLE")
        return IdleMarker();
    if (state == "WAITING_DEPS" || state == "WAITING_INPUT")
        return WaitingDepsMarker();
    if (state == "LLM_PROCESSING")
        return ProcessingMarker();
    if (state == "TOOL_CALLING")
        return ToolCallingMarker();
    if (state == "COMPLETED")
        return CompletedMarker();
    if (state == "ERROR")
        return ErrorMarker();
    if (state == "CANCELLED")
        return CancelledMarker();
    return nullptr;
}

constexpr int kRightPad = 2;

std::string PadCount(int value, int width)
{
    std::string s = std::to_string(value);
    if (static_cast<int>(s.size()) >= width)
        return s;
    return std::string(width - static_cast<int>(s.size()), ' ') + s;
}

std::string FormatTokens(long long n)
{
    if (n <= 0)
        return "";
    if (n < 1000)
        return std::to_string(n);

    const double v = n < 1000000 ? static_cast<double>(n) / 1000.0 : static_cast<double>(n) / 1000000.0;
    const char *suffix = n < 1000000 ? "k" : "M";

    char buf[32];
    if (v < 100.0)
        std::snprintf(buf, sizeof(buf), "%.1f%s", v, suffix);
    else
        std::snprintf(buf, sizeof(buf), "%.0f%s", v, suffix);

    std::string s(buf);
    const std::string trailing = std::string(".0") + suffix;
    if (s.size() > trailing.size() && s.compare(s.size() - trailing.size(), trailing.size(), trailing) == 0)
        s.erase(s.size() - trailing.size(), 2);
    return s;
}

std::string FormatGroupUsage(long long prompt, long long completion, long long cached, long long ctx,
                             bool ctx_estimated)
{
    std::string s;
    auto add = [&s](const std::string &part) {
        if (part.empty())
            return;
        if (!s.empty())
            s += "  ";
        s += part;
    };
    if (prompt > 0)
        add(std::string(icons::Icon(icons::Id::Upload)) + " " + FormatTokens(prompt));
    if (completion > 0)
        add(std::string(icons::Icon(icons::Id::Download)) + " " + FormatTokens(completion));
    if (prompt > 0 && cached > 0)
    {
        char rate[32];
        std::snprintf(rate, sizeof(rate), "%.1f%%",
                      100.0 * static_cast<double>(cached) / static_cast<double>(prompt));
        add(std::string(icons::Icon(icons::Id::Cache)) + " " + rate);
    }
    if (ctx > 0)
        add(std::string(icons::Icon(icons::Id::Context)) + " " + (ctx_estimated ? "~" : "") +
            FormatTokens(ctx));
    return s;
}

}

TaskWidget::TaskWidget() : TaskWidget(std::make_shared<model::TaskTreeModel>())
{
}

TaskWidget::TaskWidget(std::shared_ptr<model::TaskTreeModel> tree)
    : tree_(tree ? std::move(tree) : std::make_shared<model::TaskTreeModel>())
{
}

std::vector<std::string> TaskWidget::TakeFinished()
{
    return tree_->TakeFinished();
}

void TaskWidget::SetSnapshot(const TaskSnapshot *snap)
{
    tree_->Apply(snap);
}

void TaskWidget::SetBreath(long long elapsed_ms)
{
    breath_ms_ = elapsed_ms;
}

bool TaskWidget::HasProcessingTask() const
{
    return tree_->HasProcessingTask();
}

bool TaskWidget::OnEvent(::ftxui::Event event)
{
    if (!event.is_mouse())
        return false;

    if (event.mouse().button != ::ftxui::Mouse::Left || event.mouse().motion != ::ftxui::Mouse::Pressed)
        return false;

    if (section_header_box_.Contain(event.mouse().x, event.mouse().y))
    {
        tree_->toggle_section();
        return true;
    }

    for (size_t i = 0; i < group_header_boxes_.size() && i < tree_->groups().size(); i++)
    {
        if (group_header_boxes_[i].Contain(event.mouse().x, event.mouse().y))
        {
            tree_->toggle_group(tree_->groups()[i].group_id);
            return true;
        }
    }
    return false;
}

int TaskWidget::RowWidth() const
{
    if (content_box_.x_min != 0 || content_box_.x_max != 0 || content_box_.y_min != 0 || content_box_.y_max != 0)
        return content_box_.x_max - content_box_.x_min + 1;
    return 34;
}

::ftxui::Element TaskWidget::RenderHeader()
{
    using namespace ::ftxui;

    const auto &pal = style::palette();
    const int row_width = RowWidth();
    Elements lines;

    {
        int group_count = static_cast<int>(tree_->groups().size());
        int task_count = 0;
        for (const auto &g : tree_->groups())
            task_count += static_cast<int>(g.tasks.size());

        Elements head = {
            text((tree_->section_collapsed() ? "▸ " : "▾ ") + std::string(" Tasks ")) | bold | color(pal.accent),
            filler(),
        };
        if (group_count > 0)
        {
            const std::string gc = PadCount(group_count, 2) + (group_count == 1 ? " group" : " groups");
            const std::string tc = PadCount(task_count, 2) + (task_count == 1 ? " task" : " tasks");
            const int left_cells = 2 /* arrow */ + static_cast<int>(std::string(" Tasks ").size());
            const int summary_budget = row_width - kRightPad - left_cells;
            head.push_back(text(TruncateToWidth(gc + " · " + tc, summary_budget)) | dim | color(pal.text_dim));
        }
        head.push_back(text(std::string(kRightPad, ' ')));
        lines.push_back(hbox(std::move(head)) | reflect(section_header_box_));
    }

    if (tree_->section_collapsed())
    {
        return vbox(std::move(lines));
    }

    if (!tree_->session_name().empty() || !tree_->session_id().empty())
    {
        const std::string created = tree_->created_at().size() >= 10 ? "created " + tree_->created_at().substr(0, 10) : "";
        const std::string name = tree_->session_name().empty() ? tree_->session_id() : tree_->session_name();
        const bool distinct = !tree_->session_name().empty() && !tree_->session_id().empty() && tree_->session_name() != tree_->session_id();
        const std::string sid = distinct ? name + " [" + tree_->session_id() + "]" : name;

        const int created_cells = created.empty() ? 0 : StringWidth(created);
        const int gap_cells = created.empty() ? 0 : 1;
        const int name_budget = row_width - 1 - kRightPad - created_cells - gap_cells;

        std::string left = name;
        if (name_budget > 0 && StringWidth(sid) <= name_budget)
            left = sid;
        else if (name_budget > 0)
            left = TruncateToWidth(name, name_budget);
        else
            left.clear();

        lines.push_back(hbox({
            text(" " + left) | flex | dim,
            text(created.empty() ? "" : " ") | dim | color(pal.text_dim),
            text(created) | dim | color(pal.text_dim),
            text(std::string(kRightPad, ' ')),
        }));
    }
    lines.push_back(separator());

    return vbox(std::move(lines));
}

::ftxui::Element TaskWidget::RenderBody()
{
    using namespace ::ftxui;

    const auto &pal = style::palette();
    const int row_width = RowWidth();
    Elements lines;

    if (tree_->section_collapsed())
    {
        group_header_boxes_.clear();
    }
    else
    {
        if (tree_->groups().empty())
        {
            lines.push_back(text(" (no tasks)") | dim | color(pal.text_dim));
        }

        group_header_boxes_.resize(tree_->groups().size());

        std::vector<size_t> order;
        for (size_t i = 0; i < tree_->groups().size(); i++)
            if (tree_->groups()[i].kind == GroupKind::System)
                order.push_back(i);
        for (size_t i = 0; i < tree_->groups().size(); i++)
            if (tree_->groups()[i].kind != GroupKind::System)
                order.push_back(i);

        for (size_t k = 0; k < order.size(); k++)
        {
            const size_t i = order[k];
            const auto &g = tree_->groups()[i];
            const bool expanded = tree_->group_expanded(g.group_id);

            std::string core;
            std::string id_prefix;
            if (g.kind == GroupKind::System)
            {
                core = "System";
            }
            else
            {
                core = !g.display_title.empty() ? g.display_title
                                                : (g.group_id.empty() ? "(group)" : "Group " + g.group_id);
                if (!g.group_id.empty())
                    id_prefix = "[" + g.group_id + "] ";
                if (g.orphaned)
                    id_prefix += "~ ";
            }
            if (g.kind == GroupKind::System && g.orphaned)
                core += " ~";

            bool group_unread = false;
            for (const auto &t : g.tasks)
                if (t.unread)
                {
                    group_unread = true;
                    break;
                }

            const std::string arrow = expanded ? "▾ " : "▸ ";
            const std::string unread = group_unread ? std::string(UnreadMarker()) + " " : "";
            const int unread_cells = StringWidth(unread);
            const int core_budget = row_width - kRightPad - StringWidth(arrow) - unread_cells - 1;
            const int prefix_cells = StringWidth(id_prefix);
            std::string visible_core = core_budget > 0 ? TruncateToWidth(core, core_budget) : "";
            std::string visible_prefix;
            if (!id_prefix.empty() && core_budget > prefix_cells + 1)
            {
                visible_prefix = id_prefix;
                visible_core = TruncateToWidth(core, core_budget - prefix_cells);
            }

            const ::ftxui::Color title_color = g.fg ? pal.accent : pal.text_dim;
            ::ftxui::Elements header_elems = {
                text(arrow) | bold | color(title_color),
                text(visible_prefix) | bold | color(title_color),
            };
            if (group_unread)
                header_elems.push_back(text(unread) | color(pal.accent) | bold);
            header_elems.push_back(text(visible_core) | flex | bold | color(title_color));
            header_elems.push_back(text(std::string(kRightPad, ' ')));
            lines.push_back(hbox(std::move(header_elems)) | reflect(group_header_boxes_[i]));

            if (!expanded)
                continue;

            for (const auto &t : g.tasks)
            {
                const char *marker = t.unread ? UnreadMarker() : EndMarker(t.end, t.state);
                if (!marker)
                    marker = StateMarker(t.state);
                if (!marker)
                    marker = t.is_active ? ActiveMarker() : StateDot();
                const std::string head = " " + t.task_id;
                std::string left = head;

                if (!t.description.empty())
                {
                    const int budget =
                        row_width - (2 + kMarkerCells) - StringWidth(head) - 2 - kRightPad;
                    if (budget > 0)
                        left += "  " + TruncateToWidth(t.description, budget);
                }

                const ::ftxui::Color tint = t.unread ? pal.accent
                                              : StateIsProcessing(t.state) ? style::breath_accent(breath_ms_)
                                                                           : style::TaskStateColor(pal, t.state);
                ::ftxui::Element id_elem = text(head) | color(pal.text);
                if (t.is_active)
                    id_elem = text(head) | color(pal.accent) | bold | italic;
                lines.push_back(hbox({
                    text("  " + std::string(marker)) | color(tint),
                    std::move(id_elem),
                    text(left.substr(head.size())) | color(pal.text) | flex,
                    text(std::string(kRightPad, ' ')),
                }));
            }

            if (const std::string usage =
                    FormatGroupUsage(g.tokens_prompt, g.tokens_completion, g.tokens_cached, g.ctx_tokens,
                                     g.ctx_estimated);
                !usage.empty())
                lines.push_back(hbox({
                    filler(),
                    text(TruncateToWidth(usage, row_width - kRightPad)) | dim | color(pal.text),
                    text(std::string(kRightPad, ' ')),
                }));
        }
    }

    return vbox(std::move(lines)) | reflect(content_box_);
}

::ftxui::Element TaskWidget::OnRender()
{
    return ::ftxui::vbox({RenderHeader(), RenderBody()}) | ::ftxui::borderStyled(::ftxui::BorderStyle::EMPTY) |
           ::ftxui::bgcolor(style::palette().pane_bg);
}

}
