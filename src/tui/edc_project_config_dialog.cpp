#include "edc_project_config_dialog.hpp"

#include "edc_style.hpp"

#include "ftxui/component/component.hpp"
#include "ftxui/component/component_options.hpp"
#include "ftxui/component/event.hpp"
#include "ftxui/dom/elements.hpp"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace edc::ui
{

namespace
{

/* Flat, borderless checkbox styling in the /connect wizard's visual language: a U+2713 tick for
 * checked, and the focused row painted as an accent background fill (not a font colour), exactly
 * like SetupDialog::RowElement. */
::ftxui::Element FlatCheckbox(const ::ftxui::EntryState &s)
{
    using namespace ::ftxui;
    const auto &pal = style::palette();
    auto row = text(std::string(s.state ? "\xE2\x9C\x93 " : "  ") + s.label);
    return s.focused ? (row | bold | bgcolor(pal.accent) | color(pal.dialog_bg)) : (row | color(pal.text));
}

/* Flat button: no border (unlike ButtonOption::Simple's borderLight); the focused one becomes an
 * accent chip. */
::ftxui::Element FlatButton(const ::ftxui::EntryState &s)
{
    using namespace ::ftxui;
    const auto &pal = style::palette();
    /* The pair is centred as a group: Load carries the left pad, Cancel is tight behind it.
     * Padding is a SEPARATE element so the focus highlight covers only the label, not the
     * leading blank run (otherwise the whole left half of the panel lights up). */
    const std::string pad = (s.label == "Load") ? "                       " : "  ";
    auto label = text(" " + s.label + " ");
    label = s.focused ? (label | bold | bgcolor(pal.accent) | color(pal.dialog_bg))
                      : (label | color(pal.text));
    return hbox({text(pad), label});
}

} // namespace

ProjectConfigDialog::ProjectConfigDialog(DecideFn on_decide) : on_decide_(std::move(on_decide))
{
}

void ProjectConfigDialog::RebuildControls()
{
    using namespace ::ftxui;
    checkboxes_.clear();
    checked_.clear();
    for (size_t i = 0; i < findings_.size(); i++)
        checked_.push_back(std::make_shared<bool>(false));
    select_all_ = false;
    std::vector<Component> rows;

    /* One native checkbox per discovered server. Its checked state is a Ref<bool> into checked_,
     * and on_change keeps the Select-all box in sync. */
    for (size_t i = 0; i < findings_.size(); i++)
    {
        CheckboxOption opt;
        opt.label = findings_[i].display;
        opt.checked = Ref<bool>(checked_[i].get());
        opt.transform = FlatCheckbox;
        opt.on_change = [this]() {
            select_all_ = std::all_of(checked_.begin(), checked_.end(),
                                      [](const std::shared_ptr<bool> &v) { return *v; });
        };
        checkboxes_.push_back(Checkbox(opt));
        rows.push_back(checkboxes_.back());
    }

    CheckboxOption all_opt;
    all_opt.label = "Select all / Deselect all";
    all_opt.checked = Ref<bool>(&select_all_);
    all_opt.transform = FlatCheckbox;
    all_opt.on_change = [this]() {
        for (auto &v : checked_)
            *v = select_all_;
    };
    select_all_box_ = Checkbox(all_opt);
    rows.push_back(select_all_box_);

    ButtonOption load_opt;
    load_opt.label = "Load";
    load_opt.transform = FlatButton;
    load_opt.on_click = [this]() {
        std::string keys;
        for (size_t i = 0; i < findings_.size(); i++)
            if (*checked_[i])
            {
                if (!keys.empty())
                    keys += ",";
                keys += findings_[i].key;
            }
        if (on_decide_)
            on_decide_(keys);
        Close();
    };
    load_button_ = Button(load_opt);

    ButtonOption cancel_opt;
    cancel_opt.label = "Cancel";
    cancel_opt.transform = FlatButton;
    cancel_opt.on_click = [this]() {
        if (on_decide_)
            on_decide_("");
        Close();
    };
    cancel_button_ = Button(cancel_opt);

    /* The buttons sit side by side, centred (the pad is in FlatButton). A selector-backed
     * Horizontal makes Down land directly on Load (selector 0); Left/Right switch to Cancel. */
    button_selector_ = 0;
    rows.push_back(Container::Horizontal({load_button_, cancel_button_}, &button_selector_));
    container_ = Container::Vertical(std::move(rows));
}

void ProjectConfigDialog::Open(const std::string &workdir, const std::string &findings)
{
    workdir_ = workdir;
    findings_.clear();
    /* findings = newline-separated "key|display-name". */
    size_t start = 0;
    while (start < findings.size())
    {
        size_t end = findings.find('\n', start);
        if (end == std::string::npos)
            end = findings.size();
        const std::string line = findings.substr(start, end - start);
        const size_t bar = line.find('|');
        if (bar != std::string::npos && bar > 0)
            findings_.push_back({line.substr(0, bar), line.substr(bar + 1)});
        start = end + 1;
    }
    if (findings_.empty())
        return; /* nothing to offer */
    RebuildControls();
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
    if (event == Event::Escape)
    {
        if (on_decide_)
            on_decide_("");
        Close();
        return true;
    }
    if (container_)
        return container_->OnEvent(event);
    return false;
}

::ftxui::Element ProjectConfigDialog::Draw(const Frame &)
{
    using namespace ::ftxui;
    const auto &pal = style::palette();

    Elements rows;
    rows.push_back(hbox({text("  Project MCP") | bold | color(pal.accent), filler()}));
    rows.push_back(separator() | color(pal.line_dim) | bgcolor(pal.dialog_bg));
    rows.push_back(text("  Select the MCP servers to load:") | color(pal.text_dim));
    if (container_)
        rows.push_back(container_->Render());

    return vbox(std::move(rows)) | size(WIDTH, EQUAL, kContentWidth) | borderStyled(BorderStyle::EMPTY) |
           bgcolor(pal.dialog_bg);
}

} // namespace edc::ui
