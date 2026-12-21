#pragma once

#include "edc_chat_model.hpp"
#include "edc_message.hpp"
#include "edc_message_list.hpp"
#include "edc_scroll_view.hpp"
#include "ftxui/component/component_base.hpp"
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>

namespace edc
{

class ChatWidget : public ::ftxui::ComponentBase
{
  public:
    ChatWidget();
    explicit ChatWidget(std::shared_ptr<model::ChatModel> model);
    ~ChatWidget() override;

    ChatWidget(ChatWidget const &) = delete;
    ChatWidget &operator=(ChatWidget const &) = delete;

    void AddMessage(std::shared_ptr<Message> message);
    void Clear();
    void SetFilter(std::shared_ptr<const std::set<std::string>> allowed, std::string label = "");
    void SetTaskInputs(std::shared_ptr<const std::map<std::string, std::string>> inputs);

    const std::shared_ptr<model::ChatModel> &model() const
    {
        return model_;
    }

    bool OnEvent(ftxui::Event) override;
    ftxui::Element OnRender() override;

    bool NeedsRemeasure() const;

    size_t LiveCount() const;

    bool Scroll(int delta);
    bool ScrollToTop();
    bool ScrollToBottom();

    bool StickingToBottom() const;

    const std::shared_ptr<ScrollView> &scrollView() const
    {
        return scroll_view_;
    }

    bool IsIndicatorDragging() const
    {
        return scroll_view_->IsIndicatorDragging();
    }

    void SetReachedTopCallback(std::function<void()> cb);

  private:
    void OnModelChanged(const model::ChatModel::Change &change);

    std::shared_ptr<model::ChatModel> model_;
    int subscription_ = -1;

    std::shared_ptr<MessageList> list_;
    std::shared_ptr<ScrollView> scroll_view_;
};

}
