#pragma once

#include "edc_chat_transcript.hpp"
#include "edc_message.hpp"
#include "ftxui/component/event.hpp"
#include "ftxui/screen/box.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace edc
{

enum class ChatBubbleSource : uint8_t
{
    kMemory = 0,
    kDatabase = 1,
};

struct ChatBubbleRef
{
    int64_t seq = 0;
    std::string line;
    uint32_t mem_index = 0;
    ChatBubbleSource source = ChatBubbleSource::kMemory;
    uint8_t kind = 0;
    uint8_t render_pref = 0;
    uint32_t task_id_len = 0;
    uint32_t header_len = 0;
    uint32_t content_len = 0;
    std::string task_id;
    uint16_t est_lines = 1;
    bool expanded = false;
    int16_t measured_h = -1;
    uint32_t measured_w = 0;
};

enum class ChatBubbleKind : uint8_t
{
    kUser = 0,
    kTool,
    kThought,
    kReply,
    kSys,
};

size_t BuildChatBubbleRefsFromPage(const int64_t *seqs, const char *const *lines, size_t n,
                                   std::vector<ChatBubbleRef> *out);

class LazyBubble : public Message
{
  public:
    LazyBubble(class MessageWindow *window, size_t index, std::string task_id);

    ::ftxui::Element OnRender() override;
    bool OnEvent(::ftxui::Event event) override;
    void SetRenderWidth(int cols) override;
    int CachedHeight(int width) const override;
    void CacheHeight(int height, int width) override;

  private:
    class MessageWindow *window_;
    size_t index_;
    ::ftxui::Box hit_box_;
};

class MessageWindow
{
  public:
    static constexpr size_t kMaxLive = 200;

    MessageWindow();
    explicit MessageWindow(std::vector<ChatBubbleRef> *refs);

    size_t LiveCount() const
    {
        return live_.size();
    }
    size_t RefCount() const
    {
        return refs_ ? refs_->size() : 0;
    }
    bool Empty() const
    {
        return !refs_ || refs_->empty();
    }

    size_t AddMemoryBubble(const ChatTranscriptEntry &entry);
    std::shared_ptr<Message> Proxy(size_t index);

    ChatBubbleRef *Ref(size_t index);
    const ChatBubbleRef *Ref(size_t index) const;

    size_t SetWindow(size_t first, size_t last, size_t prefetch);

    bool Fields(size_t index, std::string *kind, int *render_pref, std::string *task_id,
                std::string *header, std::string *content, std::string *highlight_lang);

    std::shared_ptr<Message> Get(size_t index);

    void Evict(size_t index);
    void Clear();

    bool Has(size_t index) const
    {
        return live_.find(index) != live_.end();
    }
    size_t first() const
    {
        return first_;
    }
    size_t last() const
    {
        return last_;
    }

  private:
    std::vector<ChatBubbleRef> *refs_owned_ = nullptr;
    std::vector<ChatBubbleRef> *refs_ = nullptr;
    std::vector<ChatTranscriptEntry> memory_;
    std::unordered_map<size_t, std::shared_ptr<Message>> live_;
    size_t first_ = 0;
    size_t last_ = 0;
};

}
