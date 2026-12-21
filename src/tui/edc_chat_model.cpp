#include "edc_chat_model.hpp"
#include "edc_chat_bubble_page.hpp"
#include "edc_chat_transcript.hpp"

#include <algorithm>
#include <ctime>
#include <utility>

#include "edc_api.h"

namespace
{
constexpr size_t kPrimeWindow = 40;
}

namespace edc::model
{

int ChatModel::Subscribe(Listener listener)
{
    const int id = next_id_++;
    listeners_[id] = std::move(listener);
    return id;
}

void ChatModel::Unsubscribe(int id)
{
    listeners_.erase(id);
}

bool ChatModel::Visible(const Message &message) const
{
    if (!filter_)
        return true;
    return filter_->find(message.TaskId()) != filter_->end();
}

void ChatModel::AddMessage(std::shared_ptr<Message> message)
{
    if (!message)
        return;
    if (!window_)
        window_ = std::make_unique<MessageWindow>();

    ChatTranscriptEntry entry;
    entry.kind = message->KindName();
    entry.render_pref = message->RenderPref();
    entry.task_id = message->TaskId();
    entry.header = message->Header();
    entry.content = message->Content();
    entry.highlight_lang = message->HighlightLang();
    const size_t index = window_->AddMemoryBubble(entry);

    std::shared_ptr<Message> proxy = window_->Proxy(index);
    all_.push_back(proxy);
    if (Visible(*proxy))
    {
        visible_.push_back(proxy);
        Notify(Change{proxy});
    }
}

void ChatModel::Clear()
{
    all_.clear();
    visible_.clear();
    input_shown_.clear();
    window_.reset();
    refs_holder_.reset();
    Notify(Change{});
}

bool ChatModel::LoadFromPage(const std::string &session_id, const std::string &payload)
{
    ChatBubblePageReply reply;
    if (!DecodeChatBubblePageReply(session_id.c_str(), payload.c_str(), &reply))
        return false;
    if (!reply.session_id.empty() && reply.session_id != session_id)
        return false;

    refs_holder_ = std::make_unique<std::vector<ChatBubbleRef>>();
    std::vector<std::string> line_storage;
    std::vector<const char *> lines;
    std::vector<int64_t> seqs;
    line_storage.reserve(reply.rows.size());
    lines.reserve(reply.rows.size());
    seqs.reserve(reply.rows.size());
    for (const auto &row : reply.rows)
    {
        ChatTranscriptEntry e;
        e.kind = row.kind; e.render_pref = row.render_pref; e.task_id = row.task_id;
        e.header = row.header; e.content = row.content; e.highlight_lang = row.highlight_lang;
        line_storage.push_back(EncodeTranscriptLine(e));
        seqs.push_back(row.seq);
    }
    for (const auto &s : line_storage)
        lines.push_back(s.c_str());
    BuildChatBubbleRefsFromPage(seqs.data(), lines.data(), lines.size(), refs_holder_.get());
    window_ = std::make_unique<MessageWindow>(refs_holder_.get());

    all_.clear();
    all_.reserve(window_->RefCount());
    for (size_t i = 0; i < window_->RefCount(); i++)
        all_.push_back(window_->Proxy(i));

    session_id_ = session_id;
    has_more_ = reply.has_more;
    oldest_seq_ = all_.empty() ? 0 : (*refs_holder_)[0].seq;
    const size_t n = all_.size();
    window_->SetWindow(n > kPrimeWindow ? n - kPrimeWindow : 0, n, /*prefetch=*/40);
    Rebuild();
    Notify(Change{});
    return true;
}

bool ChatModel::ApplyOlderPage(const std::string &session_id, const std::string &payload)
{
    ChatBubblePageReply reply;
    if (!DecodeChatBubblePageReply(session_id.c_str(), payload.c_str(), &reply))
        return false;
    if (reply.session_id != session_id || reply.session_id != session_id_ || reply.rows.empty() ||
        !refs_holder_ || !window_)
        return false;
    if (reply.before_seq <= 0 || reply.before_seq != oldest_seq_)
        return false;

    std::vector<ChatBubbleRef> older;
    std::vector<std::string> line_storage;
    std::vector<const char *> lines;
    std::vector<int64_t> seqs;
    for (const auto &row : reply.rows)
    {
        ChatTranscriptEntry e;
        e.kind = row.kind; e.render_pref = row.render_pref; e.task_id = row.task_id;
        e.header = row.header; e.content = row.content; e.highlight_lang = row.highlight_lang;
        line_storage.push_back(EncodeTranscriptLine(e));
        seqs.push_back(row.seq);
    }
    for (const auto &s : line_storage)
        lines.push_back(s.c_str());
    BuildChatBubbleRefsFromPage(seqs.data(), lines.data(), lines.size(), &older);
    if (older.empty())
        return false;

    refs_holder_->insert(refs_holder_->begin(), older.begin(), older.end());
    window_->Clear();
    all_.clear();
    all_.reserve(window_->RefCount());
    for (size_t i = 0; i < window_->RefCount(); i++)
        all_.push_back(window_->Proxy(i));

    oldest_seq_ = (*refs_holder_)[0].seq;
    has_more_ = reply.has_more;
    const size_t visible_before = visible_.size();
    Rebuild();
    const size_t prepended_visible = visible_.size() > visible_before ? visible_.size() - visible_before : 0;
    Change change;
    change.prepended_count = prepended_visible;
    Notify(change);
    return true;
}

int64_t ChatModel::oldest_seq() const
{
    return oldest_seq_;
}

void ChatModel::SetWindow(size_t first, size_t last, size_t prefetch)
{
    if (window_)
        window_->SetWindow(first, last, prefetch);
}

size_t ChatModel::LiveCount() const
{
    return window_ ? window_->LiveCount() : 0;
}

size_t ChatModel::CachedTreeCount() const
{
    size_t n = 0;
    for (const std::shared_ptr<Message> &message : all_)
        if (message && message->HasCachedTree())
            n++;
    return n;
}
void ChatModel::SetFilter(std::shared_ptr<const std::set<std::string>> allowed, std::string label)
{
    filter_ = std::move(allowed);
    filter_label_ = std::move(label);
    Rebuild();
    Notify(Change{});
}

void ChatModel::SetTaskInputs(std::shared_ptr<const std::map<std::string, std::string>> inputs)
{
    task_inputs_ = std::move(inputs);
    if (filter_)
    {
        Rebuild();
        Notify(Change{});
    }
}

void ChatModel::Rebuild()
{
    visible_.clear();
    input_shown_.clear();
    for (const std::shared_ptr<Message> &message : all_)
    {
        if (!Visible(*message))
            continue;

        const std::string &task_id = message->TaskId();
        if (filter_ && !task_id.empty() && task_inputs_ && input_shown_.insert(task_id).second)
        {
            const auto it = task_inputs_->find(task_id);
            if (it != task_inputs_->end() && !it->second.empty())
                visible_.push_back(std::make_shared<UserMessage>(it->second, ::time(nullptr), task_id));
        }
        visible_.push_back(message);
    }
}

void ChatModel::Notify(const Change &change)
{
    const std::map<int, Listener> listeners = listeners_;
    for (const auto &[id, listener] : listeners)
    {
        (void)id;
        if (listeners_.count(id))
            listener(change);
    }
}

}
