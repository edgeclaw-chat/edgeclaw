#include "edc_scroll_view.hpp"
#include "ftxui/component/component.hpp"
#include "ftxui/component/event.hpp"
#include "ftxui/component/mouse.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/dom/node.hpp"
#include "ftxui/dom/requirement.hpp"
#include "ftxui/screen/screen.hpp"
#include "ftxui/util/autoreset.hpp"
#include <algorithm>

namespace edc
{

namespace
{

constexpr int kWheelStep = 3;

int OffsetFromIndicatorRow(int y, const ::ftxui::Box &box, const ScrollState &state)
{
    const int viewport = state.viewport_height;
    const int max_scroll = state.MaxScroll();
    if (viewport <= 0 || max_scroll <= 0)
        return -1;

    const int row_rel = y - box.y_min;
    const int offset = row_rel * max_scroll / std::max(1, viewport - 1);
    return std::max(0, std::min(offset, max_scroll));
}

class ScrollNode : public ::ftxui::Node
{
  public:
    ScrollNode(::ftxui::Element child, std::shared_ptr<ScrollState> state, ScrollMode mode,
               ui::IScrollAnchor *anchor)
        : Node({std::move(child)}), state_(std::move(state)), mode_(mode), anchor_(anchor)
    {
        if (anchor_)
            anchor_->OnFrameBegin();
    }

    void ComputeRequirement() override
    {
        Node::ComputeRequirement();
        requirement_ = children_[0]->requirement();

        if (mode_ == ScrollMode::kFitContent)
        {
            requirement_.flex_shrink_y = 1;
            return;
        }

        requirement_.min_y = 0;
        requirement_.flex_grow_y = 1;
        requirement_.flex_shrink_y = 1;
    }

    void SetBox(::ftxui::Box box) override
    {
        Node::SetBox(box);

        const int viewport = box.y_max - box.y_min + 1;
        state_->viewport_height = viewport;

        ApplyAnchor();

        const int content = std::max(state_->content_height, viewport);

        ::ftxui::Box child = box;
        child.y_min = box.y_min - state_->offset;
        child.y_max = child.y_min + content - 1;
        children_[0]->SetBox(child);
    }

    void Render(::ftxui::Screen &screen) override
    {
        const int viewport = state_->viewport_height;
        int content = viewport;
        for (int pass = 0; pass < 3; pass++)
        {
            content = std::max(children_[0]->requirement().min_y, viewport);
            state_->content_height = content;
            state_->ClampForLayout();

            ::ftxui::Box child = box_;
            child.y_min = box_.y_min - state_->offset;
            child.y_max = child.y_min + content - 1;
            children_[0]->SetBox(child);

            if (!ApplyAnchor())
                break;
        }

        const ::ftxui::AutoReset<::ftxui::Box> stencil(&screen.stencil,
                                                       ::ftxui::Box::Intersection(box_, screen.stencil));
        children_[0]->Render(screen);
    }

  private:
    bool ApplyAnchor()
    {
        if (!anchor_)
            return false;
        const int adjust = anchor_->TakeOffsetAdjustment();
        if (adjust == 0)
            return false;
        state_->offset = std::max(0, state_->offset + adjust);
        return true;
    }

    std::shared_ptr<ScrollState> state_;
    ScrollMode mode_;
    ui::IScrollAnchor *anchor_ = nullptr;
};

}

ScrollView::ScrollView(::ftxui::Component content, ScrollOptions options, ::ftxui::Component pinned)
    : content_(std::move(content)), pinned_(std::move(pinned)), options_(std::move(options))
{
    Add(content_);
    if (pinned_)
        Add(pinned_);
    state_->stick_to_bottom = options_.follow_tail;
    state_->follow_tail = options_.follow_tail;
    anchor_ = dynamic_cast<ui::IScrollAnchor *>(content_.get());
    top_reached_ = dynamic_cast<ui::IScrollTopReached *>(content_.get());
}

bool ScrollView::Scroll(int delta)
{
    const bool moved = state_->ScrollBy(delta);
    if (!moved && delta < 0 && top_reached_)
        top_reached_->OnScrollPastTop();
    return moved;
}

bool ScrollView::ScrollToTop()
{
    return state_->ScrollToTop();
}

bool ScrollView::ScrollToBottom()
{
    return state_->ScrollToBottom();
}

bool ScrollView::OnEvent(::ftxui::Event event)
{
    if (event.is_mouse())
    {
        const auto &mouse = event.mouse();

        const bool on_indicator_column =
            options_.show_indicator && mouse.x == box_.x_max && state_->MaxScroll() > 0;
        if (indicator_dragging_ || on_indicator_column)
        {
            if (mouse.button == ::ftxui::Mouse::Left &&
                (mouse.motion == ::ftxui::Mouse::Pressed || mouse.motion == ::ftxui::Mouse::Moved ||
                 (indicator_dragging_ && mouse.motion == ::ftxui::Mouse::Released)))
            {
                if (mouse.motion == ::ftxui::Mouse::Pressed)
                {
                    if (!on_indicator_column)
                        return false;
                    indicator_dragging_ = true;
                    indicator_top_reached_ = false;
                }
                else if (mouse.motion == ::ftxui::Mouse::Released)
                {
                    indicator_dragging_ = false;
                }

                const int target = OffsetFromIndicatorRow(mouse.y, box_, *state_);
                if (target >= 0)
                    state_->MoveToOffset(target);
                if (state_->offset == 0 && !indicator_top_reached_)
                {
                    indicator_top_reached_ = true;
                    if (top_reached_)
                        top_reached_->OnScrollPastTop();
                }
                return true;
            }
            if (indicator_dragging_)
                return true;
        }

        if (pinned_ && pinned_->OnEvent(event))
        {
            return true;
        }

        if (content_->OnEvent(event))
        {
            return true;
        }

        if (!box_.Contain(event.mouse().x, event.mouse().y))
        {
            return false;
        }

        if (event.mouse().button == ::ftxui::Mouse::WheelUp)
        {
            return Scroll(-kWheelStep);
        }

        if (event.mouse().button == ::ftxui::Mouse::WheelDown)
        {
            return Scroll(kWheelStep);
        }

        return false;
    }

    if (event == ::ftxui::Event::ArrowUp)
    {
        return Scroll(-1);
    }

    if (event == ::ftxui::Event::ArrowDown)
    {
        return Scroll(1);
    }

    if (event == ::ftxui::Event::PageUp)
    {
        return Scroll(-std::max(1, state_->viewport_height));
    }

    if (event == ::ftxui::Event::PageDown)
    {
        return Scroll(std::max(1, state_->viewport_height));
    }

    if (event == ::ftxui::Event::Home)
    {
        return ScrollToTop();
    }

    if (event == ::ftxui::Event::End)
    {
        return ScrollToBottom();
    }

    return content_->OnEvent(event);
}

::ftxui::Element ScrollView::OnRender()
{
    auto content = content_->Render();
    if (options_.show_indicator)
        content = std::move(content) | ::ftxui::vscroll_indicator;

    ::ftxui::Element scrollable = std::make_shared<ScrollNode>(std::move(content), state_, options_.mode, anchor_);

    if (!pinned_)
        return std::move(scrollable) | ::ftxui::reflect(box_);

    return ::ftxui::vbox({
               pinned_->Render(),
               std::move(scrollable),
           }) |
           ::ftxui::yflex_shrink | ::ftxui::reflect(box_);
}

}
