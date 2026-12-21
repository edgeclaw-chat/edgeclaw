#include "edc_chat_widget.hpp"
#include "edc_style.hpp"
#include "ftxui/component/component.hpp"
#include "ftxui/component/event.hpp"
#include "ftxui/dom/elements.hpp"

#include <utility>

namespace edc
{

ChatWidget::ChatWidget() : ChatWidget(std::make_shared<model::ChatModel>())
{
}

ChatWidget::ChatWidget(std::shared_ptr<model::ChatModel> model)
    : model_(model ? std::move(model) : std::make_shared<model::ChatModel>())
{
    list_ = std::make_shared<MessageList>();
    scroll_view_ = std::make_shared<ScrollView>(list_, ScrollOptions{ScrollMode::kFill,   true,
                                                                     /*follow_tail=*/true,
                                                                     /*focusable=*/false});
    Add(scroll_view_);

    subscription_ = model_->Subscribe([this](const model::ChatModel::Change &change) { OnModelChanged(change); });
    OnModelChanged(model::ChatModel::Change{});
}

ChatWidget::~ChatWidget()
{
    if (subscription_ >= 0)
        model_->Unsubscribe(subscription_);
}

void ChatWidget::OnModelChanged(const model::ChatModel::Change &change)
{
    if (change.appended)
    {
        list_->AddMessage(change.appended);
        return;
    }

    list_->Clear();
    for (const std::shared_ptr<Message> &message : model_->visible())
        list_->AddMessage(message);
    if (change.prepended_count)
        list_->ShiftAnchorForPrepend(change.prepended_count);
}

void ChatWidget::AddMessage(std::shared_ptr<Message> message)
{
    model_->AddMessage(std::move(message));
}

void ChatWidget::Clear()
{
    model_->Clear();
}

void ChatWidget::SetFilter(std::shared_ptr<const std::set<std::string>> allowed, std::string label)
{
    model_->SetFilter(std::move(allowed), std::move(label));
}

void ChatWidget::SetTaskInputs(std::shared_ptr<const std::map<std::string, std::string>> inputs)
{
    model_->SetTaskInputs(std::move(inputs));
}

bool ChatWidget::Scroll(int delta)
{
    return scroll_view_->Scroll(delta);
}

bool ChatWidget::NeedsRemeasure() const
{
    return list_ && list_->HasPendingWork();
}

size_t ChatWidget::LiveCount() const
{
    return model_ ? model_->LiveCount() : 0;
}

bool ChatWidget::ScrollToTop()
{
    return scroll_view_->ScrollToTop();
}

bool ChatWidget::ScrollToBottom()
{
    return scroll_view_->ScrollToBottom();
}

bool ChatWidget::StickingToBottom() const
{
    return scroll_view_->StickingToBottom();
}

void ChatWidget::SetReachedTopCallback(std::function<void()> cb)
{
    if (list_)
        list_->SetReachedTopCallback(std::move(cb));
}

bool ChatWidget::OnEvent(::ftxui::Event event)
{
    return scroll_view_->OnEvent(event);
}

::ftxui::Element ChatWidget::OnRender()
{
    if (list_->Empty())
    {
        if (model_->has_filter() && !model_->filter_label().empty())
            return ::ftxui::text("  no messages in " + model_->filter_label()) | ::ftxui::dim |
                   ::ftxui::color(style::palette().text_dim);
        return ::ftxui::filler();
    }

    return scroll_view_->Render();
}

}
