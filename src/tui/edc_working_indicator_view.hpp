#pragma once

// Animated row: WorkingIndicatorView.
//
// The row that replaces the footer while a foreground task runs: a block bar that
// sweeps back and forth, with the brightness inside the lit run flowing along the
// direction of travel. It used to be a free function WorkingIndicatorElement()
// plus a pile of constants in an anonymous namespace; now it is a component that
// holds an injected clock, counts from Restart(), and draws the current duration
// in Draw(). The old free function remains as a thin delegate.
//
// It replaces the footer, so its height is always one row and its cell count is
// fixed (independent of width), and the layout does not jump when it swaps in.

#include "edc_ports.hpp"
#include "edc_widget.hpp"

#include <ftxui/dom/elements.hpp>

#include <functional>
#include <memory>
#include <string>

namespace edc::ui
{

// The animated "working" row. |clock| is the injected time source; nullptr falls
// back to SystemClock::Shared().
class WorkingIndicatorView : public Widget
{
  public:
    explicit WorkingIndicatorView(std::shared_ptr<const port::IClock> clock = nullptr);

    // Start counting from "now" (called when the foreground process turns busy).
    void Restart();

    // Stop counting (called when the process is no longer busy).
    void Stop();

    // A transient hint shown between the elapsed label and the right-hand stop hint
    // (e.g. "Ctrl+C again to quit"). Empty hides it.
    void SetHint(std::string hint);

    // Optional content rendered at the right end of the row (e.g. the status-bar nerd icons
    // that this row otherwise hides while a task runs). Empty means no right-hand content.
    void SetRight(std::function<::ftxui::Element()> right);

    // True while counting from the last Restart().
    bool Running() const
    {
        return running_;
    }

    // Milliseconds since the last Restart(); 0 when not running.
    long long ElapsedMs() const;

    // Pure render of the frame at |elapsed_ms|: stateless, so tests and stateless
    // callers can draw a given moment without an instance.
    static ::ftxui::Element ElementAt(long long elapsed_ms);

    // The row's elapsed label: "0s" / "45s" / "3m12s" / "1h02m". Pure, so it is
    // unit-testable without a clock.
    static std::string ElapsedLabel(long long elapsed_ms);

  protected:
    ::ftxui::Element Draw(const Frame &frame) override;

  private:
    std::shared_ptr<const port::IClock> clock_;
    port::IClock::TimePoint started_{};
    bool running_ = false;
    std::string hint_;
    std::function<::ftxui::Element()> right_;
};

} // namespace edc::ui

namespace edc
{
// Old entry point (kept): equivalent to WorkingIndicatorView::ElementAt.
::ftxui::Element WorkingIndicatorElement(long long elapsed_ms);
} // namespace edc
