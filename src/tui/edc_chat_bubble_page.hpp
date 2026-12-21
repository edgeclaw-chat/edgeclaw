#pragma once

struct edc_chat_bubble_row;

#include <cstdint>
#include <string>
#include <vector>

namespace edc
{

struct ChatBubblePageRequest
{
    std::string session_id;
    int64_t before_seq = 0;
    int limit = 200;
};

struct ChatBubbleRow
{
    int64_t seq = 0;
    std::string kind;
    int render_pref = 0;
    std::string task_id;
    std::string header;
    std::string content;
    std::string highlight_lang;
};

struct ChatBubblePageReply
{
    std::string session_id;
    int64_t before_seq = 0;
    std::vector<ChatBubbleRow> rows;
    bool has_more = false;
};

std::string EncodeChatBubblePageRequest(const ChatBubblePageRequest &request);
bool DecodeChatBubblePageRequest(const char *json, ChatBubblePageRequest *out);

std::string EncodeChatBubblePageReply(const char *session_id, int64_t before_seq,
                                      const char *const *lines, const int64_t *seqs,
                                      int n, bool has_more);
bool DecodeChatBubblePageReply(const char *header, const char *json, ChatBubblePageReply *out);

}
