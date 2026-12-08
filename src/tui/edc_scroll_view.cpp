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

/* Map a row inside the viewport to an absolute scroll offset for a drag on the
 * right-edge indicator column. The mapping is deliberately linear with exact
 * ends -- the top viewport row is offset 0 and the bottom row is MaxScroll --
 * rather than a copy of ftxui's thumb geometry: vscroll_indicator places its
 * thumb with a quadratic size and leaves slack at both ends, so reproducing it
 * would mean a click on the last row stopped a few lines short of the newest
 * message. Ends that land exactly on the ends are what makes dragging the thumb
 * down reliably return the reader to the tail. Returns -1 when no indicator is
 * drawn (the content fits in the viewport). */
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

// Shifts its child up by the view's offset and clips it to the box it was given, so
// the content can be taller than the space on screen. Three hooks have to move
// together: ComputeRequirement stops asking for the content's full height (or the
// parent sizes us to it and pushes our siblings off screen), SetBox lays the child
// out at that full height shifted by the offset (the child never learns it was
// scrolled), and Render narrows the stencil (or the rows pushed past the viewport
// would still be drawn over our siblings).
class ScrollNode : public ::ftxui::Node
{
  public:
    ScrollNode(::ftxui::Element child, std::shared_ptr<ScrollState> state, ScrollMode mode,
               ui::IScrollAnchor *anchor)
        : Node({std::move(child)}), state_(std::move(state)), mode_(mode), anchor_(anchor)
    {
        // This node is rebuilt every frame, so it is the only place that can tell
        // the content a frame began (the content budgets its lazy re-measure per
        // frame, and SetBox alone runs several times within one).
        if (anchor_)
            anchor_->OnFrameBegin();
    }

    void ComputeRequirement() override
    {
        Node::ComputeRequirement();
        requirement_ = children_[0]->requirement();

        if (mode_ == ScrollMode::kFitContent)
        {
            // Report the content's natural height (no zero-minimum, no grow):
            // the view claims exactly as much as its content when the column
            // has room. When the siblings below leave less, the vbox shrinks
            // this (flex_shrink_y = 1) before touching them, and the view
            // scrolls the overflow inside the smaller viewport.
            requirement_.flex_shrink_y = 1;
            return;
        }

        // Stop asking the parent for the content's full height: we render
        // whatever height we are handed and scroll the remainder.
        requirement_.min_y = 0;
        requirement_.flex_grow_y = 1;
        requirement_.flex_shrink_y = 1;
    }

    void SetBox(::ftxui::Box box) override
    {
        Node::SetBox(box);

        const int viewport = box.y_max - box.y_min + 1;
        state_->viewport_height = viewport;

        // Scroll anchoring: since we last positioned the content it may have
        // re-measured rows above the viewport, which moves every row below them --
        // including the ones on screen. Move the offset first, then position.
        ApplyAnchor();

        // Layout the content at the offset we currently own. This is a
        // provisional pass: ftxui iterates the layout several times per frame
        // and the content height is only final once those iterations finish,
        // so the authoritative clamp happens in Render() below.
        const int content = std::max(state_->content_height, viewport);

        ::ftxui::Box child = box;
        child.y_min = box.y_min - state_->offset;
        child.y_max = child.y_min + content - 1;
        children_[0]->SetBox(child);
    }

    void Render(::ftxui::Screen &screen) override
    {
        // Layout has settled: children_[0]'s requirement now carries the height the
        // content was really laid out at, so commit it and clamp once against that
        // final height. Clamping inside SetBox would lock the reader to whichever
        // transient height a mid-iteration pass reported -- wrapping text reports
        // several while its flexbox converges, and the smallest would reset the
        // offset every frame.
        //
        // Anchor and clamp settle together, so this is a small fixed point: moving
        // the offset can pull new rows into the viewport, whose re-measure can ask
        // for another move. It converges in one or two passes (and the next frame
        // would finish it regardless).
        const int viewport = state_->viewport_height;
        int content = viewport;
        for (int pass = 0; pass < 3; pass++)
        {
            content = std::max(children_[0]->requirement().min_y, viewport);
            state_->content_height = content;
            state_->ClampForLayout();

            // The provisional SetBox passes ran against the previous frame's
            // committed height and offset, so re-lay the content out against the
            // committed values. This guarantees the drawing always matches the
            // geometry the clamp decided (growing content while sticky, shrinking
            // content, or the transient heights seen earlier in this frame).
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
    // Ask the content for a scroll-anchoring correction and apply it. True when
    // the offset moved, i.e. the layout has to be redone at the new offset.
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

} // namespace

ScrollView::ScrollView(::ftxui::Component content, ScrollOptions options, ::ftxui::Component pinned)
    : content_(std::move(content)), pinned_(std::move(pinned)), options_(std::move(options))
{
    Add(content_);
    if (pinned_)
        Add(pinned_);
    // A chat log opens pinned to its tail; a sidebar section opens at its top
    // (the active task) and never auto-follows refreshes.
    state_->stick_to_bottom = options_.follow_tail;
    state_->follow_tail = options_.follow_tail;
    // A content whose own geometry can change under the viewport (the chat log
    // re-measures rows lazily) anchors the scroll position; a plain content (the
    // sidebar's renderers) does not.
    anchor_ = dynamic_cast<ui::IScrollAnchor *>(content_.get());
    top_reached_ = dynamic_cast<ui::IScrollTopReached *>(content_.get());
}

bool ScrollView::Scroll(int delta)
{
    const bool moved = state_->ScrollBy(delta);
    /* An upward scroll that cannot move (already at the top) is the reader
     * asking for older history. Call the content once per such gesture -- not
     * from Render(), where a page load would change geometry and re-fire forever.
     * Downward / successful scrolls never trigger it. */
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

        /* The right-edge indicator is a real control: a press on its column
         * grabs the thumb, a drag repositions it, and the release ends the
         * gesture. This runs BEFORE the content's own hit-testing -- the column
         * belongs to the indicator, not to a bubble behind it -- and the grab
         * is checked against the full scroll range (content fits => no thumb).
         * Once a drag starts, Moved events anywhere in the view keep steering
         * the thumb (terminals report them with the left button still held). */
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
                /* Dragging the thumb to the top is the gesture equivalent of
                 * wheel-scrolling past the head: ask the content for older
                 * history. Once per gesture, not per Moved event (a single drag
                 * is dozens of events) -- the window's in-flight/rate guards
                 * still apply, exactly as on the wheel path. */
                if (state_->offset == 0 && !indicator_top_reached_)
                {
                    indicator_top_reached_ = true;
                    if (top_reached_)
                        top_reached_->OnScrollPastTop();
                }
                return true;
            }
            if (indicator_dragging_)
                return true; // swallow other buttons mid-drag
        }

        // The pinned header owns its own clicks (it folds the section) and the
        // content owns its (a collapsible entry toggles on press), so both get
        // first refusal before the wheel becomes a scroll.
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
            // At an end Scroll() reports unhandled, the contract the arrow keys
            // below rely on. Claiming it would not save a repaint: ftxui
            // invalidates the frame before OnEvent is called.
            return Scroll(-kWheelStep);
        }

        if (event.mouse().button == ::ftxui::Mouse::WheelDown)
        {
            return Scroll(kWheelStep);
        }

        return false;
    }

    // Report unhandled when the view cannot move any further, so arrow keys
    // still let an enclosing container hand focus to a sibling.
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
    // vscroll_indicator sits inside the scroll node so it sees the full content
    // height as its box and the visible window as the stencil, which is what it
    // measures the thumb against; outside, the two would be equal and it would draw
    // nothing. Sidebar sections turn it off: it permanently reserves a column, and
    // two stacked sections would end up with different row widths.
    auto content = content_->Render();
    if (options_.show_indicator)
        content = std::move(content) | ::ftxui::vscroll_indicator;

    ::ftxui::Element scrollable = std::make_shared<ScrollNode>(std::move(content), state_, options_.mode, anchor_);

    if (!pinned_)
        return std::move(scrollable) | ::ftxui::reflect(box_);

    // The pinned part is outside the viewport: it keeps its own height and the scroll
    // node takes what is left. reflect() stays on the whole block, so a wheel over the
    // heading is still a wheel over this view.
    //
    // yflex_shrink is restated deliberately: a vbox does not propagate its children's
    // flex flags (see VBox::ComputeRequirement), so without it the section would hold on
    // to its full height and push the Todo section out of the pane.
    return ::ftxui::vbox({
               pinned_->Render(),
               std::move(scrollable),
           }) |
           ::ftxui::yflex_shrink | ::ftxui::reflect(box_);
}

} // namespace edc
