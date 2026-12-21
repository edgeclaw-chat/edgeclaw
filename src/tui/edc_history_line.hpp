#pragma once

#include <string>

namespace edc
{

struct HistoryLine
{
    std::string mid;
    std::string text;
};

std::string EncodeHistoryLine(const std::string &mid, const std::string &text);

HistoryLine DecodeHistoryLine(const std::string &line);

bool LooksLikeMid(const std::string &candidate);

}
