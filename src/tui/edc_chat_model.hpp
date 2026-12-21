#pragma once

#include "edc_chat_window.hpp"
#include "edc_message.hpp"

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace edc::model
{

class ChatModel
{
  public:
    struct Change
    {
        std::shared_ptr<Message> appended;
        size_t prepended_count = 0;
    };
    using Listener = std::function<void(const Change &)>;

    int Subscribe(Listener listener);
    void Unsubscribe(int id);

    void AddMessage(std::shared_ptr<Message> message);

    void Clear();

    bool LoadFromPage(const std::string &session_id, const std::string &payload);

    bool ApplyOlderPage(const std::string &session_id, const std::string &payload);

    int64_t oldest_seq() const;
    bool has_more() const { return has_more_; }
    const std::string &session_id() const { return session_id_; }

    void SetWindow(size_t first, size_t last, size_t prefetch);

    size_t LiveCount() const;

    size_t CachedTreeCount() const;
    size_t size() const
    {
        return all_.size();
    }

    void SetFilter(std::shared_ptr<const std::set<std::string>> allowed, std::string label = "");

    void SetTaskInputs(std::shared_ptr<const std::map<std::string, std::string>> inputs);

    std::shared_ptr<const std::set<std::string>> filter() const
    {
        return filter_;
    }
    const std::string &filter_label() const
    {
        return filter_label_;
    }
    bool has_filter() const
    {
        return filter_ != nullptr;
    }

    const std::vector<std::shared_ptr<Message>> &visible() const
    {
        return visible_;
    }
    bool empty() const
    {
        return visible_.empty();
    }

  private:
    bool Visible(const Message &message) const;
    void Rebuild();
    void Notify(const Change &change);

    std::unique_ptr<std::vector<ChatBubbleRef>> refs_holder_;
    std::unique_ptr<MessageWindow> window_;

    std::vector<std::shared_ptr<Message>> all_;
    std::vector<std::shared_ptr<Message>> visible_;
    std::shared_ptr<const std::map<std::string, std::string>> task_inputs_;
    std::set<std::string> input_shown_;
    std::shared_ptr<const std::set<std::string>> filter_;
    std::string filter_label_;

    std::string session_id_;
    int64_t oldest_seq_ = 0;
    bool has_more_ = false;

    std::map<int, Listener> listeners_;
    int next_id_ = 0;
};

}
