#include "edc_message_list.hpp"

#include "ftxui/component/event.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/dom/node.hpp"
#include "ftxui/dom/requirement.hpp"
#include "ftxui/dom/selection.hpp"
#include "ftxui/screen/screen.hpp"

#include <algorithm>

namespace edc
{

namespace
{
constexpr int kLayoutIterationCap = 20;

constexpr int kCatchUpItems = 64;

constexpr size_t kFirstFrameKeep = 200;
}

class MessageListNode : public ::ftxui::Node
{
  public:
    explicit MessageListNode(MessageList &list) : list_(list)
    {
    }

    void ComputeRequirement() override
    {
        requirement_.min_x = 0;
        requirement_.min_y = list_.total_;
        requirement_.flex_grow_y = 1;
        requirement_.flex_shrink_y = 1;
        remeasured_ = false;

        for (size_t index : list_.highlighted_)
        {
            if (index < list_.items_.size())
                list_.items_[index]->Render()->ComputeRequirement();
        }
        list_.highlighted_.clear();
    }

    void SetBox(::ftxui::Box box) override
    {
        Node::SetBox(box);

        const int width = box.x_max - box.x_min + 1;
        if (width <= 0)
            return;

        remeasured_ = list_.EnsureMeasured(width);

        requirement_.min_y = list_.total_;
    }

    void Check(Status *status) override
    {
        status->need_iteration |= remeasured_;
    }

    void Render(::ftxui::Screen &screen) override
    {
        list_.hits_.clear();

        const ::ftxui::Box &stencil = screen.stencil;
        if (list_.items_.empty() || stencil.IsEmpty())
            return;

        const int first_row = stencil.y_min - box_.y_min;
        const int last_row = stencil.y_max - box_.y_min;
        const int width = box_.x_max - box_.x_min + 1;

        const size_t first = list_.FirstVisible(first_row);
        size_t last = first;
        bool any = false;

        for (size_t i = first; i < list_.items_.size(); i++)
        {
            if (list_.prefix_[i] > last_row)
                break;

            any = true;
            last = i;

            const int height = list_.EnsureItemMeasured(i, width);

            ::ftxui::Box item = box_;
            item.y_min = box_.y_min + list_.prefix_[i];
            item.y_max = item.y_min + height - 1;

            ::ftxui::Element element = list_.items_[i]->Render();
            element->SetBox(item);
            element->Render(screen);

            const ::ftxui::Box visible = ::ftxui::Box::Intersection(item, stencil);
            if (!visible.IsEmpty())
                list_.hits_.push_back({i, visible});
        }

        if (any)
        {
            list_.visible_first_ = first;
            list_.visible_last_ = last;
            list_.visible_known_ = true;
            list_.anchor_index_ = first;
            list_.anchor_prefix_ = list_.prefix_[first];
            list_.anchor_known_ = true;
        }
    }

    void Select(::ftxui::Selection &selection) override
    {
        if (list_.items_.empty())
            return;

        const ::ftxui::Box &sel = selection.GetBox();
        if (::ftxui::Box::Intersection(sel, box_).IsEmpty())
            return;

        const int first_row = sel.y_min - box_.y_min;
        const int last_row = sel.y_max - box_.y_min;

        for (size_t i = list_.FirstVisible(first_row); i < list_.items_.size(); i++)
        {
            if (list_.prefix_[i] > last_row)
                break;

            ::ftxui::Box item = box_;
            item.y_min = box_.y_min + list_.prefix_[i];
            item.y_max = item.y_min + list_.heights_[i] - 1;

            ::ftxui::Element element = list_.items_[i]->Render();
            element->SetBox(item);
            element->Select(selection);
            list_.highlighted_.push_back(i);
        }
    }

  private:
    MessageList &list_;
    bool remeasured_ = false;
};

void MessageList::SetReachedTopCallback(std::function<void()> cb)
{
    reached_top_cb_ = std::move(cb);
}

void MessageList::OnScrollPastTop()
{
    if (reached_top_cb_)
        reached_top_cb_();
}

void MessageList::AddMessage(std::shared_ptr<Message> message)
{
    if (!message)
        return;
    items_.push_back(std::move(message));
    heights_.push_back(kUnmeasured);
    stale_.push_back(false);
    if (prefix_.empty())
        prefix_.push_back(0);
    prefix_.push_back(total_);
}

void MessageList::PrependMessages(std::vector<std::shared_ptr<Message>> messages)
{
    messages.erase(std::remove(messages.begin(), messages.end(), nullptr), messages.end());
    if (messages.empty())
        return;

    const size_t count = messages.size();
    items_.insert(items_.begin(), std::make_move_iterator(messages.begin()), std::make_move_iterator(messages.end()));
    heights_.insert(heights_.begin(), count, kUnmeasured);
    stale_.insert(stale_.begin(), count, false);

    if (visible_known_)
    {
        visible_first_ += count;
        visible_last_ += count;
    }
    if (anchor_known_)
        anchor_index_ += count;

    for (Hit &hit : hits_)
        hit.index += count;
    for (size_t &index : highlighted_)
        index += count;

    prepended_count_ += count;
    Rebuild();
}

void MessageList::ShiftAnchorForPrepend(size_t count)
{
    if (count == 0 || count >= items_.size())
        return;
    anchor_index_ = count;
    anchor_prefix_ = count < prefix_.size() ? prefix_[count] : 0;
    anchor_known_ = true;
    prepended_count_ += count;
    if (visible_known_)
    {
        visible_first_ += count;
        visible_last_ += count;
    }
    for (Hit &hit : hits_)
        hit.index += count;
    for (size_t &index : highlighted_)
        index += count;
}

bool MessageList::TopIsBackfilled() const
{
    return visible_known_ && prepended_count_ > 0 && visible_first_ < prepended_count_;
}

void MessageList::Clear()
{
    items_.clear();
    heights_.clear();
    stale_.clear();
    stale_count_ = 0;
    prefix_.clear();
    total_ = 0;
    hits_.clear();
    visible_first_ = 0;
    visible_last_ = 0;
    visible_known_ = false;
    prepended_count_ = 0;
    geometry_settle_ = false;
    anchor_index_ = 0;
    anchor_prefix_ = 0;
    anchor_known_ = false;
    catch_up_budget_ = 0;
    width_moved_this_frame_ = false;
}

int MessageList::MeasureItem(size_t index, int width)
{
    items_[index]->SetRenderWidth(width);

    ::ftxui::Element element = items_[index]->Render();

    ::ftxui::Box box;
    box.x_min = 0;
    box.x_max = std::max(0, width - 1);
    box.y_min = 0;
    box.y_max = kMeasureHeight;

    ::ftxui::Node::Status status;
    element->Check(&status);
    while (status.need_iteration && status.iteration < kLayoutIterationCap)
    {
        element->ComputeRequirement();
        element->SetBox(box);
        status.need_iteration = false;
        status.iteration++;
        element->Check(&status);
    }

    return std::max(1, element->requirement().min_y);
}

void MessageList::MeasureAt(size_t index, int width)
{
    if (stale_[index])
    {
        stale_[index] = false;
        stale_count_--;
    }
    const int h = MeasureItem(index, width);
    heights_[index] = h;
    items_[index]->CacheHeight(h, width);
}

void MessageList::OnFrameBegin()
{
    catch_up_budget_ = kCatchUpItems;
    width_moved_this_frame_ = false;

    if (visible_known_ && !items_.empty())
    {
        constexpr size_t kMargin = 100;
        const size_t keep_first = visible_first_ > kMargin ? visible_first_ - kMargin : 0;
        const size_t keep_last = std::min(items_.size(), visible_last_ + kMargin + 1);
        for (size_t i = 0; i < items_.size(); i++)
        {
            if (i >= keep_first && i < keep_last)
                continue;
            items_[i]->ClearCachedTree();
        }
    }
}

int MessageList::TakeOffsetAdjustment()
{
    if (!anchor_known_ || anchor_index_ >= prefix_.size())
        return 0;

    const int adjust = prefix_[anchor_index_] - anchor_prefix_;
    anchor_prefix_ = prefix_[anchor_index_];
    return adjust;
}

int MessageList::EnsureItemMeasured(size_t index, int width)
{
    if (!items_[index]->HasCachedTree())
    {
        MeasureItem(index, width);
        return heights_[index];
    }
    if (heights_[index] == kUnmeasured || stale_[index])
    {
        MeasureAt(index, width);
        Rebuild();
        geometry_settle_ = true;
    }
    return heights_[index];
}

bool MessageList::EnsureMeasured(int width)
{
    if (width <= 0 || items_.empty())
        return false;

    bool measured = false;
    const bool width_changed = (width != measured_width_);

    if (width_changed)
    {
        measured_width_ = width;
        measured = true;
        width_moved_this_frame_ = true;
        for (size_t i = 0; i < heights_.size(); i++)
        {
            if (heights_[i] != kUnmeasured && !stale_[i])
            {
                stale_[i] = true;
                stale_count_++;
            }
        }
    }

    if (visible_known_)
    {
        for (size_t i = visible_first_; i <= visible_last_ && i < items_.size(); i++)
        {
            if (heights_[i] == kUnmeasured || stale_[i])
            {
                MeasureAt(i, width);
                measured = true;
            }
        }
    }

    const size_t keep_from = items_.size() > kFirstFrameKeep ? items_.size() - kFirstFrameKeep : 0;
    for (size_t i = 0; i < items_.size(); i++)
    {
        if (heights_[i] == kUnmeasured)
        {
            const int cached = items_[i]->CachedHeight(width);
            if (cached > 0)
                heights_[i] = cached;
            else
                MeasureAt(i, width);
            measured = true;
            if (i < keep_from)
                items_[i]->ClearCachedTree();
        }
    }

    if (!width_moved_this_frame_ && catch_up_budget_ > 0 && stale_count_ > 0)
    {
        for (size_t i = 0; i < items_.size() && catch_up_budget_ > 0; i++)
        {
            if (!stale_[i])
                continue;
            MeasureAt(i, width);
            catch_up_budget_--;
            measured = true;
        }
    }

    if (geometry_settle_)
    {
        geometry_settle_ = false;
        measured = true;
    }

    if (measured)
        Rebuild();
    return measured;
}

void MessageList::InvalidateHeight(size_t index)
{
    if (index >= heights_.size() || heights_[index] == kUnmeasured)
        return;
    if (stale_[index])
    {
        stale_[index] = false;
        stale_count_--;
    }
    if (index < items_.size())
        items_[index]->CacheHeight(-1, 0);
    heights_[index] = kUnmeasured;
    Rebuild();
}

void MessageList::Rebuild()
{
    prefix_.assign(items_.size() + 1, 0);

    int total = 0;
    for (size_t i = 0; i < items_.size(); i++)
    {
        prefix_[i] = total;
        if (heights_[i] > 0)
            total += heights_[i] + Message::kSpacingRows;
    }
    prefix_[items_.size()] = total;
    total_ = total;
}

size_t MessageList::FirstVisible(int row) const
{
    size_t lo = 0;
    size_t hi = items_.size();
    while (lo < hi)
    {
        const size_t mid = lo + (hi - lo) / 2;
        if (prefix_[mid] + std::max(0, heights_[mid]) + Message::kSpacingRows <= row)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

bool MessageList::OnEvent(ftxui::Event event)
{
    if (!event.is_mouse() || hits_.empty())
        return false;

    for (const Hit &hit : hits_)
    {
        if (!hit.box.Contain(event.mouse().x, event.mouse().y))
            continue;

        if (items_[hit.index]->OnEvent(event))
        {
            InvalidateHeight(hit.index);
            return true;
        }
        return false;
    }
    return false;
}

::ftxui::Element MessageList::OnRender()
{
    return std::make_shared<MessageListNode>(*this);
}

}
