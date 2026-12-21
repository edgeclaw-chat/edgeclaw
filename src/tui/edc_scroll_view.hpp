#pragma once

#include "edc_widget.hpp"
#include "ftxui/component/component_base.hpp"
#include "ftxui/screen/box.hpp"
#include <algorithm>
#include <memory>

namespace edc
{

struct ScrollState
{
    int offset = 0;
    bool stick_to_bottom = true;
    bool follow_tail = true;

    int content_height = 0;
    int viewport_height = 0;

    int MaxScroll() const
    {
        return std::max(0, content_height - viewport_height);
    }

    void ClampForLayout()
    {
        offset = (follow_tail && stick_to_bottom) ? MaxScroll() : std::max(0, std::min(offset, MaxScroll()));
    }

    bool ScrollBy(int delta)
    {
        return MoveTo(offset + delta);
    }

    bool ScrollToTop()
    {
        return MoveTo(0);
    }

    bool ScrollToBottom()
    {
        return MoveTo(MaxScroll());
    }

    bool MoveToOffset(int target)
    {
        return MoveTo(target);
    }

  private:
    bool MoveTo(int target)
    {
        const int before = offset;
        offset = std::max(0, std::min(target, MaxScroll()));
        stick_to_bottom = follow_tail && offset >= MaxScroll();
        return offset != before;
    }
};

enum class ScrollMode
{
    kFill,

    kFitContent,
};

struct ScrollOptions
{
    ScrollMode mode = ScrollMode::kFill;
    bool show_indicator = true;
    bool follow_tail = true;
    bool focusable = true;
};

class ScrollView : public ::ftxui::ComponentBase, public ui::IScrollable
{
  public:
    explicit ScrollView(::ftxui::Component content, ScrollOptions options = {}, ::ftxui::Component pinned = nullptr);
    ScrollView(ScrollView const &) = delete;
    ScrollView &operator=(ScrollView const &) = delete;

    bool OnEvent(::ftxui::Event) override;
    ::ftxui::Element OnRender() override;

    bool Focusable() const override
    {
        return options_.focusable;
    }

    bool Scroll(int delta) override;
    bool ScrollToTop() override;
    bool ScrollToBottom() override;

    bool StickingToBottom() const
    {
        return state_->stick_to_bottom;
    }

    int ViewportHeight() const
    {
        return state_->viewport_height;
    }

    int Offset() const
    {
        return state_->offset;
    }

    bool IsIndicatorDragging() const
    {
        return indicator_dragging_;
    }

    const ::ftxui::Box &ViewportBox() const
    {
        return box_;
    }

  private:
    ::ftxui::Component content_;
    ::ftxui::Component pinned_;
    ScrollOptions options_;
    std::shared_ptr<ScrollState> state_ = std::make_shared<ScrollState>();
    ui::IScrollAnchor *anchor_ = nullptr;
    ui::IScrollTopReached *top_reached_ = nullptr;
    ::ftxui::Box box_;

    bool indicator_dragging_ = false;
    bool indicator_top_reached_ = false;
};

}
