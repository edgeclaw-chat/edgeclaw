#pragma once

#include "edc_app_facade.hpp"
#include "edc_chat_model.hpp"
#include "edc_domain.hpp"
#include "edc_session_model.hpp"
#include "edc_task_snapshot.hpp"

#include <string>

namespace edc::control
{

class IChannelHost
{
  public:
    virtual ~IChannelHost() = default;

    virtual bool InHistoryView() const = 0;

    virtual bool PresentChat(const port::ChatMessageEvent &event, const std::string &kind_str) = 0;

    virtual void LoadSessionTranscript(const std::string &session_id) = 0;

    virtual void RefreshSessionTabs()
    {
    }

    virtual void RequestSessionTabs()
    {
    }

    virtual void SetTaskTree(const TaskSnapshot &snap) = 0;
    virtual void SyncWorking(const TaskSnapshot &snap) = 0;
    virtual void SetTodos(const TaskSnapshot &snap) = 0;
    virtual void PresentHistory(const std::string &payload) = 0;
    virtual void PresentMessagePayload(const std::string &mid, const std::string &payload_json) = 0;
    virtual void ApplyChatBubblePage(const std::string &session_id, const std::string &payload)
    {
        (void)session_id;
        (void)payload;
    }
    virtual void RequestTaskSnapshot() = 0;
    virtual void RequestFrame() = 0;
};

class ChannelDispatcher : public port::IChannelSink
{
  public:
    ChannelDispatcher(model::ChatModel &chat, model::SessionModel &session, IChannelHost &host,
                      const domain::SnapshotClaimPolicy &claim = domain::SnapshotClaimPolicy::Default(),
                      const domain::OutputRoutingPolicy &route = domain::OutputRoutingPolicy::Default());

    void OnChatMessage(const port::ChatMessageEvent &event) override;
    void OnTaskSnapshot(const std::string &json) override;
    void OnTreeChanged(const std::string &session_id, const std::string &reason) override;
    void OnTaskHistory(const std::string &payload) override;
    void OnChatBubblePage(const std::string &session_id, const std::string &payload_json) override;
    void OnSessionTabs(const std::string &payload_json) override;
    void OnMessagePayload(const std::string &mid, const std::string &payload_json) override;

  private:
    model::ChatModel &chat_;
    model::SessionModel &session_;
    IChannelHost &host_;
    const domain::SnapshotClaimPolicy &claim_;
    const domain::OutputRoutingPolicy &route_;
};

}
