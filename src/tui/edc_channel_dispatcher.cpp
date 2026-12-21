#include "edc_channel_dispatcher.hpp"

#include "edc_token_style.hpp"

#include <cJSON.h>

#include <map>
#include <memory>
#include <utility>

namespace edc::control
{

namespace
{

constexpr char kTodoToolHeader[] = "todowrite";

std::shared_ptr<const std::map<std::string, std::string>> TaskInputsOf(const TaskSnapshot &snap)
{
    auto inputs = std::make_shared<std::map<std::string, std::string>>();
    for (const TaskGroup &g : snap.groups)
        for (const TaskInfo &t : g.tasks)
            if (!t.input.empty())
            {
                (*inputs)[t.task_id] = FoldPastedText(t.input, t.payload);
            }
    return inputs;
}

const char *TagOf(port::ChatKind kind)
{
    switch (kind)
    {
    case port::ChatKind::User:
        return "user";
    case port::ChatKind::Tool:
        return "tool";
    case port::ChatKind::Thought:
        return "thought";
    case port::ChatKind::Reply:
        return "reply";
    case port::ChatKind::System:
        break;
    }
    return "sys";
}

}

ChannelDispatcher::ChannelDispatcher(model::ChatModel &chat, model::SessionModel &session, IChannelHost &host,
                                     const domain::SnapshotClaimPolicy &claim,
                                     const domain::OutputRoutingPolicy &route)
    : chat_(chat), session_(session), host_(host), claim_(claim), route_(route)
{
}

void ChannelDispatcher::OnSessionTabs(const std::string &payload_json)
{
    std::vector<model::SessionTab> tabs;
    cJSON *root = cJSON_Parse(payload_json.c_str());
    if (root && cJSON_IsArray(root))
    {
        const int n = cJSON_GetArraySize(root);
        for (int i = 0; i < n; i++)
        {
            const cJSON *item = cJSON_GetArrayItem(root, i);
            if (!cJSON_IsObject(item))
                continue;
            const cJSON *id = cJSON_GetObjectItemCaseSensitive(item, "session_id");
            const cJSON *name = cJSON_GetObjectItemCaseSensitive(item, "name");
            const cJSON *active = cJSON_GetObjectItemCaseSensitive(item, "is_active");
            const cJSON *busy = cJSON_GetObjectItemCaseSensitive(item, "busy");
            if (!cJSON_IsString(id) || !id->valuestring)
                continue;
            model::SessionTab tab;
            tab.id = id->valuestring;
            tab.name = cJSON_IsString(name) && name->valuestring ? name->valuestring : "";
            tab.active = cJSON_IsBool(active) && cJSON_IsTrue(active);
            tab.busy = cJSON_IsBool(busy) && cJSON_IsTrue(busy);
            tabs.push_back(std::move(tab));
        }
    }
    cJSON_Delete(root);
    session_.set_tabs(std::move(tabs));
    host_.RefreshSessionTabs();
}

void ChannelDispatcher::OnMessagePayload(const std::string &mid, const std::string &payload_json)
{
    host_.PresentMessagePayload(mid, payload_json);
}

void ChannelDispatcher::OnTaskHistory(const std::string &payload)
{
    host_.PresentHistory(payload);
}

void ChannelDispatcher::OnChatBubblePage(const std::string &session_id, const std::string &payload_json)
{
    host_.ApplyChatBubblePage(session_id, payload_json);
}

void ChannelDispatcher::OnTreeChanged(const std::string &session_id, const std::string &reason)
{
    const bool tab_relevant = reason == "sessions" || reason == "active" || reason == "task" ||
                              reason == "state" || reason == "complete" || reason == "foreground" ||
                              reason == "todo" || reason == "system-task";
    if (tab_relevant)
        host_.RequestSessionTabs();

    if (!claim_.WantsPull(session_id, reason, session_.displayed_id()))
        return;
    if (reason == "active" && session_id != session_.displayed_id())
        host_.LoadSessionTranscript(session_id);
    host_.RequestTaskSnapshot();
}

void ChannelDispatcher::OnTaskSnapshot(const std::string &json)
{
    TaskSnapshot snap;
    if (!ParseTaskSnapshot(json, &snap) || !claim_.Claims(snap, session_.displayed_id()))
        return;

    if (!session_.adopted())
        host_.LoadSessionTranscript(snap.session_id);
    session_.set_workdir(snap.workdir);

    chat_.SetTaskInputs(TaskInputsOf(snap));

    host_.SetTaskTree(snap);
    host_.SyncWorking(snap);
    host_.SetTodos(snap);

    host_.RequestFrame();
}

void ChannelDispatcher::OnChatMessage(const port::ChatMessageEvent &event)
{

    if (route_.Route(event.session_id, event.from_active_task, session_.displayed_id(),
                     event.interface_feedback) == domain::OutputRoute::Silent)
        return;

    if (event.kind == port::ChatKind::Tool && event.header == kTodoToolHeader)
        return;

    const std::string kind_str = TagOf(event.kind);

    if (!host_.PresentChat(event, kind_str))
        return;

    host_.RequestTaskSnapshot();
    host_.RequestFrame();
}

}
