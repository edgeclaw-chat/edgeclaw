#pragma once

#include "edc_ports.hpp"
#include "edc_widget.hpp"

#include <ftxui/dom/elements.hpp>

#include <functional>
#include <memory>
#include <string>

namespace edc::ui
{

class WorkingIndicatorView : public Widget
{
  public:
    explicit WorkingIndicatorView(std::shared_ptr<const port::IClock> clock = nullptr);

    void Restart();

    void Stop();

    void SetHint(std::string hint);

    void SetRight(std::function<::ftxui::Element()> right);

    bool Running() const
    {
        return running_;
    }

    long long ElapsedMs() const;

    static ::ftxui::Element ElementAt(long long elapsed_ms);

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

}

namespace edc
{
::ftxui::Element WorkingIndicatorElement(long long elapsed_ms);
}
