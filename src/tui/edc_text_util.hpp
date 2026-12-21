#pragma once

#include <ftxui/screen/string.hpp>
#include <string>
#include <utility>
#include <vector>

namespace edc
{

inline std::string TruncateUtf8(const std::string &s, size_t max_codepoints)
{
    if (s.empty())
        return s;

    size_t byte_pos = 0;
    size_t count = 0;
    while (byte_pos < s.size() && count < max_codepoints)
    {
        const unsigned char c = static_cast<unsigned char>(s[byte_pos]);
        size_t len = 1;
        if (c >= 0xF0)
            len = 4;
        else if (c >= 0xE0)
            len = 3;
        else if (c >= 0xC0)
            len = 2;

        if (byte_pos + len > s.size())
            break;

        byte_pos += len;
        count++;
    }

    if (byte_pos >= s.size())
        return s;

    return s.substr(0, byte_pos) + "…";
}

inline int StringWidth(const std::string &s)
{
    return ::ftxui::string_width(s);
}

inline std::string TruncateToWidth(const std::string &s, int max_cells)
{
    if (max_cells <= 0)
        return std::string();
    if (StringWidth(s) <= max_cells)
        return s;

    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    int used = 0;
    while (i < s.size())
    {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        size_t len = 1;
        if (c >= 0xF0)
            len = 4;
        else if (c >= 0xE0)
            len = 3;
        else if (c >= 0xC0)
            len = 2;

        if (i + len > s.size())
            break;

        const int w = StringWidth(s.substr(i, len));
        if (used + w > max_cells - 1)
            break;

        out.append(s, i, len);
        used += w;
        i += len;
    }
    out += "…";
    return out;
}

inline size_t Utf8SeqLen(unsigned char c)
{
    if (c >= 0xF0)
        return 4;
    if (c >= 0xE0)
        return 3;
    if (c >= 0xC0)
        return 2;
    return 1;
}

inline std::vector<std::string> WrapToWidth(const std::string &s, int max_cells)
{
    std::vector<std::string> lines;
    if (max_cells <= 0 || s.empty())
        return lines;

    std::vector<std::string> words;
    std::string word;
    size_t i = 0;
    while (i < s.size())
    {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v')
        {
            if (!word.empty())
            {
                words.push_back(std::move(word));
                word.clear();
            }
            ++i;
            continue;
        }
        size_t len = Utf8SeqLen(c);
        if (i + len > s.size())
            len = s.size() - i;
        word.append(s, i, len);
        i += len;
    }
    if (!word.empty())
        words.push_back(std::move(word));
    if (words.empty())
        return lines;

    std::vector<std::string> segs;
    segs.reserve(words.size());
    for (const std::string &w : words)
    {
        if (StringWidth(w) <= max_cells)
        {
            segs.push_back(w);
            continue;
        }
        std::string chunk;
        int used = 0;
        size_t k = 0;
        while (k < w.size())
        {
            const unsigned char c = static_cast<unsigned char>(w[k]);
            size_t len = Utf8SeqLen(c);
            if (k + len > w.size())
                len = w.size() - k;
            const std::string piece = w.substr(k, len);
            const int cw = StringWidth(piece);
            if (cw > max_cells)
            {
                if (!chunk.empty())
                {
                    segs.push_back(std::move(chunk));
                    chunk.clear();
                    used = 0;
                }
                segs.push_back(piece);
                k += len;
                continue;
            }
            if (used + cw > max_cells)
            {
                segs.push_back(std::move(chunk));
                chunk.clear();
                used = 0;
            }
            chunk.append(piece);
            used += cw;
            k += len;
        }
        if (!chunk.empty())
            segs.push_back(std::move(chunk));
    }

    std::string line;
    int lw = 0;
    for (const std::string &seg : segs)
    {
        const int sw = StringWidth(seg);
        if (lw == 0)
        {
            line = seg;
            lw = sw;
            continue;
        }
        if (lw + 1 + sw <= max_cells)
        {
            line += ' ';
            line += seg;
            lw += 1 + sw;
        }
        else
        {
            lines.push_back(std::move(line));
            line = seg;
            lw = sw;
        }
    }
    if (!line.empty())
        lines.push_back(std::move(line));
    return lines;
}

inline std::vector<std::pair<int, int>> VisualWrapRows(const std::string &s, int max_cells)
{
    std::vector<std::pair<int, int>> rows;
    if (max_cells <= 0)
    {
        if (!s.empty())
            rows.push_back({0, static_cast<int>(s.size())});
        return rows;
    }

    const int n = static_cast<int>(s.size());
    int seg = 0;
    while (seg < n)
    {
        int width = 0;
        int last_space = -1;
        int j = seg;
        int row_end = n;
        bool skip_space = false;
        while (j < n)
        {
            const unsigned char c = static_cast<unsigned char>(s[j]);
            size_t len = Utf8SeqLen(c);
            if (j + static_cast<int>(len) > n)
                len = static_cast<size_t>(n - j);
            const int w = StringWidth(s.substr(j, len));
            if (w > max_cells)
            {
                if (width == 0)
                {
                    row_end = j + static_cast<int>(len);
                }
                else
                {
                    row_end = j;
                }
                break;
            }
            if (width + w > max_cells)
            {
                if (c == ' ' && width == max_cells)
                {
                    row_end = j;
                    skip_space = true;
                }
                else if (last_space != -1)
                {
                    row_end = last_space + 1;
                }
                else
                {
                    row_end = j;
                }
                break;
            }
            width += w;
            if (c == ' ')
                last_space = j;
            j += static_cast<int>(len);
        }
        if (row_end > seg)
        {
            rows.push_back({seg, row_end});
            seg = row_end + (skip_space ? 1 : 0);
        }
        else
        {
            rows.push_back({seg, j});
            seg = j > seg ? j : seg + 1;
        }
    }
    return rows;
}

inline std::vector<std::string> VisualWrapLines(const std::string &s, int max_cells)
{
    std::vector<std::string> rows;
    size_t start = 0;
    while (true)
    {
        const size_t nl = s.find('\n', start);
        const std::string line = (nl == std::string::npos) ? s.substr(start) : s.substr(start, nl - start);
        const std::vector<std::pair<int, int>> spans = VisualWrapRows(line, max_cells);
        if (spans.empty())
            rows.emplace_back();
        else
            for (const std::pair<int, int> &span : spans)
                rows.push_back(line.substr(span.first, span.second - span.first));

        if (nl == std::string::npos)
            break;
        start = nl + 1;
    }

    if (rows.size() > 1 && rows.back().empty())
        rows.pop_back();
    if (rows.empty())
        rows.emplace_back();
    return rows;
}

}
