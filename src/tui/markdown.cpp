#include "markdown.hpp"
#include "edc_style.hpp"
#include "edc_syntax.h"
#include "edc_text_util.hpp"

#include <ftxui/dom/table.hpp>
#include <md4c.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace ftxui;

namespace edc
{
namespace
{

struct Style
{
    bool bold = false;
    bool italic = false;
    bool code = false;
    bool strike = false;
    std::string href;
};

struct Builder
{
    virtual ~Builder() = default;
    virtual void AddInline(Element /*e*/)
    {
    }
    virtual void AddBlock(Element /*e*/)
    {
    }
    virtual void BreakInline()
    {
    }
    virtual Element Finish() = 0;
};

struct RootB : Builder
{
    Elements blocks;
    void AddBlock(Element e) override
    {
        blocks.push_back(std::move(e));
    }
    Element Finish() override
    {
        if (blocks.empty())
            return text("");
        return vbox(std::move(blocks));
    }
};

struct ParaB : Builder
{
    Elements words;
    std::vector<Elements> lines;

    void AddInline(Element e) override
    {
        words.push_back(std::move(e));
    }
    void BreakInline() override
    {
        lines.push_back(std::move(words));
        words.clear();
    }
    Element Finish() override
    {
        if (lines.empty())
        {
            if (words.empty())
                return text("");
            return hflow(std::move(words));
        }
        lines.push_back(std::move(words));
        words.clear();
        while (!lines.empty() && lines.back().empty())
            lines.pop_back();
        if (lines.empty())
            return text("");
        Elements rows;
        for (auto &line : lines)
            rows.push_back(hflow(std::move(line)));
        return vbox(std::move(rows));
    }
};

struct HeadingB : ParaB
{
    int level = 1;
    Element Finish() override
    {
        if (!lines.empty())
        {
            Elements all;
            for (auto &line : lines)
                for (auto &w : line)
                    all.push_back(std::move(w));
            for (auto &w : words)
                all.push_back(std::move(w));
            words = std::move(all);
            lines.clear();
        }
        const auto &pal = style::palette();
        Color c;
        switch (level)
        {
        case 1:
            c = pal.md_h1;
            break;
        case 2:
            c = pal.md_h2;
            break;
        case 3:
            c = pal.md_h3;
            break;
        case 4:
            c = pal.md_h4;
            break;
        case 5:
            c = pal.md_h5;
            break;
        default:
            c = pal.md_h6;
            break;
        }
        Elements els;
        if (level == 1)
        {
            els.push_back(text(" ") | bgcolor(pal.md_h1_bg));
            for (auto &w : words)
                els.push_back(std::move(w));
            els.push_back(text(" ") | bgcolor(pal.md_h1_bg));
        }
        else
        {
            els.push_back(text(std::string(level, '#') + " "));
            for (auto &w : words)
                els.push_back(std::move(w));
        }
        words.clear();
        Element head = hflow(std::move(els)) | bold | color(c);
        return vbox({text(""), std::move(head), text("")});
    }
};

struct CodeB : Builder
{
    std::string buf;
    std::string lang;

    void AddText(std::string_view s)
    {
        buf.append(s);
    }

    Element Finish() override
    {
        Element body = HighlightedCode(buf, lang.empty() ? nullptr : lang.c_str(), "  ");
        return vbox({text(""), std::move(body), text("")});
    }
};

struct QuoteB : Builder
{
    Elements children;
    void AddBlock(Element e) override
    {
        children.push_back(std::move(e));
    }
    Element Finish() override
    {
        const auto &pal = style::palette();
        return hbox({
            text("│ ") | color(pal.md_quote),
            vbox(std::move(children)) | flex,
        });
    }
};

struct ListB;

struct LiB : Builder
{
    Elements body;
    std::unique_ptr<ParaB> current_para;
    void AddInline(Element e) override
    {
        if (!current_para)
            current_para = std::make_unique<ParaB>();
        current_para->AddInline(std::move(e));
    }
    void AddBlock(Element e) override
    {
        FlushPara();
        body.push_back(std::move(e));
    }
    void BreakInline() override
    {
        if (!current_para)
            current_para = std::make_unique<ParaB>();
        current_para->BreakInline();
    }
    void FlushPara()
    {
        if (current_para)
        {
            body.push_back(current_para->Finish());
            current_para.reset();
        }
    }
    Element Finish() override
    {
        FlushPara();
        if (body.empty())
            return text("");
        if (body.size() == 1)
            return std::move(body.front());
        return vbox(std::move(body));
    }
};

struct ListB : Builder
{
    bool ordered = false;
    int index = 1;
    Elements items;
    void AddBlock(Element e) override
    {
        std::string bullet = ordered ? (std::to_string(index++) + ". ") : "• ";
        const auto &pal = style::palette();
        items.push_back(hbox({
            text(bullet) | color(pal.md_list),
            std::move(e) | flex,
        }));
    }
    Element Finish() override
    {
        if (items.empty())
            return text("");
        return vbox(std::move(items));
    }
};

Element PadTableCell(Element cell)
{
    auto gap_x = emptyElement() | size(WIDTH, EQUAL, 1);
    return hbox({gap_x, std::move(cell), gap_x});
}

struct TableB : Builder
{
    std::vector<std::vector<Element>> rows;
    std::vector<Element> current_row;
    bool in_head = false;
    int head_end = 0;
    Element Finish() override
    {
        if (rows.empty())
            return text("");
        const auto &pal = style::palette();
        Table t(std::move(rows));
        t.SelectAll().Border(LIGHT, color(pal.md_rule));
        t.SelectAll().DecorateCells(PadTableCell);
        if (head_end > 0)
        {
            t.SelectRow(0).DecorateCells(color(pal.md_table_head));
            t.SelectRow(0).Decorate(bold);
            t.SelectRow(0).SeparatorHorizontal(LIGHT, color(pal.md_table_head));
        }
        return t.Render();
    }
};

struct CellB : ParaB
{
};

struct State
{
    std::vector<std::unique_ptr<Builder>> stack;
    Style style;
    bool h1 = false;
    int wrap_cols = 0;
    Builder &top()
    {
        return *stack.back();
    }

    Element GapSpace()
    {
        if (h1)
            return text(" ") | bgcolor(style::palette().md_h1_bg);
        return text(" ");
    }

    Element StyledWord(std::string s)
    {
        const auto &pal = style::palette();
        const bool state_span = style.code && style::IsTaskStateName(s);
        const ::ftxui::Color state_color = state_span ? style::TaskStateColor(pal, s) : pal.md_code_inline;
        Element e = text(std::move(s));
        if (h1)
            e = e | bgcolor(pal.md_h1_bg);
        else if (style.code)
            e = state_span ? (e | color(state_color) | bold)
                           : (e | color(pal.md_code_inline) | bgcolor(pal.md_code_bg));
        if (style.bold)
            e = e | bold;
        if (style.italic)
            e = e | italic;
        if (style.strike)
            e = e | strikethrough;
        if (!style.href.empty())
            e = e | color(pal.md_link) | underlined | hyperlink(style.href);
        return e;
    }

    void AddWord(const std::string &word)
    {
        if (wrap_cols > 0 && StringWidth(word) > wrap_cols)
        {
            size_t i = 0;
            while (i < word.size())
            {
                size_t len = Utf8SeqLen(static_cast<unsigned char>(word[i]));
                if (i + len > word.size())
                    len = word.size() - i;
                top().AddInline(StyledWord(word.substr(i, len)));
                i += len;
            }
            return;
        }
        top().AddInline(StyledWord(word));
    }
};

int on_enter_block(MD_BLOCKTYPE type, void *det, void *ud)
{
    auto *s = static_cast<State *>(ud);
    switch (type)
    {
    case MD_BLOCK_H: {
        auto h = std::make_unique<HeadingB>();
        h->level = static_cast<MD_BLOCK_H_DETAIL *>(det)->level;
        s->h1 = (h->level == 1);
        s->stack.push_back(std::move(h));
        break;
    }
    case MD_BLOCK_P:
        s->stack.push_back(std::make_unique<ParaB>());
        break;
    case MD_BLOCK_CODE: {
        auto code = std::make_unique<CodeB>();
        const auto *cd = static_cast<const MD_BLOCK_CODE_DETAIL *>(det);
        if (cd && cd->lang.text && cd->lang.size) {
            size_t n = 0;
            while (n < cd->lang.size && !std::isspace(static_cast<unsigned char>(cd->lang.text[n])))
                n++;
            code->lang.assign(cd->lang.text, n);
        }
        s->stack.push_back(std::move(code));
        break;
    }
    case MD_BLOCK_QUOTE:
        s->stack.push_back(std::make_unique<QuoteB>());
        break;
    case MD_BLOCK_UL:
        s->stack.push_back(std::make_unique<ListB>());
        break;
    case MD_BLOCK_OL: {
        auto l = std::make_unique<ListB>();
        l->ordered = true;
        s->stack.push_back(std::move(l));
        break;
    }
    case MD_BLOCK_LI:
        s->stack.push_back(std::make_unique<LiB>());
        break;
    case MD_BLOCK_TABLE:
        s->stack.push_back(std::make_unique<TableB>());
        break;
    case MD_BLOCK_THEAD:
    case MD_BLOCK_TBODY:
        if (auto *t = dynamic_cast<TableB *>(&s->top()))
            t->in_head = true;
        break;
    case MD_BLOCK_TR:
        break;
    case MD_BLOCK_TH:
    case MD_BLOCK_TD:
        s->stack.push_back(std::make_unique<CellB>());
        break;
    case MD_BLOCK_DOC:
        break;
    case MD_BLOCK_HR:
        break;
    default:
        s->stack.push_back(std::make_unique<ParaB>());
        break;
    }
    return 0;
}

int on_leave_block(MD_BLOCKTYPE type, void * /*det*/, void *ud)
{
    auto *s = static_cast<State *>(ud);
    switch (type)
    {
    case MD_BLOCK_H:
        s->h1 = false;
        break;
    case MD_BLOCK_HR:
        s->top().AddBlock(separator() | color(style::palette().md_rule));
        return 0;
    case MD_BLOCK_TR: {
        auto *t = dynamic_cast<TableB *>(&s->top());
        if (t)
        {
            t->rows.push_back(std::move(t->current_row));
            t->current_row.clear();
        }
        return 0;
    }
    case MD_BLOCK_THEAD:
    case MD_BLOCK_TBODY: {
        auto *t = dynamic_cast<TableB *>(&s->top());
        if (t)
        {
            t->in_head = false;
            t->head_end = static_cast<int>(t->rows.size());
        }
        return 0;
    }
    case MD_BLOCK_TH:
    case MD_BLOCK_TD: {
        auto cell = s->stack.back()->Finish();
        s->stack.pop_back();
        if (auto *t = dynamic_cast<TableB *>(&s->top()))
            t->current_row.push_back(std::move(cell));
        return 0;
    }
    default:
        break;
    }
    if (s->stack.size() <= 1)
        return 0;
    auto e = s->stack.back()->Finish();
    s->stack.pop_back();
    s->top().AddBlock(std::move(e));
    return 0;
}

int on_enter_span(MD_SPANTYPE type, void *det, void *ud)
{
    auto *s = static_cast<State *>(ud);
    switch (type)
    {
    case MD_SPAN_STRONG:
        s->style.bold = true;
        break;
    case MD_SPAN_EM:
        s->style.italic = true;
        break;
    case MD_SPAN_CODE:
        s->style.code = true;
        break;
    case MD_SPAN_DEL:
        s->style.strike = true;
        break;
    case MD_SPAN_A: {
        auto *a = static_cast<MD_SPAN_A_DETAIL *>(det);
        if (a->href.text)
            s->style.href.assign(a->href.text, a->href.size);
        break;
    }
    default:
        break;
    }
    return 0;
}

int on_leave_span(MD_SPANTYPE type, void * /*det*/, void *ud)
{
    auto *s = static_cast<State *>(ud);
    switch (type)
    {
    case MD_SPAN_STRONG:
        s->style.bold = false;
        break;
    case MD_SPAN_EM:
        s->style.italic = false;
        break;
    case MD_SPAN_CODE:
        s->style.code = false;
        break;
    case MD_SPAN_DEL:
        s->style.strike = false;
        break;
    case MD_SPAN_A:
        s->style.href.clear();
        break;
    default:
        break;
    }
    return 0;
}

int on_text(MD_TEXTTYPE type, const MD_CHAR *txt, MD_SIZE sz, void *ud)
{
    auto *s = static_cast<State *>(ud);
    std::string_view sv(txt, sz);

    if (auto *cb = dynamic_cast<CodeB *>(&s->top()))
    {
        cb->AddText(sv);
        return 0;
    }

    if (s->style.code)
    {
        s->AddWord(std::string(sv));
        return 0;
    }

    if (type == MD_TEXT_BR)
    {
        s->top().BreakInline();
        return 0;
    }
    if (type == MD_TEXT_SOFTBR)
    {
        s->top().AddInline(s->GapSpace());
        return 0;
    }

    size_t start = 0;
    for (size_t i = 0; i <= sv.size(); ++i)
    {
        if (i == sv.size() || sv[i] == ' ')
        {
            if (i > start)
                s->AddWord(std::string(sv.substr(start, i - start)));
            if (i < sv.size())
                s->top().AddInline(s->GapSpace());
            start = i + 1;
        }
    }
    return 0;
}

}

static std::string EscapeLeadingRefDefinitions(std::string_view md)
{
    std::string out;
    out.reserve(md.size() + 16);
    size_t pos = 0;
    while (pos < md.size())
    {
        const size_t nl = md.find('\n', pos);
        const size_t end = (nl == std::string_view::npos) ? md.size() : nl;
        const std::string_view line = md.substr(pos, end - pos);

        size_t indent = 0;
        while (indent < line.size() && indent < 3 && line[indent] == ' ')
            ++indent;
        bool escape = false;
        if (indent < line.size() && line[indent] == '[')
        {
            const size_t close = line.find("]:", indent + 1);
            if (close != std::string_view::npos && close > indent + 1)
            {
                const std::string_view label = line.substr(indent + 1, close - indent - 1);
                if (label.find('[') == std::string_view::npos && label.find(']') == std::string_view::npos)
                    escape = true;
            }
        }

        if (escape)
        {
            out.append(line.substr(0, indent));
            out += "\\[";
            out.append(line.substr(indent + 1));
        }
        else
        {
            out.append(line);
        }
        if (end < md.size())
            out += '\n';
        pos = end + 1;
    }
    return out;
}

Element RenderMarkdown(std::string_view md, int wrap_cols)
{
    State st;
    st.wrap_cols = wrap_cols;
    st.stack.push_back(std::make_unique<RootB>());

    MD_PARSER parser{};
    parser.abi_version = 0;
    parser.flags = MD_FLAG_TABLES | MD_FLAG_STRIKETHROUGH | MD_FLAG_TASKLISTS | MD_FLAG_PERMISSIVEURLAUTOLINKS |
                   MD_FLAG_PERMISSIVEEMAILAUTOLINKS;
    parser.enter_block = on_enter_block;
    parser.leave_block = on_leave_block;
    parser.enter_span = on_enter_span;
    parser.leave_span = on_leave_span;
    parser.text = on_text;

    const std::string safe = EscapeLeadingRefDefinitions(md);
    int rc = md_parse(safe.data(), static_cast<MD_SIZE>(safe.size()), &parser, &st);
    Element body = (rc != 0) ? text(safe) : st.stack.front()->Finish();

    return body | color(style::palette().text);
}

static bool diff_row_bg(const edc_syntax_result &hl, size_t line_start, size_t line_end,
                        const style::Palette &pal, ::ftxui::Color *out)
{
    for (size_t s = 0; s < hl.count; ++s)
    {
        const edc_syntax_span &sp = hl.spans[s];
        if (sp.group != EDC_SYNTAX_DIFF_PLUS && sp.group != EDC_SYNTAX_DIFF_MINUS)
            continue;
        if (sp.start_byte <= line_start && sp.end_byte >= line_end)
        {
            const bool added = sp.group == EDC_SYNTAX_DIFF_PLUS;
            if (theme::GetColorSupport() == ::ftxui::Terminal::Color::Palette256)
                *out = added ? ::ftxui::Color(::ftxui::Color::Palette256::DarkGreen)
                             : ::ftxui::Color(::ftxui::Color::Palette256::DarkRed);
            else
                *out = added ? pal.diff_add_bg : pal.diff_del_bg;
            return true;
        }
    }
    return false;
}

struct HighlightLang
{
    const char *outer;
    const char *inner;
};
static HighlightLang parse_highlight_lang(const char *tag)
{
    if (!tag) return {NULL, NULL};
    const char *colon = strchr(tag, ':');
    if (colon && colon > tag && edc_syntax_available("diff"))
    {
        static std::string outer = "diff";
        static std::string inner;
        inner.assign(colon + 1);
        return {outer.c_str(), inner.c_str()};
    }
    return {tag, NULL};
}

static bool inner_line_spans(std::string_view line, size_t marker_len, const char *lang,
                             std::vector<std::pair<size_t, size_t>> *ranges,
                             std::vector<const char *> *groups)
{
    if (!lang || !edc_syntax_available(lang) || marker_len >= line.size())
        return false;
    std::string_view body = line.substr(marker_len);
    edc_syntax_result ih;
    if (edc_syntax_highlight(body.data(), body.size(), lang, &ih) != 0 || ih.count == 0)
        return false;
    for (size_t s = 0; s < ih.count; ++s) {
        ranges->push_back({ih.spans[s].start_byte + marker_len, ih.spans[s].end_byte + marker_len});
        groups->push_back(edc_syntax_group_name(ih.spans[s].group));
    }
    edc_syntax_result_free(&ih);
    return !ranges->empty();
}

Element HighlightedCode(std::string_view code, const char *lang, const char *indent)
{
    const auto &pal = style::palette();
    const HighlightLang tags = parse_highlight_lang(lang);
    const char *outer_lang = tags.outer;
    edc_syntax_result hl;
    const bool ok = outer_lang && edc_syntax_available(outer_lang) &&
                    edc_syntax_highlight(code.data(), code.size(), outer_lang, &hl) == 0 && hl.count > 0;

    Elements lines;
    size_t start = 0;
    for (size_t i = 0; i <= code.size(); ++i)
    {
        if (i != code.size() && code[i] != '\n')
            continue;
        std::string_view line = code.substr(start, i - start);
        Element line_el;
        if (!ok)
        {
            line_el = text(std::string(indent) + std::string(line)) | color(pal.md_code);
        }
        else
        {
            std::vector<size_t> cuts{0, line.size()};
            struct H { size_t lo, hi; const char *group; };
            std::vector<H> hits;
            for (size_t s = 0; s < hl.count; ++s)
            {
                const edc_syntax_span &sp = hl.spans[s];
                if (sp.end_byte <= start || sp.start_byte >= start + line.size())
                    continue;
                size_t lo = sp.start_byte > start ? sp.start_byte - start : 0;
                size_t hi = sp.end_byte < start + line.size() ? sp.end_byte - start : line.size();
                if (lo >= hi) continue;
                hits.push_back({lo, hi, edc_syntax_group_name(sp.group)});
                cuts.push_back(lo); cuts.push_back(hi);
            }
            if (tags.inner && !line.empty() &&
                (line[0] == '+' || line[0] == '-' || line[0] == ' '))
            {
                std::vector<std::pair<size_t, size_t>> ranges;
                std::vector<const char *> groups;
                if (inner_line_spans(line, 1, tags.inner, &ranges, &groups))
                    for (size_t s = 0; s < ranges.size(); ++s)
                    {
                        hits.push_back({ranges[s].first, ranges[s].second, groups[s]});
                        cuts.push_back(ranges[s].first); cuts.push_back(ranges[s].second);
                    }
            }
            std::sort(cuts.begin(), cuts.end());
            cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
            Elements parts;
            for (size_t k = 0; k + 1 < cuts.size(); ++k)
            {
                size_t lo = cuts[k], hi = cuts[k + 1];
                if (lo >= hi) continue;
                const char *group = nullptr;
                size_t blo = 0, bhi = line.size() + 1;
                for (const H &h : hits)
                    if (h.lo <= lo && h.hi >= hi &&
                        (h.lo > blo || (h.lo == blo && h.hi < bhi)))
                    { group = h.group; blo = h.lo; bhi = h.hi; }
                if (tags.inner && lo == 0 && hi == 1 && !line.empty() &&
                    (line[0] == '+' || line[0] == '-' || line[0] == ' '))
                    group = "punctuation";
                std::string seg = std::string(line.substr(lo, hi - lo));
                if (parts.empty())
                    seg.insert(0, indent);
                parts.push_back(text(std::move(seg)) |
                                color(style::SyntaxColor(pal, group)));
            }
            line_el = parts.empty() ? text(std::string(indent) + std::string(line)) | color(pal.md_code)
                                    : hbox(std::move(parts));
        }
        ::ftxui::Color row_bg;
        if (ok && diff_row_bg(hl, start, i, pal, &row_bg))
            line_el = bgcolor(row_bg, std::move(line_el));
        lines.push_back(std::move(line_el));
        start = i + 1;
    }
    if (ok)
        edc_syntax_result_free(&hl);
    return vbox(std::move(lines));
}

}
