#pragma once

// View: the "project configuration detected" dialog.
//
// When a session is created in a workdir carrying third-party agent config, the user is offered
// one native ftxui Checkbox per discovered MCP server (plus a select-all checkbox) and Load /
// Cancel buttons. The checkboxes and buttons are real ftxui components, so mouse clicks and
// keyboard focus work; their transform renders them FLAT in the same visual language as the
// /connect wizard (no borders, accent background for the focused row, U+2713 ticks).
//
// This dialog never parses or connects anything: |findings| already names the servers, and the
// host acts on Confirm() with the chosen keys.

#include "edc_widget.hpp" /* ui::Widget (Template Method base) */

#include "ftxui/component/component.hpp" // ftxui::Component
#include "ftxui/component/component_base.hpp"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace edc::ui
{

class ProjectConfigDialog : public Widget
{
  public:
    /* Called once on Confirm with the chosen "tool/name" keys (a comma-separated list; empty
     * means load none). Called on Cancel too with "", so the host persists "deny all". */
    using DecideFn = std::function<void(const std::string &keys)>;

    explicit ProjectConfigDialog(DecideFn on_decide);

    /* |findings| is newline-separated "key|display-name" lines (from edc_app_offer_project_config). */
    void Open(const std::string &workdir, const std::string &findings);
    void Close();
    bool IsOpen() const
    {
        return open_;
    }

    static constexpr int kContentWidth = 64;
    static constexpr int PanelWidth()
    {
        return kContentWidth + 2;
    }

    bool OnEvent(::ftxui::Event event) override;

  protected:
    ::ftxui::Element Draw(const Frame &frame) override;

  private:
    struct Finding
    {
        std::string key;
        std::string display;
    };

    void RebuildControls();

    DecideFn on_decide_;
    std::string workdir_;
    std::vector<Finding> findings_;
    /* Native controls. Each bool is heap-held so CheckboxOption::checked (Ref<bool>) can point
     * at it stably; std::vector<bool> returns proxies and cannot yield a bool*. */
    std::vector<std::shared_ptr<bool>> checked_;
    bool select_all_ = false;
    ::ftxui::Component container_;
    std::vector<::ftxui::Component> checkboxes_;
    ::ftxui::Component select_all_box_;
    ::ftxui::Component load_button_;
    ::ftxui::Component cancel_button_;
    int button_selector_ = 0; /* 0 = Load, 1 = Cancel; the button row's Horizontal selector */
    bool open_ = false;
};

} // namespace edc::ui
