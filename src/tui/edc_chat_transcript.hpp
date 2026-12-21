#ifndef EDC_CHAT_TRANSCRIPT_HPP
#define EDC_CHAT_TRANSCRIPT_HPP

#include <string>

namespace edc
{

struct ChatTranscriptEntry
{
    std::string kind;
    int render_pref = 0;
    std::string task_id;
    std::string header;
    std::string content;
    std::string highlight_lang;
};

std::string EncodeTranscriptLine(const ChatTranscriptEntry &entry);

bool DecodeTranscriptLine(const std::string &line, ChatTranscriptEntry *out);

}

#endif
