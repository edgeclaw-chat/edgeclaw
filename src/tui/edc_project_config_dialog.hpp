#pragma once

// View + selection logic: the "project configuration detected" dialog.
//
// When a session is created in a workdir carrying third-party agent config, the user is offered
// one checkbox per tool plus a select-all toggle. This file holds BOTH the pure selection state
// (testable without a terminal) and the ftxui Widget that draws it. Loading/parsing never happens
// here -- the host acts on Confirm() with the chosen tool bits.

#include "edc_widget.hpp" /* ui::Widget */

#include "ftxui/component/component_base.hpp"

#include <functional>
#include <string>

namespace edc::ui
{

/* Pure selection state for the dialog: which tools were found, which are checked, the focus
 * cursor, and the select-all toggle. No UI dependency, so the interaction rules are pin-downable
 * by a unit test (default none checked, toggle flips all, confirm returns exactly the checked
 * bits, cancel returns 0). */
class ProjectConfigSelection
{
  public:
    explicit ProjectConfigSelection(unsigned found_bits);

    unsigned found() const
    {
        return found_;
    }
    unsigned checked() const
    {
        return checked_;
    }
    bool all_checked() const;

    /* The rows in display order: the four tool bits lowest-first, only those found. */
    const unsigned *rows(size_t *count) const;

    /* Focus movement over rows plus the two buttons. cursor 0..n-1 are rows, n is Select-all,
     * n+1 is Confirm, n+2 is Cancel. */
    void Move(int delta);
    int cursor() const
    {
        return cursor_;
    }
    int cursor_count() const;

    /* Activate the currently focused control: toggle a row, toggle Select-all, Confirm, Cancel.
     * Returns true if the dialog should close (Confirm/Cancel). */
    bool Activate();

    /* Confirm returns the chosen bits; Cancel/Save returns 0 to mean "load nothing". The host
     * persists the decision (including a full 0 = deny all) on the session. */
    void Toggle(unsigned bit);
    void ToggleAll();

  private:
    unsigned found_;
    unsigned checked_ = 0; /* always a subset of found_ */
    int cursor_ = 0;
};

class ProjectConfigDialog : public Widget
{
  public:
    /* Called once on Confirm with the chosen bits (a subset of the found bits). 0 means load
     * nothing. Called on Cancel too with 0, so the host can persist "deny all". */
    using DecideFn = std::function<void(unsigned chosen)>;

    explicit ProjectConfigDialog(DecideFn on_decide);

    void Open(const std::string &workdir, unsigned found_bits);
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
    DecideFn on_decide_;
    ProjectConfigSelection selection_{0};
    std::string workdir_;
    bool open_ = false;
};

} // namespace edc::ui
