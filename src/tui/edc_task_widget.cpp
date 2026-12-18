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

// The state predicates/colour table live in edc_style.hpp so this file and the
// todo widget stay in sync.
bool StateIsProcessing(const std::string &state)
{
    return style::TaskStateProcessing(state);
}

// A task's marker in the tree: one shape per meaning. Selection order:
//   unread > end reason (why it is over) > state glyph > active > plain dot.
// Unread leads because a finished task's state glyph (e.g. COMPLETED's) would otherwise
// always hide the "you have not seen this output" marker -- and unread tasks are by
// definition terminal. Once read, the normal end/state glyph shows through again.
// The tint (TaskStateColor / the breath for processing states) carries the mood;
// the shape carries the meaning, so two states that share a colour still read apart.
// Every glyph is one terminal cell (kMarkerCells), which the layout depends on.
// Glyphs come from edc_icons.hpp: nerd by default, ASCII on fonts without PUA
// glyphs. Resolved per call so the mode switch is honoured. Every fallback is a
// single cell, which is what kMarkerCells and the layout below assume.
const char *StateDot()
{
    return icons::Icon(icons::Id::StateDot); /* fallback: a state with no glyph of its own */
}
const char *ActiveMarker()
{
    return icons::Icon(icons::Id::ActiveMarker);
}
const char *UnreadMarker()
{
    return icons::Icon(icons::Id::UnreadMarker); /* finished while the user was not looking */
}
// End reasons -- "why is this one over?" (the colour already says CANCELLED/ERROR).
const char *InterruptedMarker()
{
    return icons::Icon(icons::Id::InterruptedMarker); /* the process went down underneath it */
}
const char *StoppedMarker()
{
    return icons::Icon(icons::Id::StoppedMarker); /* the user stopped it */
}
const char *SkippedMarker()
{
    return icons::Icon(icons::Id::SkippedMarker); /* `||`: the branch is not taken */
}
const char *BlockedMarker()
{
    return icons::Icon(icons::Id::BlockedMarker); /* a dependency ended without producing */
}
// Per-state glyphs. INTERRUPTED is deliberately absent: EndMarker() owns it, so the
// "process died" shape survives regardless of how the snapshot encodes the ending.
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
constexpr int kMarkerCells = 1; // any of the markers is a single terminal cell

/* The shape for a task that has ENDED, by WHY (nullptr = no reason-specific shape). An
 * older producer sends no `end`: fall back to the one state that already had a shape of
 * its own, so a mixed-version frontend does not lose it. */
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

/* The shape for a state (what the task is doing / how it finished), independent of
 * the tint. INTERRUPTED is absent on purpose: EndMarker() already owns it, and an
 * old producer with no `end` still needs that shape. WAITING_INPUT is included for
 * completeness though the scheduler never emits it today. */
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
    // INTERRUPTED: EndMarker handles it (see above); leaving it out keeps that
    // shape authoritative whether `end` is set or only the state is.
    return nullptr;
}

// Blank cells kept at the right edge of every full-width row: the sidebar is the
// window's rightmost element, so this restores the inset the left side has.
constexpr int kRightPad = 2;

// Right-align a count into a fixed-width cell so numeric columns line up across
// rows and live increments (9 -> 10 -> 21) do not reflow the layout.
std::string PadCount(int value, int width)
{
    std::string s = std::to_string(value);
    if (static_cast<int>(s.size()) >= width)
        return s;
    return std::string(width - static_cast<int>(s.size()), ' ') + s;
}

// Compact token count: 942 -> "942", 12345 -> "12.3k", 1250000 -> "1.2M".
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
        s.erase(s.size() - trailing.size(), 2); // drop the ".0", keep the suffix
    return s;
}

// Usage-footer glyphs, from the same central table the status bar uses, so the
// ctx and cache icons stay identical in both places (and both honour the mode).

// The group's usage line: upload input, download output, cache hit rate, current
// context. Fields with nothing to say are dropped. Fields are separated by two
// spaces (like the status bar's right end) rather than a middot. The context uses
// the status bar's ctx icon and keeps "~" when the count is an estimate (the
// provider's own count is the anchor, the tail is ours).
std::string FormatGroupUsage(long long prompt, long long completion, long long cached, long long ctx,
                             bool ctx_estimated)
{
    std::string s;
    // Appends |part| (separated by two spaces) unless there is nothing to say.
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

} // namespace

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

    // The header row is full width, so a click anywhere on it toggles the section.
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
    // reflect() sits on the vbox *inside* the EMPTY border, which still insets
    // by one column per side. Reads the previous frame's width; before the first
    // measurement, the default sidebar width minus those columns.
    if (content_box_.x_min != 0 || content_box_.x_max != 0 || content_box_.y_min != 0 || content_box_.y_max != 0)
        return content_box_.x_max - content_box_.x_min + 1;
    return 34;
}

// The section heading (fold arrow, "Tasks" label, counts, session meta, rule),
// drawn apart from the group rows so the sidebar can pin it above the scrolling
// tree.
::ftxui::Element TaskWidget::RenderHeader()
{
    using namespace ::ftxui;

    const auto &pal = style::palette();
    const int row_width = RowWidth();
    Elements lines;

    // Collapsible header: the row is full width (reflect records its box), so
    // clicking anywhere on it toggles the whole tree (see OnEvent).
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
            // Truncate the summary to the room left after the label and right pad.
            const int left_cells = 2 /* arrow */ + static_cast<int>(std::string(" Tasks ").size());
            const int summary_budget = row_width - kRightPad - left_cells;
            head.push_back(text(TruncateToWidth(gc + " · " + tc, summary_budget)) | dim | color(pal.text_dim));
        }
        head.push_back(text(std::string(kRightPad, ' ')));
        lines.push_back(hbox(std::move(head)) | reflect(section_header_box_));
    }

    if (tree_->section_collapsed())
    {
        // A collapsed section is its header row alone.
        return vbox(std::move(lines));
    }

    if (!tree_->session_name().empty() || !tree_->session_id().empty())
    {
        // Session meta on one row: the name (id bracketed when distinct) on the
        // left, the creation date flushed right. The date is never truncated;
        // a narrow sidebar ellipsizes the name instead.
        const std::string created = tree_->created_at().size() >= 10 ? "created " + tree_->created_at().substr(0, 10) : "";
        const std::string name = tree_->session_name().empty() ? tree_->session_id() : tree_->session_name();
        // The id is bracketed only when a distinct name exists; with no name the
        // id stands alone and must not repeat itself.
        const bool distinct = !tree_->session_name().empty() && !tree_->session_id().empty() && tree_->session_name() != tree_->session_id();
        const std::string sid = distinct ? name + " [" + tree_->session_id() + "]" : name;

        // Room for the name after the leading gutter, the created block, the
        // right pad and a one-cell spacer.
        const int created_cells = created.empty() ? 0 : StringWidth(created);
        const int gap_cells = created.empty() ? 0 : 1;
        const int name_budget = row_width - 1 - kRightPad - created_cells - gap_cells;

        std::string left = name;
        if (name_budget > 0 && StringWidth(sid) <= name_budget)
            left = sid; /* full name + id fits */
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

// The group rows (everything under the heading's rule); the half the sidebar
// gives to a ScrollView. Carries reflect(content_box_), the row width both
// halves truncate against.
::ftxui::Element TaskWidget::RenderBody()
{
    using namespace ::ftxui;

    const auto &pal = style::palette();
    const int row_width = RowWidth();
    Elements lines;

    if (tree_->section_collapsed())
    {
        // Collapsed: no group headers are drawn, so drop their click boxes to
        // avoid stale hit targets from the expanded frame.
        group_header_boxes_.clear();
    }
    else
    {
        if (tree_->groups().empty())
        {
            lines.push_back(text(" (no tasks)") | dim | color(pal.text_dim));
        }

        group_header_boxes_.resize(tree_->groups().size());

        // The system group is drawn first so it is squeezed out first when the
        // viewport is short (the sidebar tree is anchored to the tail), keeping
        // "the last row is the running task" ahead of "seeing folded tasks".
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

            // Every user group takes ONE shape: "[id] title". The id is a command handle
            // (/group <id>), the title is the LLM name once it lands, and until then a short
            // name derived from the leader's first user input. A system group shows "System".
            // "~" marks an orphaned group. Cost is shown only in the footer, never here.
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
                // Always lead with the id, one-cell gap to the title.
                if (!g.group_id.empty())
                    id_prefix = "[" + g.group_id + "] ";
                if (g.orphaned)
                    id_prefix += "~ ";
            }
            if (g.kind == GroupKind::System && g.orphaned)
                core += " ~";

            // A group is "unread" when any member finished while the user was not looking.
            // Surface that on the header itself so a FOLDED group still tells which one has
            // unseen output -- the member markers are hidden while folded.
            bool group_unread = false;
            for (const auto &t : g.tasks)
                if (t.unread)
                {
                    group_unread = true;
                    break;
                }

            const std::string arrow = expanded ? "▾ " : "▸ ";
            // An unread group carries a marker between its id and its title: "[id] * <desc>".
            // It costs two cells (icon + trailing space), taken out of the title's budget.
            const std::string unread = group_unread ? std::string(UnreadMarker()) + " " : "";
            const int unread_cells = StringWidth(unread);
            const int core_budget = row_width - kRightPad - StringWidth(arrow) - unread_cells - 1;
            // Fit id prefix and title together; drop the prefix first if tight so the title
            // keeps its room.
            const int prefix_cells = StringWidth(id_prefix);
            std::string visible_core = core_budget > 0 ? TruncateToWidth(core, core_budget) : "";
            std::string visible_prefix;
            if (!id_prefix.empty() && core_budget > prefix_cells + 1)
            {
                visible_prefix = id_prefix;
                visible_core = TruncateToWidth(core, core_budget - prefix_cells);
            }

            // The title carries the row's weight: the foreground group wears the theme accent
            // (the same colour that marks "current" everywhere else), others stay dim. A
            // system/fold group was tried with its own hue and sat in the tree like a foreign
            // object -- "System" and its folded-by-default state already say it. The id is a
            // command handle but is NOT singled out: arrow, id and title share one colour AND
            // one (bold) weight, so the row reads as a single line, not an id plus a label.
            const ::ftxui::Color title_color = g.fg ? pal.accent : pal.text_dim;
            ::ftxui::Elements header_elems = {
                text(arrow) | bold | color(title_color),
                text(visible_prefix) | bold | color(title_color),
            };
            // The unread marker wears the accent hue (not warn -- yellow reads as "error"):
            // it marks "new output to read", a neutral highlight, and sits left of the title.
            if (group_unread)
                header_elems.push_back(text(unread) | color(pal.accent) | bold);
            header_elems.push_back(text(visible_core) | flex | bold | color(title_color));
            header_elems.push_back(text(std::string(kRightPad, ' ')));
            lines.push_back(hbox(std::move(header_elems)) | reflect(group_header_boxes_[i]));

            if (!expanded)
                continue;

            for (const auto &t : g.tasks)
            {
                // Indent, the marker glyph and the task id; the description is
                // appended separately so its length can be measured against the
                // row width.
                const char *marker = t.unread ? UnreadMarker() : EndMarker(t.end, t.state);
                if (!marker)
                    marker = StateMarker(t.state);
                if (!marker)
                    marker = t.is_active ? ActiveMarker() : StateDot();
                const std::string head = " " + t.task_id;
                std::string left = head;

                if (!t.description.empty())
                {
                    // Two cells separate the id from the description; kRightPad
                    // keeps the row off the pane's right edge.
                    const int budget =
                        row_width - (2 + kMarkerCells) - StringWidth(head) - 2 - kRightPad;
                    if (budget > 0)
                        left += "  " + TruncateToWidth(t.description, budget);
                }

                // Only the marker is tinted; a processing task breathes. An unread marker wears
                // the accent (a neutral "new output" highlight -- warn yellow reads as an error),
                // otherwise the tint carries the state's mood.
                const ::ftxui::Color tint = t.unread ? pal.accent
                                              : StateIsProcessing(t.state) ? style::breath_accent(breath_ms_)
                                                                           : style::TaskStateColor(pal, t.state);
                ::ftxui::Elements row_elems = {
                    text("  " + std::string(marker)) | color(tint),
                    // The task id + description is body text: use the
                    // theme foreground like chat bubbles, not the bare
                    // text() that inherits the terminal default white.
                    text(left) | color(pal.text) | flex,
                    text(std::string(kRightPad, ' ')),
                };
                if (t.is_active)
                {
                    // The active task is the one whose output the chat pane is showing.
                    // Mark it with a faint accent band across the whole row: the state
                    // glyph and its colour stay untouched (they still say what the task is
                    // doing), and the band needs no font glyph to be visible.
                    lines.push_back(hbox(std::move(row_elems)) | bgcolor(style::active_row_bg(pal)));
                }
                else
                {
                    lines.push_back(hbox(std::move(row_elems)));
                }
            }

            // The group's footer: what it has spent and how wide its context is now.
            if (const std::string usage =
                    FormatGroupUsage(g.tokens_prompt, g.tokens_completion, g.tokens_cached, g.ctx_tokens,
                                     g.ctx_estimated);
                !usage.empty())
                // Right-align the footer: filler() pushes it to the right edge,
                // with kRightPad keeping the same inset as the rows above. Normal
                // text colour, dimmed one step -- not the grey text_dim hints use.
                lines.push_back(hbox({
                    filler(),
                    text(TruncateToWidth(usage, row_width - kRightPad)) | dim | color(pal.text),
                    text(std::string(kRightPad, ' ')),
                }));
        }
    }

    // No flex here: the enclosing column owns the vertical space, so this
    // section only occupies its own content height and never pushes the todo
    // list to the pane bottom.
    return vbox(std::move(lines)) | reflect(content_box_);
}

// The section as one block: header over body, inside the section's EMPTY border.
// The sidebar builds the same two halves itself so a wheel scrolls only the tree.
::ftxui::Element TaskWidget::OnRender()
{
    return ::ftxui::vbox({RenderHeader(), RenderBody()}) | ::ftxui::borderStyled(::ftxui::BorderStyle::EMPTY) |
           ::ftxui::bgcolor(style::palette().pane_bg);
}

} // namespace edc
