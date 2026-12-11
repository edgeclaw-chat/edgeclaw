#include "edc_project_config_dialog.hpp"

#include "edc_project_config.h" /* tool bit constants */
#include "edc_style.hpp"

#include "ftxui/component/event.hpp"
#include "ftxui/dom/elements.hpp"

#include <algorithm>
#include <string>

namespace edc::ui
{

/* Stable display order: the four tool bits lowest-first. */
static const unsigned kOrder[] = {EDC_PROJECT_EDGECLAW, EDC_PROJECT_PI, EDC_PROJECT_OPENCODE, EDC_PROJECT_CLAUDE};

/* Local display names, so the dialog does not need the common-layer helper symbol at link time
 * (the widget is drawn from the tui archive alone in dialog tests). Must stay in sync with
 * edc_project_tool_name()'s keys. */
static const char *ToolName(unsigned bit)
{
    switch (bit)
    {
    case EDC_PROJECT_EDGECLAW:
        return "edgeclaw";
    case EDC_PROJECT_PI:
        return "pi";
    case EDC_PROJECT_OPENCODE:
        return "opencode";
    case EDC_PROJECT_CLAUDE:
        return "claude";
    default:
        return "?";
    }
}

ProjectConfigSelection::ProjectConfigSelection(unsigned found_bits) : found_(found_bits)
{
    checked_ = 0;
    cursor_ = 0;
}

const unsigned *ProjectConfigSelection::rows(size_t *count) const
{
    /* Caller only reads up to found row count; keep the static array and let it filter by bit. */
    if (count)
        *count = sizeof(kOrder) / sizeof(kOrder[0]);
    return kOrder;
}

bool ProjectConfigSelection::all_checked() const
{
    return (checked_ & found_) == found_;
}

int ProjectConfigSelection::cursor_count() const
{
    /* found rows + Select-all + Confirm + Cancel. Rows that were not found are skipped by Move. */
    size_t found_rows = 0;
    for (unsigned bit : kOrder)
        if (found_ & bit)
            found_rows++;
    return (int)found_rows + 3;
}

void ProjectConfigSelection::Move(int delta)
{
    int n = cursor_count();
    if (n <= 0)
        return;
    cursor_ = (cursor_ + delta) % n;
    if (cursor_ < 0)
        cursor_ += n;
}

void ProjectConfigSelection::Toggle(unsigned bit)
{
    if (!(found_ & bit))
        return;
    if (checked_ & bit)
        checked_ &= ~bit;
    else
        checked_ |= bit;
}

void ProjectConfigSelection::ToggleAll()
{
    checked_ = all_checked() ? 0 : found_;
}

bool ProjectConfigSelection::Activate()
{
    /* Map cursor to a found-row index, then to the bit. */
    size_t found_rows = 0;
    for (unsigned bit : kOrder)
        if (found_ & bit)
        {
            if (cursor_ == (int)found_rows)
            {
                Toggle(bit);
                return false;
            }
            found_rows++;
        }
    if (cursor_ == (int)found_rows)
    {
        ToggleAll();
        return false;
    }
    /* cursor found_rows+1 = Confirm (returns chosen), +2 = Cancel (returns 0). Both close. */
    return true;
}

/* ── Widget ──────────────────────────────────────────────────────────────── */

ProjectConfigDialog::ProjectConfigDialog(DecideFn on_decide) : on_decide_(std::move(on_decide))
{
}

void ProjectConfigDialog::Open(const std::string &workdir, unsigned found_bits)
{
    workdir_ = workdir;
    selection_ = ProjectConfigSelection(found_bits);
    open_ = true;
}

void ProjectConfigDialog::Close()
{
    open_ = false;
}

bool ProjectConfigDialog::OnEvent(::ftxui::Event event)
{
    if (!open_)
        return false;
    using ::ftxui::Event;
    if (event == Event::ArrowUp || event == Event::Character('k'))
    {
        selection_.Move(-1);
        return true;
    }
    if (event == Event::ArrowDown || event == Event::Character('j'))
    {
        selection_.Move(1);
        return true;
    }
    if (event == Event::Return || event == Event::Character(' '))
    {
        const int c = selection_.cursor();
        size_t found_rows = 0;
        for (unsigned bit : kOrder)
            if (selection_.found() & bit)
                found_rows++;
        const bool confirm = (c == (int)found_rows + 1);
        const bool cancel = (c == (int)found_rows + 2 || event == Event::Escape);
        if (cancel)
        {
            if (on_decide_)
                on_decide_(0);
            Close();
            return true;
        }
        if (confirm)
        {
            if (on_decide_)
                on_decide_(selection_.checked());
            Close();
            return true;
        }
        selection_.Activate();
        return true;
    }
    if (event == Event::Escape)
    {
        if (on_decide_)
            on_decide_(0);
        Close();
        return true;
    }
    return false;
}

/* One selectable row, styled exactly like the /connect wizard's RowElement: the cursor is a
 * background fill, the check mark shows the choice. Keeping them identical is the point -- this
 * dialog must read as the same family of modal as /connect. */
static ::ftxui::Element ConfigRow(const std::string &label, bool selected, bool ticked)
{
    using namespace ::ftxui;
    const auto &pal = style::palette();
    auto row = text((ticked ? "\u2713 " : "  ") + label);
    return selected ? (row | bold | bgcolor(pal.accent) | color(pal.dialog_bg)) : (row | color(pal.text));
}

::ftxui::Element ProjectConfigDialog::Draw(const Frame &)
{
    using namespace ::ftxui;
    const auto &pal = style::palette();

    Elements rows;
    /* Header mirrors SetupDialog: a bold accented title on the left, a dim hint on the right. */
    rows.push_back(hbox({text("  Project MCP") | bold | color(pal.accent), filler(),
                         text("session opt-in ") | color(pal.text_dim)}));
    rows.push_back(separator() | color(pal.line_dim) | bgcolor(pal.dialog_bg));
    rows.push_back(text("  Project config detected in:") | color(pal.text));
    rows.push_back(text("  " + workdir_) | color(pal.accent));
    rows.push_back(text("  Select the MCP configs to load:") | color(pal.text_dim));

    int cursor = selection_.cursor();
    size_t row_index = 0;
    for (unsigned bit : kOrder)
    {
        if (!(selection_.found() & bit))
            continue;
        rows.push_back(ConfigRow(ToolName(bit), cursor == (int)row_index, selection_.checked() & bit));
        row_index++;
    }
    const int select_all_cursor = (int)row_index;
    rows.push_back(ConfigRow("Select all / Deselect all", cursor == select_all_cursor, selection_.all_checked()));
    rows.push_back(separator() | color(pal.line_dim) | bgcolor(pal.dialog_bg));
    /* Footer: the same key-hint line the wizard shows, plus which action the cursor is on. */
    const char *hint = (cursor == (int)row_index + 1)   ? "Enter load  |  Up/Down move  |  Esc cancel"
                       : (cursor == (int)row_index + 2) ? "Enter cancel  |  Up/Down move  |  Esc cancel"
                                                        : "Enter toggle  |  Up/Down move  |  Esc cancel";
    rows.push_back(hbox({filler(), text(std::string(hint) + " ") | color(pal.text_dim)}));

    return vbox(std::move(rows)) | size(WIDTH, EQUAL, kContentWidth) | borderStyled(BorderStyle::EMPTY) |
           bgcolor(pal.dialog_bg);
}

} // namespace edc::ui
