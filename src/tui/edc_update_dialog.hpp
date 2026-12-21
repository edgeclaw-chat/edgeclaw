#pragma once

#include "edc_widget.hpp"

#include "ftxui/component/component_base.hpp"

#include <functional>
#include <string>

namespace edc::ui
{

class UpdateDialog : public Widget
{
  public:
    enum class State
    {
        CONFIRM = 0,
        RUNNING,
        DONE,
        FAILED,
        UNAVAILABLE,
    };

    using StartFn = std::function<void(const std::string &tag)>;
    using HintFn = std::function<std::string()>;
    using CancelFn = std::function<void()>;

    UpdateDialog(StartFn on_start, HintFn on_hint, CancelFn on_cancel);

    void Open(const std::string &tag, bool can_upgrade);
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

    State state() const
    {
        return state_;
    }

    void OnResult(bool ok, const std::string &detail);

    bool OnEvent(::ftxui::Event event) override;

  protected:
    ::ftxui::Element Draw(const Frame &frame) override;

  private:
    ::ftxui::Element ButtonsElement() const;
    void Begin();

    StartFn on_start_;
    HintFn on_hint_;
    CancelFn on_cancel_;

    bool open_ = false;
    State state_ = State::CONFIRM;
    std::string tag_;
    std::string detail_;
    int button_ = 0;
};

}
