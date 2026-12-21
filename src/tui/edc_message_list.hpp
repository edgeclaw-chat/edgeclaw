#pragma once

#include "edc_message.hpp"
#include "edc_widget.hpp"
#include "ftxui/component/component_base.hpp"
#include "ftxui/screen/box.hpp"
#include <cstddef>
#include <functional>
#include <memory>
#include <vector>

namespace edc
{

class MessageListNode;

class MessageList : public ::ftxui::ComponentBase, public ui::IScrollAnchor, public ui::IScrollTopReached
{
  public:
    MessageList() = default;
    MessageList(MessageList const &) = delete;
    MessageList &operator=(MessageList const &) = delete;

    void AddMessage(std::shared_ptr<Message> message);

    void SetReachedTopCallback(std::function<void()> cb);

    void OnScrollPastTop() override;

    void PrependMessages(std::vector<std::shared_ptr<Message>> messages);

    void ShiftAnchorForPrepend(size_t count);

    void Clear();
    bool Empty() const
    {
        return items_.empty();
    }

    size_t LiveCount() const
    {
        return items_.size();
    }

    bool HasPendingWork() const
    {
        return stale_count_ > 0 || geometry_settle_;
    }

    bool TopIsBackfilled() const;

    void OnFrameBegin() override;
    int TakeOffsetAdjustment() override;

    bool OnEvent(ftxui::Event event) override;
    ftxui::Element OnRender() override;

  private:
    friend class MessageListNode;

    static constexpr int kUnmeasured = -1;
    static constexpr int kMeasureHeight = 1 << 20;

    struct Hit
    {
        size_t index;
        ::ftxui::Box box;
    };

    std::vector<std::shared_ptr<Message>> items_;
    std::vector<int> heights_;
    std::vector<bool> stale_;
    int stale_count_ = 0;
    std::vector<int> prefix_;
    int total_ = 0;
    int measured_width_ = 0;
    std::vector<Hit> hits_;

    size_t visible_first_ = 0;
    size_t visible_last_ = 0;
    bool visible_known_ = false;

    size_t prepended_count_ = 0;

    bool geometry_settle_ = false;

    size_t anchor_index_ = 0;
    int anchor_prefix_ = 0;
    bool anchor_known_ = false;

    int catch_up_budget_ = 0;
    bool width_moved_this_frame_ = false;

    std::vector<size_t> highlighted_;

    std::function<void()> reached_top_cb_;

    int MeasureItem(size_t index, int width);
    void MeasureAt(size_t index, int width);
    int EnsureItemMeasured(size_t index, int width);
    bool EnsureMeasured(int width);
    void InvalidateHeight(size_t index);
    void Rebuild();
    size_t FirstVisible(int row) const;
};

}
