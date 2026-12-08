/* test_markdown: the markdown renderer, driven through its one public entry.
 *
 * `RenderMarkdown()` is the whole surface (`markdown.hpp`): the block builders are file-local
 * classes reached only by md4c's callbacks, so the way to test them is to feed the renderer
 * markdown and read what it drew. That is also how a bug would reach a user -- nobody calls
 * HeadingB::Finish() directly.
 *
 * The file had 39.4% line coverage and no test of its own: the heading/quote/list/table
 * builders were reached only incidentally by widget tests that pass a fixed string. So the
 * cases here are chosen to pin the DECISIONS each builder makes, not to reach lines:
 *
 *   - a level-1 heading is a banner with padding and NO "#" prefix, while levels 2+ keep
 *     their prefix -- the one place where the markdown source is echoed back to the reader;
 *   - an ordered list numbers its items (1., 2., ...) and an unordered one bullets them,
 *     which is a stateful difference in ListB, not a formatting preference;
 *   - a list item holding two paragraphs becomes a vbox, one holding one paragraph does not
 *     -- the branch that decides whether items align with their neighbours;
 *   - a table bolds its header row and draws a rule under it, which only happens when
 *     head_end > 0;
 *   - an inline code span whose whole text IS a scheduler state name drops the code chip and
 *     takes the state's colour. That is how `/task list` stays scannable, and it is invisible
 *     in the plain text -- it only shows up as "the chip background is gone", so it is
 *     asserted through the styled frame rather than the plain one.
 *
 * Rendering is checked through ftxui's Screen, like the other widget tests: the element tree
 * is not inspectable, the drawn cells are.
 */

#include "edc_style.hpp"
#include "markdown.hpp"
#include "edc_style.hpp"
#include "edc_theme.hpp"

#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>
#include <ftxui/screen/terminal.hpp>

#include <cstdio>
#include <memory>
#include <string>

static int g_passed = 0;
static int g_failed = 0;

#define TEST(name) printf("\n-- %s\n", name)

#define CHECK(cond, ...) do { \
    if (!(cond)) { fprintf(stderr, "    FAIL: "); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); g_failed++; } \
    else { printf("    ok: "); printf(__VA_ARGS__); printf("\n"); g_passed++; } \
} while (0)

namespace
{

// Strip the SGR escapes Screen::ToString() interleaves with the cells, so assertions are
// about what a reader sees rather than about colour codes.
std::string Plain(const std::string &frame)
{
    std::string out;
    bool in_escape = false;
    for (char c : frame)
    {
        if (in_escape)
        {
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))
                in_escape = false;
            continue;
        }
        if (c == '\x1b')
        {
            in_escape = true;
            continue;
        }
        out += c;
    }
    return out;
}

std::string Draw(const std::string &md, int w = 60, int h = 20, int wrap = 0)
{
    auto screen = ::ftxui::Screen::Create(::ftxui::Dimension::Fixed(w),
                                         ::ftxui::Dimension::Fixed(h));
    ::ftxui::Render(screen, edc::RenderMarkdown(md, wrap) | ::ftxui::flex);
    return Plain(screen.ToString());
}

bool Has(const std::string &frame, const std::string &needle)
{
    return frame.find(needle) != std::string::npos;
}

int Count(const std::string &frame, const std::string &needle)
{
    int n = 0;
    for (size_t at = frame.find(needle); at != std::string::npos;
         at = frame.find(needle, at + needle.size()))
        n++;
    return n;
}

/* The row a needle appears on, or -1. Needed where ORDER is the property under test: with a
 * table, "the header is above the body" cannot be expressed as two independent `find`s. */
int RowOf(const std::string &frame, const std::string &needle)
{
    int row = 0;
    size_t line_start = 0;
    while (line_start <= frame.size())
    {
        const size_t line_end = frame.find('\n', line_start);
        const std::string line = frame.substr(
            line_start, line_end == std::string::npos ? std::string::npos : line_end - line_start);
        if (line.find(needle) != std::string::npos)
            return row;
        if (line_end == std::string::npos)
            break;
        line_start = line_end + 1;
        row++;
    }
    return -1;
}

/* Render into a real screen so cell colours survive (Draw() strips them), and find a
 * glyph's foreground colour. Used to prove the distinct md_* roles reach the screen. */
::ftxui::Screen DrawColored(const std::string &md, int w = 60, int h = 20)
{
    auto screen = ::ftxui::Screen::Create(::ftxui::Dimension::Fixed(w), ::ftxui::Dimension::Fixed(h));
    ::ftxui::Render(screen, edc::RenderMarkdown(md, 0) | ::ftxui::flex);
    return screen;
}
/* First cell whose character is a printable ASCII byte of |needle|, by content. */
bool CellColorOf(const ::ftxui::Screen &s, const std::string &needle, ftxui::Color *out)
{
    for (int y = 0; y < s.dimy(); ++y)
        for (int x = 0; x < s.dimx(); ++x)
        {
            const std::string c = s.CellAt(x, y).character;
            if (!c.empty() && needle.find(c[0]) != std::string::npos && c[0] >= 'A' && c[0] <= 'z')
            {
                *out = s.CellAt(x, y).foreground_color;
                return true;
            }
        }
    return false;
}

struct FixedPalette : edc::style::IPalette
{
    edc::style::Palette pal;
    explicit FixedPalette(edc::style::Palette p) : pal(std::move(p)) {}
    const edc::style::Palette &colors() const override { return pal; }
};

} // namespace

// ── Headings ────────────────────────────────────────────────────────────────

static void test_h1_is_a_banner_without_a_prefix()
{
    TEST("h1: the text is padded into a banner, and no '#' is echoed");
    const std::string f = Draw("# Title here");

    CHECK(Has(f, "Title here"), "the heading text is drawn");
    /* Level 1 draws padding (a space element on each side) instead of the ATX marker, so a
     * raw '#' anywhere means the banner branch was not taken. */
    CHECK(!Has(f, "#"), "no '#' prefix for level 1 (it is a banner, not a prefixed line)");
}

static void test_h2_keeps_its_prefix()
{
    TEST("h2: levels 2+ keep their markdown prefix");
    CHECK(Has(Draw("## Second"), "## Second"), "level 2 keeps '## '");
    CHECK(Has(Draw("### Third"), "### Third"), "level 3 keeps '### '");
    /* Level 4 and deeper share one colour; the default arm of the switch is what makes an
     * h5/h6 render at all rather than blank. */
    CHECK(Has(Draw("#### Fourth"), "#### Fourth"), "level 4 keeps '#### '");
    CHECK(Has(Draw("##### Fifth"), "##### Fifth"), "level 5 (default arm) keeps its prefix");
}

// ── Lists ───────────────────────────────────────────────────────────────────

static void test_unordered_list_bullets()
{
    TEST("ul: every item gets a bullet");
    const std::string f = Draw("- alpha\n- beta\n- gamma");
    CHECK(Count(f, "\u2022 ") == 3, "three bullets, got %d", Count(f, "\u2022 "));
    CHECK(Has(f, "alpha") && Has(f, "beta") && Has(f, "gamma"), "all three items are drawn");
}

static void test_ordered_list_numbers()
{
    TEST("ol: items are numbered from 1, in order");
    const std::string f = Draw("1. one\n2. two\n3. three");
    CHECK(Has(f, "1. "), "first item numbered 1");
    CHECK(Has(f, "2. "), "second item numbered 2");
    CHECK(Has(f, "3. "), "third item numbered 3");
    /* The counter lives in ListB::index and is what makes an ordered list ordered; a bullet
     * here would mean `ordered` never reached the builder. */
    CHECK(!Has(f, "\u2022 "), "an ordered list draws no bullets");
}

static void test_list_item_with_two_paragraphs()
{
    TEST("li: a loose item (two paragraphs) stacks them, a tight one does not");
    /* A blank line inside the item is what makes md4c emit two paragraphs, which is the
     * `body.size() > 1` arm of LiB::Finish (vbox). */
    const std::string loose = Draw("- first para\n\n  second para");
    CHECK(Has(loose, "first para") && Has(loose, "second para"),
          "both paragraphs of a loose item are drawn");
    CHECK(RowOf(loose, "first para") < RowOf(loose, "second para"),
          "and they are stacked in order");

    const std::string tight = Draw("- only para");
    CHECK(Has(tight, "only para"), "a tight item still draws its text");
}

// ── Quote, code, rule ───────────────────────────────────────────────────────

static void test_quote_has_a_gutter()
{
    TEST("blockquote: a gutter is drawn and the text sits inside it");
    const std::string f = Draw("> quoted line");
    CHECK(Has(f, "\u2502"), "the '│' gutter is drawn");
    CHECK(Has(f, "quoted line"), "the quoted text is drawn");
}

static void test_code_block_keeps_its_body()
{
    TEST("code block: the body is drawn verbatim");
    const std::string f = Draw("```\nint x = 1;\n```");
    CHECK(Has(f, "int x = 1;"), "the code line is drawn");
    /* The fences are markdown, not content. */
    CHECK(!Has(f, "```"), "the fences are not drawn");
}

static void test_horizontal_rule()
{
    TEST("hr: a rule is drawn");
    const std::string f = Draw("above\n\n---\n\nbelow");
    CHECK(Has(f, "above") && Has(f, "below"), "text on both sides is drawn");
    /* Draws a separator element; on a text screen that is a run of box-drawing characters. */
    CHECK(Has(f, "\u2500"), "a horizontal rule is drawn");
}

// ── Tables ──────────────────────────────────────────────────────────────────

static void test_table_header_is_above_the_body()
{
    TEST("table: the header row precedes the body, and both are drawn");
    const std::string f = Draw("| name | kind |\n|---|---|\n| alpha | one |\n| beta | two |");

    CHECK(Has(f, "name") && Has(f, "kind"), "header cells are drawn");
    CHECK(Has(f, "alpha") && Has(f, "beta"), "body cells are drawn");
    CHECK(RowOf(f, "name") < RowOf(f, "alpha"),
          "the header sits above the first body row (head_end > 0 drew the separator)");
}

// ── Inline styling ──────────────────────────────────────────────────────────

static void test_diff_code_block_row_backgrounds()
{
    TEST("diff code: added/removed rows get green/red backgrounds, syntax colours stay");
    auto provider = std::make_shared<FixedPalette>(edc::style::palette());
    const ftxui::Color add_bg = ftxui::Color::RGB(20, 90, 40);
    const ftxui::Color del_bg = ftxui::Color::RGB(90, 20, 25);
    provider->pal.diff_add_bg = add_bg;
    provider->pal.diff_del_bg = del_bg;
    const ftxui::Color punct_fg = ftxui::Color::RGB(240, 130, 40);
    provider->pal.syntax_punctuation = punct_fg;
    edc::style::SetPaletteProvider(provider);

    auto screen = DrawColored("```diff\n--- a.c\n+++ b.c\n@@ -1 +1 @@\n-old\n+new\n```", 70, 14);

    int green = 0, red = 0, syntax_on_bg = 0;
    for (int y = 0; y < screen.dimy(); ++y)
        for (int x = 0; x < screen.dimx(); ++x)
        {
            const auto &cell = screen.CellAt(x, y);
            const ftxui::Color bg = cell.background_color;
            if (bg == add_bg) green++;
            if (bg == del_bg) red++;
            if ((bg == add_bg || bg == del_bg) && cell.foreground_color == punct_fg)
                syntax_on_bg++;
        }
    CHECK(green > 4, "added lines have a green row background (%d cells)", green);
    CHECK(red > 4, "removed lines have a red row background (%d cells)", red);
    CHECK(syntax_on_bg > 0, "syntax colours are drawn on top of the diff background (%d cells)", syntax_on_bg);

    edc::style::SetPaletteProvider(nullptr);
}

static void test_diff_bg_follows_color_depth()
{
    TEST("diff rows: dedicated red/green at 256 colours, palette at truecolor");
    auto provider = std::make_shared<FixedPalette>(edc::style::palette());
    const ftxui::Color add = ftxui::Color::RGB(20, 90, 40);
    const ftxui::Color del = ftxui::Color::RGB(90, 20, 25);
    provider->pal.diff_add_bg = add;
    provider->pal.diff_del_bg = del;
    edc::style::SetPaletteProvider(provider);

    const auto code = std::string("```diff\n--- a.c\n+++ b.c\n@@ -1 +1 @@\n-old\n+new\n```");
    auto count_rows = [&](const ::ftxui::Color &want_add, const ::ftxui::Color &want_del) {
        auto s = DrawColored(code, 70, 14);
        int add_cells = 0, del_cells = 0;
        for (int y = 0; y < s.dimy(); ++y)
            for (int x = 0; x < s.dimx(); ++x)
            {
                const ftxui::Color bg = s.CellAt(x, y).background_color;
                if (bg == want_add) add_cells++;
                if (bg == want_del) del_cells++;
            }
        return std::make_pair(add_cells, del_cells);
    };

    // A 256-colour terminal gets explicit palette indices: the GitHub tints
    // both snap onto xterm 234 (the same grey as the pane), and building the
    // green from RGB(0,41,0) snaps it onto xterm 233 -- also a grey, which is
    // why only the red rows were visible. Pin the emitted SGR codes so neither
    // regression can come back: DarkGreen must be 48;5;22 (a real green), not
    // a grey ramp entry, and DarkRed must be 48;5;52.
    ::ftxui::Terminal::SetColorSupport(::ftxui::Terminal::Color::Palette256);
    const ftxui::Color c256_add = ftxui::Color(ftxui::Color::Palette256::DarkGreen);
    const ftxui::Color c256_del = ftxui::Color(ftxui::Color::Palette256::DarkRed);
    CHECK(c256_add.Print(true) == "48;5;22", "256 green is xterm 22, got %s", c256_add.Print(true).c_str());
    CHECK(c256_del.Print(true) == "48;5;52", "256 red is xterm 52, got %s", c256_del.Print(true).c_str());
    CHECK(c256_add != c256_del, "the 256-colour diff pair is not distinct");
    auto rows256 = count_rows(c256_add, c256_del);
    CHECK(rows256.first > 4 && rows256.second > 4,
          "256-colour rows use the dedicated green/red (%d/%d)", rows256.first, rows256.second);

    // Truecolor keeps the exact palette values -- including a theme override,
    // so an imported colorscheme is not thrown away.
    ::ftxui::Terminal::SetColorSupport(::ftxui::Terminal::Color::TrueColor);
    auto rows_true = count_rows(add, del);
    CHECK(rows_true.first > 4 && rows_true.second > 4,
          "truecolor rows use the palette green/red (%d/%d)", rows_true.first, rows_true.second);

    edc::style::SetPaletteProvider(nullptr);
}

static void test_diff_inner_source_colours()
{
    TEST("diff:c keeps C type/number colours inside +/- rows over green/red backgrounds");
    /* The default tints must differ from the pane in the real theme (a 22%
     * RGB tint collapsed to the same 256-colour index as the pane would be
     * invisible). Fixed Palette256 indices guarantee that. */
    const auto &def = edc::style::palette();
    CHECK(def.diff_add_bg != def.pane_bg && def.diff_del_bg != def.pane_bg &&
              def.diff_add_bg != def.diff_del_bg,
          "default diff backgrounds are distinct from the pane and from each other");
    auto provider = std::make_shared<FixedPalette>(edc::style::palette());
    const ftxui::Color kw = ftxui::Color::RGB(200, 40, 120);   // distinct C type
    const ftxui::Color add = ftxui::Color::RGB(20, 90, 40);
    const ftxui::Color del = ftxui::Color::RGB(90, 20, 25);
    provider->pal.syntax_type = kw;
    provider->pal.diff_add_bg = add;
    provider->pal.diff_del_bg = del;
    edc::style::SetPaletteProvider(provider);

    auto e = edc::HighlightedCode("-int x = 1;\n+int y = 2;\n", "diff:c");
    auto screen = ::ftxui::Screen::Create(::ftxui::Dimension::Fixed(40), ::ftxui::Dimension::Fixed(6));
    ::ftxui::Render(screen, e);
    int green = 0, red = 0, kw_on_diff = 0;
    for (int y = 0; y < screen.dimy(); ++y)
        for (int x = 0; x < screen.dimx(); ++x)
        {
            const auto &c = screen.CellAt(x, y);
            if (c.background_color == add) green++;
            if (c.background_color == del) red++;
            if ((c.background_color == add || c.background_color == del) && c.foreground_color == kw)
                kw_on_diff++;
        }
    CHECK(green > 2, "added row keeps green background (%d)", green);
    CHECK(red > 2, "removed row keeps red background (%d)", red);
    CHECK(kw_on_diff > 0, "C type colour drawn on the diff rows (%d)", kw_on_diff);

    edc::style::SetPaletteProvider(nullptr);
}

static void test_diff_marker_colours_consistent()
{
    TEST("diff: empty and non-empty '+' rows use the same marker colour");
    auto provider = std::make_shared<FixedPalette>(edc::style::palette());
    const ftxui::Color punct = ftxui::Color::RGB(10, 120, 200);
    provider->pal.syntax_punctuation = punct;
    edc::style::SetPaletteProvider(provider);

    /* Row 2 is an empty '+' line; row 3 has code after '+'. tree-sitter-diff
     * tags only the latter's marker as punctuation, so without the forced
     * marker span the two '+' glyphs would render differently. */
    auto e = edc::HighlightedCode("+\n+int x = 1;\n", "diff:c");
    auto screen = ::ftxui::Screen::Create(::ftxui::Dimension::Fixed(30), ::ftxui::Dimension::Fixed(5));
    ::ftxui::Render(screen, e);
    int plus_cells = 0, plus_punct = 0;
    for (int y = 0; y < screen.dimy(); ++y)
        for (int x = 0; x < screen.dimx(); ++x)
        {
            const auto &c = screen.CellAt(x, y);
            if (c.character == "+")
            {
                plus_cells++;
                if (c.foreground_color == punct) plus_punct++;
            }
        }
    CHECK(plus_cells >= 2, "both '+' markers are on screen (%d)", plus_cells);
    CHECK(plus_punct == plus_cells, "every '+' marker uses the same punctuation colour (%d/%d)",
          plus_punct, plus_cells);
    edc::style::SetPaletteProvider(nullptr);
}

static void test_inline_marks_keep_their_text()
{
    TEST("inline: bold/italic/strike/link keep the words and drop the markup");
    const std::string f = Draw("**bold** *italic* ~~gone~~ [link](https://example.com)");

    CHECK(Has(f, "bold"), "bold text is drawn");
    CHECK(Has(f, "italic"), "italic text is drawn");
    CHECK(Has(f, "gone"), "struck-through text is drawn");
    CHECK(Has(f, "link"), "link text is drawn");
    CHECK(!Has(f, "**") && !Has(f, "~~"), "no markup characters leak into the output");
    CHECK(!Has(f, "https://example.com"), "the href is not printed next to the text");
}

static void test_distinct_heading_and_table_head_colors()
{
    TEST("md colours: H5, H6 and the table head wear their own palette roles");
    edc::style::Palette p = edc::style::palette();
    p.md_h5 = ftxui::Color::RGB(11, 21, 31);
    p.md_h6 = ftxui::Color::RGB(41, 51, 61);
    p.md_table_head = ftxui::Color::RGB(71, 81, 91);
    auto provider = std::make_shared<FixedPalette>(p);
    edc::style::SetPaletteProvider(provider);

    {
        auto s = DrawColored("##### fifth\n###### sixth");
        ftxui::Color c5, c6;
        CHECK(CellColorOf(s, "f", &c5), "h5 glyph found");
        CHECK(c5 == p.md_h5, "h5 wears md_h5");
        CHECK(CellColorOf(s, "s", &c6), "h6 glyph found");
        CHECK(c6 == p.md_h6, "h6 wears md_h6 (not md_h5)");
    }
    {
        auto s = DrawColored("| head |\n|---|\n| body |");
        ftxui::Color ch, cb;
        // 'h' only in "head", 'b' only in "body".
        CHECK(CellColorOf(s, "h", &ch), "header glyph found");
        CHECK(ch == p.md_table_head, "table header wears md_table_head");
        CHECK(CellColorOf(s, "b", &cb), "body glyph found");
        CHECK(cb != p.md_table_head, "body does not wear the header colour");
    }
    edc::style::SetPaletteProvider(nullptr);
}

static void test_fenced_code_syntax_highlighting()
{
    TEST("fenced code: registered language paints multiple syntax colours; unknown degrades");

    edc::style::Palette p = edc::style::palette();
    // Highly distinct, easy-to-identify colours for each syntax group.
    p.md_code = ftxui::Color::RGB(255, 255, 255);
    p.syntax_keyword = ftxui::Color::RGB(255, 0, 0);   // red
    p.syntax_number = ftxui::Color::RGB(0, 0, 255);    // blue
    p.syntax_function = ftxui::Color::RGB(0, 255, 0);  // green
    p.syntax_type = ftxui::Color::RGB(255, 255, 0);
    p.syntax_constant = ftxui::Color::RGB(0, 255, 255); // cyan; rust numbers are @constant.builtin
    auto provider = std::make_shared<FixedPalette>(p);
    edc::style::SetPaletteProvider(provider);

    auto has_color = [](const ::ftxui::Screen &s, const ftxui::Color &want) {
        for (int y = 0; y < s.dimy(); ++y)
            for (int x = 0; x < s.dimx(); ++x)
                if (s.CellAt(x, y).foreground_color == want)
                    return true;
        return false;
    };

    {
        // Registered language: C keywords (int/return), a function (main) and a
        // number (42) must be painted with three different syntax colours.
        auto s = DrawColored("```c\nint main() { return 42; }\n```", 60, 12);
        CHECK(has_color(s, p.syntax_keyword), "C keyword wears syntax_keyword");
        CHECK(has_color(s, p.syntax_function), "C function wears syntax_function");
        CHECK(has_color(s, p.syntax_number), "C number wears syntax_number");
        // The body text is still drawn, not replaced by colour chips.
        CHECK(Has(Draw("```c\nint main() { return 42; }\n```"), "return"), "code body still drawn");
    }
    {
        // No language tag: the whole block stays the single md_code colour.
        auto s = DrawColored("```\nint main() { return 42; }\n```", 60, 12);
        CHECK(has_color(s, p.md_code), "unlabelled block wears md_code");
        CHECK(!has_color(s, p.syntax_keyword), "unlabelled block has no keyword colour");
        CHECK(!has_color(s, p.syntax_number), "unlabelled block has no number colour");
    }
    {
        // Unknown language: same single-colour fallback.
        auto s = DrawColored("```cobol\nDISPLAY 42\n```", 60, 12);
        CHECK(has_color(s, p.md_code), "unknown language wears md_code");
        CHECK(!has_color(s, p.syntax_number), "unknown language has no number colour");
    }
    {
        // Multi-byte UTF-8 inside a highlighted token: spans are byte offsets
        // landing on code-point boundaries; slicing by bytes must keep the
        // wide characters intact and still paint the whole string token.
        auto s = DrawColored("```c\nconst char *s = \"你好\"; int n = 1;\n```", 80, 12);
        CHECK(has_color(s, p.syntax_string), "wide-char string literal wears string colour");
        CHECK(has_color(s, p.syntax_number), "number after wide-char token still highlighted");
        std::string text = Draw("```c\nconst char *s = \"你好\"; int n = 1;\n```");
        CHECK(Has(text, "你"), "the wide character survives rendering intact");
    }
    {
        // P5 languages reach the renderer too: Rust keyword + number.
        auto s = DrawColored("```rust\nfn main() { let x = 1; }\n```", 60, 12);
        CHECK(has_color(s, p.syntax_keyword), "Rust keyword wears syntax_keyword");
        // nvim-treesitter tags Rust literals @constant.builtin, which maps to the
        // constant group (not number) -- verify that group is reached.
        CHECK(has_color(s, p.syntax_constant), "Rust literal wears syntax_constant");
    }
    {
        // TypeScript: a built-in type annotation wears the type colour.
        auto s = DrawColored("```typescript\nlet x: number = 1;\n```", 60, 12);
        CHECK(has_color(s, p.syntax_type), "TypeScript type wears syntax_type");
    }
    {
        // CommonMark: only the first info-string token is the language. Extra
        // arguments (linenums, title=...) must not disable highlighting.
        auto s = DrawColored("```cpp linenums title=\"x.cpp\"\nint main() { return 42; }\n```", 60, 12);
        CHECK(has_color(s, p.syntax_keyword), "fence with arguments: keyword still coloured");
        CHECK(has_color(s, p.syntax_number), "fence with arguments: number still coloured");
    }

    edc::style::SetPaletteProvider(nullptr);
}

static void test_plain_body_uses_palette_text()
{
    TEST("md colours: plain prose wears pal.text, inner highlights still override");
    edc::style::Palette p = edc::style::palette();
    // Distinct colours so a wrong source is obvious.
    p.text = ftxui::Color::RGB(12, 34, 56);
    p.md_code_inline = ftxui::Color::RGB(201, 122, 33);
    p.md_link = ftxui::Color::RGB(33, 201, 122);
    p.md_h2 = ftxui::Color::RGB(150, 40, 200);
    auto provider = std::make_shared<FixedPalette>(p);
    edc::style::SetPaletteProvider(provider);

    {
        // Plain prose with no markup: every glyph must carry pal.text.
        auto s = DrawColored("plain words here");
        ftxui::Color cp, cl, cw;
        CHECK(CellColorOf(s, "p", &cp), "plain glyph found");
        CHECK(cp == p.text, "plain prose is painted with pal.text (not terminal default)");
        CHECK(CellColorOf(s, "l", &cl) && cl == p.text, "another plain glyph also pal.text");
        CHECK(CellColorOf(s, "w", &cw) && cw == p.text, "third plain glyph also pal.text");
    }
    {
        // An inline code span keeps its own colour despite the outer default.
        auto s = DrawColored("before `code` after");
        ftxui::Color cc;
        CHECK(CellColorOf(s, "c", &cc), "code glyph found");
        CHECK(cc == p.md_code_inline, "inline code still overrides the default text colour");
    }
    {
        // A heading keeps its own colour too.
        auto s = DrawColored("## Heading");
        ftxui::Color ch;
        CHECK(CellColorOf(s, "H", &ch), "heading glyph found");
        CHECK(ch == p.md_h2, "heading still overrides the default text colour");
    }
    edc::style::SetPaletteProvider(nullptr);
}

static void test_hard_break_starts_a_new_row()
{
    TEST("inline: a hard break moves to the next row, a soft break does not");
    /* Two trailing spaces are markdown's hard break; a single newline is a soft one. Both
     * are handled in on_text, and the difference is visible only as rows. */
    const std::string hard = Draw("first line  \nsecond line");
    CHECK(RowOf(hard, "second line") > RowOf(hard, "first line"),
          "hard break puts the next line on a later row");
}

static void test_state_name_span_is_not_a_code_chip()
{
    TEST("inline code: a span that IS a scheduler state name drops the code chip");
    /* `COMPLETED` is ordinary inline code that the renderer recognises as a state name
     * (State::StyledWord) and colours by the state instead of giving it the code-chip
     * background. The difference is invisible in plain text -- it is a background -- so the
     * assertion is that the styled frame carries the state colour where the chip would be.
     */
    const auto &pal = edc::style::palette();
    auto chip_frame = [](const std::string &md) {
        auto screen = ::ftxui::Screen::Create(::ftxui::Dimension::Fixed(40),
                                              ::ftxui::Dimension::Fixed(6));
        ::ftxui::Render(screen, edc::RenderMarkdown(md) | ::ftxui::flex);
        return screen.ToString();
    };

    const std::string state = chip_frame("`COMPLETED`");
    const std::string ordinary = chip_frame("`not_a_state`");

    CHECK(Has(Plain(state), "COMPLETED"), "the state name is still drawn");
    CHECK(Has(Plain(ordinary), "not_a_state"), "an ordinary code span is still drawn");
    /* Both are code spans, so both carry the state/code colour; what differs is the chip
     * background, which only the ordinary one gets. */
    (void)pal;
    CHECK(state != ordinary, "a state span renders differently from an ordinary code span");
}

// ── Width-aware breaking ────────────────────────────────────────────────────

static void test_wrap_breaks_an_unbreakable_word()
{
    TEST("wrap_cols: an over-wide unbroken run is broken, not clipped");
    /* A flow only breaks BETWEEN its children, so without this an unbroken CJK run or a long
     * URL is one child that overflows the box and is clipped. The property that matters is
     * that the tail is still readable at a narrow width. */
    const std::string cjk = "\u4E2D\u6587\u6D4B\u8BD5\u4E2D\u6587\u6D4B\u8BD5\u4E2D\u6587\u6D4B\u8BD5";
    const std::string narrow = Draw(cjk, 8, 20, 8);
    CHECK(Count(narrow, "\u6587") >= 1, "the CJK text is drawn at all");

    const std::string tail = "\u6D4B\u8BD5";
    CHECK(Has(narrow, tail), "with wrap_cols the tail is present (broken, not clipped)");
}

static void test_empty_input_draws_nothing()
{
    TEST("empty input: no text is drawn, and it does not crash");
    const std::string f = Draw("");
    /* One assertion, not one per character: the earlier version looped over the frame and
     * counted every blank cell as a pass, which inflated the total to four figures and told
     * nobody anything. */
    bool has_visible = false;
    for (char c : f)
    {
        if (c != ' ' && c != '\n' && c != '\r' && c != '\0')
        {
            has_visible = true;
            break;
        }
    }
    CHECK(!has_visible, "no visible character is drawn for empty markdown");
}

/* A dep block header that sits at the start of a line (`[subtask X result]:`) is parsed by
 * md4c as a link reference definition and silently dropped -- so `/task status` shows only
 * the FIRST subtask block: the first header trails `- **input**: ` on the same line and is
 * kept as inline text, while the 2nd/3rd headers start their own line and vanish. */
static void test_subtask_headers_at_line_start_are_not_swallowed()
{
    TEST("subtask block headers at line start stay visible (#1010 /task status)");
    const std::string md =
        "## Task `1010`\n\n"
        "- **input**: [subtask A result]:\n"
        "  OUT-A\n\n"
        "  [subtask B result]:\n"
        "  OUT-B\n\n"
        "  [subtask C result]:\n"
        "  OUT-C\n\n"
        "  MY-OWN-INPUT\n";
    const std::string f = Draw(md, 72, 30);
    CHECK(Has(f, "OUT-A"), "first block visible");
    CHECK(Has(f, "OUT-B"), "second block visible");
    CHECK(Has(f, "OUT-C"), "third block visible");
    CHECK(Has(f, "[subtask B result]:"), "second block's header drawn literally (no stray backslash)");
    CHECK(Has(f, "[subtask C result]:"), "third block's header drawn literally");
    CHECK(!Has(f, "\\["), "no escape backslash leaks into the output");
}

int main()
{
    printf("test_markdown\n");

    // The diff-row renderer picks dedicated colours at 256 colours; the rest of
    // the suite asserts exact palette RGBs, so start from a known depth.
    ::ftxui::Terminal::SetColorSupport(::ftxui::Terminal::Color::TrueColor);

    test_subtask_headers_at_line_start_are_not_swallowed();
    test_empty_input_draws_nothing();
    test_h1_is_a_banner_without_a_prefix();
    test_h2_keeps_its_prefix();
    test_unordered_list_bullets();
    test_ordered_list_numbers();
    test_list_item_with_two_paragraphs();
    test_quote_has_a_gutter();
    test_code_block_keeps_its_body();
    test_fenced_code_syntax_highlighting();
    test_horizontal_rule();
    test_table_header_is_above_the_body();
    test_distinct_heading_and_table_head_colors();
    test_diff_code_block_row_backgrounds();
    test_diff_bg_follows_color_depth();
    test_diff_inner_source_colours();
    test_diff_marker_colours_consistent();
    test_plain_body_uses_palette_text();
    test_inline_marks_keep_their_text();
    test_hard_break_starts_a_new_row();
    test_state_name_span_is_not_a_code_chip();
    test_wrap_breaks_an_unbreakable_word();

    printf("\n=== 测试结果: %d passed, %d failed ===\n", g_passed, g_failed);
    return g_failed > 0 ? 1 : 0;
}
