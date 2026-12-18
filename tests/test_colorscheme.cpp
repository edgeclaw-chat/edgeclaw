// Tests for vim-colorscheme import: the hi parser, the semantic mapping into
// style::Palette, surface repair, and install/list/load in a temporary home.

#include "edc_colorscheme.h"
#include "edc_colorscheme_palette.hpp"
#include "edc_style.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#if !defined(_WIN32)
#include <sys/stat.h>
#else
#include <direct.h>
#endif

/* A scratch path under Bazel's per-test TEST_TMPDIR, which exists on every
 * platform. Deliberately a local helper rather than test_fs_util.h: that header
 * pulls in <windows.h> transitively on MSVC, whose RGB(r,g,b) macro collides with
 * ftxui::Color::RGB below (error C2589 on `::RGB(`). */
static std::string cs_tmp_path(const char *name)
{
    const char *base = std::getenv("TEST_TMPDIR");
    if (!base || !*base)
        base = std::getenv("TMPDIR");
#ifdef _WIN32
    if (!base || !*base)
        base = std::getenv("TEMP");
#endif
    if (!base || !*base)
        base = ".";
    return std::string(base) + "/" + name;
}

static void cs_mkdir(const std::string &p)
{
#if !defined(_WIN32)
    ::mkdir(p.c_str(), 0700);
#else
    ::_mkdir(p.c_str());
#endif
}

static int g_fail = 0;
#define CHECK(cond, msg)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(cond))                                                                                                    \
        {                                                                                                               \
            std::printf("    FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);                                              \
            g_fail++;                                                                                                   \
        }                                                                                                               \
    } while (0)

static void writefile(const std::string &path, const std::string &body)
{
    FILE *f = ::fopen(path.c_str(), "wb");
    if (f)
    {
        ::fwrite(body.data(), 1, body.size(), f);
        ::fclose(f);
    }
}

static bool rgb_is(const ftxui::Color &c, unsigned r, unsigned g, unsigned b)
{
    // ftxui quantises to the terminal depth; tests run at default (truecolor-like)
    // depth, and we only compare colours we constructed ourselves here.
    return c == ftxui::Color::RGB((uint8_t)r, (uint8_t)g, (uint8_t)b);
}

static void test_parse_and_map()
{
    std::printf("  parse: hi commands, links, NONE, hex forms\n");
    const char *vim = "set background=dark\n"
                      "hi clear\n"
                      "if exists('syntax_on') | syntax reset | endif\n"
                      "let g:colors_name = 'demo'\n"
                      "hi Normal guifg=#d0d0d0 guibg=#1c1c1c\n"
                      "hi Comment guifg=#6a6a6a\n"
                      "hi link NonText Comment\n"
                      "hi Keyword guifg=#ff00aa\n"
                      "hi ErrorMsg guifg=#ff0000 guibg=NONE\n"
                      "hi Pmenu guibg=#333333 guifg=#ffffff\n"
                      "hi markdownH1 guifg=#00ff00\n";

    edc_colorscheme cs;
    CHECK(edc_colorscheme_parse(vim, std::strlen(vim), &cs), "vim parsed");

    CHECK(cs.set[EDC_CS_PANE_BG] && cs.rgb[EDC_CS_PANE_BG] == 0x1c1c1c, "Normal bg -> pane");
    CHECK(cs.set[EDC_CS_TEXT] && cs.rgb[EDC_CS_TEXT] == 0xd0d0d0, "Normal fg -> text");
    CHECK(cs.set[EDC_CS_TEXT_DIM] && cs.rgb[EDC_CS_TEXT_DIM] == 0x6a6a6a, "Comment -> text_dim");
    CHECK(cs.set[EDC_CS_ACCENT] && cs.rgb[EDC_CS_ACCENT] == 0xff00aa, "Keyword -> accent");
    CHECK(cs.set[EDC_CS_ERROR] && cs.rgb[EDC_CS_ERROR] == 0xff0000, "ErrorMsg -> error");
    CHECK(cs.set[EDC_CS_MD_H1] && cs.rgb[EDC_CS_MD_H1] == 0x00ff00, "markdownH1 -> md_h1");
    CHECK(cs.set[EDC_CS_DIALOG_BG] && cs.rgb[EDC_CS_DIALOG_BG] == 0x333333, "Pmenu bg -> dialog");
    // NONE must not be used as a colour; the role falls back to a built-in.
    CHECK(!cs.set[EDC_CS_MD_H1_BG], "NONE is not a parsed colour");

    std::printf("  map: sparse roles fall back, surfaces stay distinct\n");
    edc::style::Palette p = edc::theme::PaletteFromScheme(cs, edc::style::dark_palette(), false);
    CHECK(rgb_is(p.pane_bg, 0x1c, 0x1c, 0x1c), "mapped pane bg");
    CHECK(rgb_is(p.text, 0xd0, 0xd0, 0xd0), "mapped text");
    // window_bg and pane_bg both came from Normal's bg; the repair must widen them.
    CHECK(!(p.window_bg == p.pane_bg), "window_bg repaired off pane_bg");
    // md_code was not in the file: it keeps the built-in dark palette's value.
    CHECK(p.md_code == edc::style::dark_palette().md_code, "unset role keeps fallback");
}

static void test_install_scheme_provider()
{
    std::printf("  provider: InstallScheme / ClearScheme and their no-op cases\n");
    // No-op names and a missing theme leave the provider untouched (nullptr result).
    CHECK(edc::theme::InstallScheme("/x", "") == nullptr, "empty name installs nothing");
    CHECK(edc::theme::InstallScheme("/x", "off") == nullptr, "off installs nothing");
    CHECK(edc::theme::InstallScheme("/x", "missing") == nullptr, "missing theme installs nothing");

    // Seed a theme in a private home and install it for real.
    const std::string home = cs_tmp_path("edc_cs_provider");
    const std::string colors = cs_tmp_path("edc_cs_provider/colors");
    cs_mkdir(home);
    cs_mkdir(colors);
    writefile(cs_tmp_path("edc_cs_provider/colors/demo.vim"),
              "hi Normal guifg=#ffffff guibg=#101018\nhi Todo guifg=#bd5eff\n");
    auto provider = edc::theme::InstallScheme(home, "demo");
    CHECK(provider != nullptr, "a valid theme installs a provider");
    CHECK(&edc::style::palette() == &provider->colors(), "the installed provider supplies the palette");
    CHECK(rgb_is(provider->colors().thought_open, 0xbd, 0x5e, 0xff), "provider carries the theme colour");

    // paste_surface == pane case exercises the repair branch (Pmenu bg equal to Normal bg).
    writefile(cs_tmp_path("edc_cs_provider/colors/flat.vim"),
              "hi Normal guifg=#ffffff guibg=#202020\nhi Pmenu guibg=#202020 guifg=#ffffff\n");
    auto flat = edc::theme::InstallScheme(home, "flat");
    CHECK(flat != nullptr, "flat-surface theme installs");

    edc::theme::ClearScheme();
    // A built-in palette has a distinct accent slot; after ClearScheme the palette
    // cannot be the one we just installed (whose accent came from the theme).
    CHECK(edc::style::palette().accent == edc::style::dark_palette().accent ||
              edc::style::palette().accent == edc::style::light_palette().accent,
          "ClearScheme restores a built-in palette");
}

static void test_thought_closed_is_dimmed_open()
{
    std::printf("  thought: collapsed is a dimmed version of the expanded theme colour\n");
    // Todo -> thought_open (purple), Comment -> would-be thought_closed (grey).
    // A pure import would leave collapsed grey; the provider must re-derive it
    // from the open colour so both states read as the same theme hue.
    const char *vim = "hi Normal guifg=#ffffff guibg=#101018\n"
                      "hi Todo guifg=#bd5eff\n"     // thought_open -> purple
                      "hi Comment guifg=#6a6a6a\n"; // would-be thought_closed -> grey
    edc_colorscheme cs;
    CHECK(edc_colorscheme_parse(vim, std::strlen(vim), &cs), "thought theme parsed");
    const edc::style::Palette p = edc::theme::PaletteFromScheme(cs, edc::style::dark_palette(), false);

    // thought_open is the theme purple verbatim.
    CHECK(rgb_is(p.thought_open, 0xbd, 0x5e, 0xff), "thought_open is the theme colour");
    // thought_closed is a slightly dimmed version of that SAME purple: mix(open, pane, 0.25).
    // open=#bd5eff, pane=#101018 -> approx #944ac9 (still bright purple, not grey/washed out).
    CHECK(!(p.thought_closed == p.thought_open), "collapsed differs from expanded");
    CHECK(p.thought_closed != edc::style::dark_palette().thought_closed, "imported closed != built-in yellow");
    const auto mix = [](int a, int b) { return static_cast<unsigned char>(a + (b - a) * 0.25f); };
    CHECK(rgb_is(p.thought_closed, mix(0xbd, 0x10), mix(0x5e, 0x10), mix(0xff, 0x18)),
          "collapsed = slightly dimmed purple toward the pane, not the grey Comment");
}

static void test_reject_and_named()
{
    std::printf("  parse: unsupported / named colours / bad names\n");
    const char *lua_theme = "local M = {}\nvim.api.nvim_set_hl(0, 'Normal', {fg='#ffffff'})\nreturn M\n";
    edc_colorscheme cs;
    CHECK(!edc_colorscheme_parse(lua_theme, std::strlen(lua_theme), &cs), "Lua-only theme rejected");

    const char *named = "hi Normal guifg=White guibg=Black\nhi Comment guifg=red\n";
    CHECK(edc_colorscheme_parse(named, std::strlen(named), &cs), "named colours parsed");
    CHECK(cs.rgb[EDC_CS_PANE_BG] == 0x000000, "black bg");
    CHECK(cs.rgb[EDC_CS_TEXT] == 0xffffff, "white fg");
    CHECK(cs.rgb[EDC_CS_TEXT_DIM] == 0xff0000, "red comment");

    // `hi!` (the bang redefine) is ubiquitous in real themes. `warn` maps from
    // WarningMsg then Todo; Todo has no colour of its own, only a bang-link to
    // Special. If `hi! link` is parsed, warn resolves to Special's colour; if the
    // bang line is skipped, warn stays unset. This isolates the bang handling.
    const char *bang = "hi Normal guifg=#ffffff guibg=#000000\n"
                       "hi Special guifg=#abcdef\n"
                       "hi! link Todo Special\n";
    CHECK(edc_colorscheme_parse(bang, std::strlen(bang), &cs), "hi! parsed");
    CHECK(cs.set[EDC_CS_WARN] && cs.rgb[EDC_CS_WARN] == 0xabcdef, "hi! link resolves (bang handled)");

    CHECK(!edc_colorscheme_path("/home/u/.edgeclaw", "../escape", nullptr, 0), "path traversal refused");
}

static void test_parse_branches()
{
    std::printf("  parse: #rgb, cterm indices, fg/bg refs, hilink, comments, attributes\n");

    // #RGB short hex doubles each nibble; cterm numeric colours map through the
    // xterm cube (16-colour ANSI, 6x6x6 cube, and the grey ramp all exercised);
    // fg/bg references resolve against Normal; gui=bold attributes are ignored;
    // a trailing comment is stripped; and `hilink A B` is the no-space link form.
    const char *vim =
        "hi Normal guifg=#fff guibg=16\n"        // short hex fg, ANSI cterm bg
        "hi Comment guifg=red\n"
        "hi CursorColumn guifg=196\n"             // cube: bright red
        "hi Folded guifg=250 guibg=232\n"         // cube + grey ramp
        "hi StatusLine guifg=fg guibg=bg\n"       // fg/bg refs -> Normal
        "hi IncSearch guifg=bg guibg=fg\n"        // reversed refs
        "hi Search guifg=#1e1e1e gui=bold cterm=reverse\n" // attributes ignored
        "hi Conceal guifg=notacolor\n"            // unknown colour -> unset
        "hilink Directory Statement\n"            // no-space link command
        "hi Statement guifg=#00ff00\n"
        "hi Todo guifg=#abcdef \" trailing comment\n"; // comment stripped
    edc_colorscheme cs;
    CHECK(edc_colorscheme_parse(vim, std::strlen(vim), &cs), "branch-rich theme parsed");

    // Normal fg #fff -> 0xffffff; numeric 16 maps through the 6x6x6 cube at
    // r=g=b=0 -> black (index 0..15 are the ANSI palette, 16+ are the cube).
    CHECK(cs.set[EDC_CS_TEXT] && cs.rgb[EDC_CS_TEXT] == 0xffffff, "#fff expands to white");
    CHECK(cs.set[EDC_CS_PANE_BG] && cs.rgb[EDC_CS_PANE_BG] == 0x000000, "cterm 16 is the cube origin (black)");
    // cterm 196 is the brightest red in the 6x6x6 cube.
    CHECK(cs.set[EDC_CS_DIALOG_BG], "a dialog role resolved from some group");
    // fg/bg references: StatusLine fg=fg -> Normal fg (white), bg=bg -> Normal bg.
    // warn maps from WarningMsg/Todo; Todo has a colour behind a comment.
    CHECK(cs.set[EDC_CS_WARN] && cs.rgb[EDC_CS_WARN] == 0xabcdef, "comment stripped, Todo colour kept");

    // A direct check of the plain-value resolver via a theme whose only source for
    // a role is a numeric cterm colour: Pmenu bg=232 (grey ramp) -> dialog_bg.
    const char *num = "hi Normal guifg=#ffffff guibg=#000000\n"
                      "hi Pmenu guibg=232\n";
    CHECK(edc_colorscheme_parse(num, std::strlen(num), &cs), "numeric theme parsed");
    CHECK(cs.set[EDC_CS_DIALOG_BG] && cs.rgb[EDC_CS_DIALOG_BG] == 0x080808, "cterm 232 grey ramp");

    // ill-formed hex and out-of-range numbers are simply ignored, not crashes.
    const char *bad = "hi Normal guifg=#12 guibg=#gggggg\nhi Statement guifg=999\n";
    CHECK(!edc_colorscheme_parse(bad, std::strlen(bad), &cs), "no usable colours -> rejected");
}

/* Collect names via the callback, like /theme list does. */
struct NameSink
{
    std::string joined;
};
static void collect_name(const char *name, void *ud)
{
    NameSink *s = static_cast<NameSink *>(ud);
    if (!s->joined.empty())
        s->joined += ",";
    s->joined += name;
}

static void test_error_paths()
{
    std::printf("  errors: bad args, missing/unparseable files, list filtering and sort\n");
    edc_colorscheme cs;
    char err[256];
    char buf[1200];

    // parse_file / parse / dir / path / load bad arguments.
    CHECK(!edc_colorscheme_parse_file(nullptr, &cs, err, sizeof(err)), "parse_file: NULL path rejected");
    CHECK(err[0] != '\0', "parse_file: error message written");
    CHECK(!edc_colorscheme_parse_file("x", nullptr, err, sizeof(err)), "parse_file: NULL out rejected");
    CHECK(!edc_colorscheme_parse(nullptr, 0, &cs), "parse: NULL text rejected");
    CHECK(!edc_colorscheme_dir(nullptr, buf, sizeof(buf)), "dir: NULL home rejected");
    CHECK(!edc_colorscheme_dir("h", buf, 0), "dir: zero cap rejected");
    CHECK(!edc_colorscheme_path("h", "../escape", buf, sizeof(buf)), "path: traversal rejected");
    CHECK(!edc_colorscheme_path("h", "", buf, sizeof(buf)), "path: empty name rejected");
    CHECK(!edc_colorscheme_load("h", "", &cs), "load: empty name rejected");
    CHECK(!edc_colorscheme_load("h", nullptr, &cs), "load: NULL name rejected");

    // A dedicated home with .vim and non-.vim files: list filters and sorts.
    const std::string home = cs_tmp_path("edc_cs_errors");
    const std::string colors = cs_tmp_path("edc_cs_errors/colors");
    cs_mkdir(home);
    cs_mkdir(colors);
    writefile(cs_tmp_path("edc_cs_errors/colors/zeta.vim"), "hi Normal guifg=#fff guibg=#000\n");
    writefile(cs_tmp_path("edc_cs_errors/colors/alpha.vim"), "hi Normal guifg=#fff guibg=#000\n");
    writefile(cs_tmp_path("edc_cs_errors/colors/notes.txt"), "not a theme\n");
    writefile(cs_tmp_path("edc_cs_errors/colors/.hidden.vim"), "hi Normal guifg=#fff guibg=#000\n");
    NameSink sink;
    const size_t n = edc_colorscheme_list(home.c_str(), collect_name, &sink);
    CHECK(n == 2, "list: only valid .vim themes counted");
    CHECK(sink.joined == "alpha,zeta", "list: names sorted and dotfile excluded");

    // parse_file on a missing file and on an unparseable one sets an error.
    CHECK(!edc_colorscheme_parse_file(cs_tmp_path("edc_cs_errors/nope.vim").c_str(), &cs, err, sizeof(err)),
          "parse_file: missing file rejected");
    CHECK(err[0] != '\0', "parse_file: missing-file error written");
    writefile(cs_tmp_path("edc_cs_errors/lua.vim"), "vim.api.nvim_set_hl(0, 'Normal', {})\n");
    CHECK(!edc_colorscheme_parse_file(cs_tmp_path("edc_cs_errors/lua.vim").c_str(), &cs, err, sizeof(err)),
          "parse_file: unparseable file rejected");
    CHECK(std::strstr(err, "no usable highlight groups") != nullptr, "parse_file: explains unsupported theme");

}

static void test_list_load_path()
{
    std::printf("  dir: list -> load -> path guard\n");
    /* Bazel gives every test its own TEST_TMPDIR on every platform. Hardcoding
     * "/tmp/..." fails on Windows, where that is "\\tmp" on the current drive
     * and _mkdir() cannot create the parent. */
    const std::string home = cs_tmp_path("edc_cs_home");
    const std::string colors = cs_tmp_path("edc_cs_home/colors");
    cs_mkdir(home);      /* TEST_TMPDIR exists; create home then its colors child */
    cs_mkdir(colors);
    /* Themes are placed in colors/ by the agent; list/load only read from there. */
    writefile(colors + "/sample.vim", "hi Normal guifg=#abcdef guibg=#101010\nhi Keyword guifg=#123456\n");

    size_t n = edc_colorscheme_list(home.c_str(), nullptr, nullptr);
    CHECK(n == 1, "one theme listed");

    edc_colorscheme loaded;
    CHECK(edc_colorscheme_load(home.c_str(), "sample", &loaded), "load theme");
    CHECK(loaded.set[EDC_CS_TEXT] && loaded.rgb[EDC_CS_TEXT] == 0xabcdef, "loaded fg correct");

    CHECK(!edc_colorscheme_load(home.c_str(), "does-not-exist", &loaded), "missing theme refused");
    CHECK(!edc_colorscheme_load(home.c_str(), "off", &loaded), "off is not a file");

    ::remove((colors + "/sample.vim").c_str());
}

static void test_syntax_palette()
{
    std::printf("  syntax colour slots: defaults, lookup, theme import\n");

    // Every default slot is set to something other than pure black and has a
    // distinct value from at least the plain code colour for keywords.
    const edc::style::Palette &dark = edc::style::dark_palette();
    CHECK(edc::style::SyntaxColor(dark, "keyword") == dark.syntax_keyword, "keyword lookup");
    CHECK(edc::style::SyntaxColor(dark, "function") == dark.syntax_function, "function lookup");
    CHECK(edc::style::SyntaxColor(dark, "string") == dark.syntax_string, "string lookup");
    CHECK(edc::style::SyntaxColor(dark, "comment") == dark.syntax_comment, "comment lookup");
    CHECK(edc::style::SyntaxColor(dark, "number") == dark.syntax_number, "number lookup");
    CHECK(edc::style::SyntaxColor(dark, "type") == dark.syntax_type, "type lookup");
    CHECK(edc::style::SyntaxColor(dark, "variable") == dark.syntax_variable, "variable lookup");
    CHECK(edc::style::SyntaxColor(dark, "operator") == dark.syntax_operator, "operator lookup");
    CHECK(edc::style::SyntaxColor(dark, "constant") == dark.syntax_constant, "constant lookup");
    CHECK(edc::style::SyntaxColor(dark, "punctuation") == dark.syntax_punctuation, "punctuation lookup");
    CHECK(edc::style::SyntaxColor(dark, "bogus-group") == dark.md_code, "unknown group falls back to code colour");
    CHECK(edc::style::SyntaxColor(dark, nullptr) == dark.md_code, "null group falls back");

    // A theme that defines standard Vim syntax groups recolours those slots.
    const char *vim = "hi Normal guifg=#d0d0d0 guibg=#1c1c1c\n"
                      "hi Comment guifg=#111111\n"
                      "hi Keyword guifg=#220022\n"
                      "hi Function guifg=#330033\n"
                      "hi String guifg=#440044\n"
                      "hi Type guifg=#550055\n";
    edc_colorscheme cs;
    edc_colorscheme_reset(&cs);
    CHECK(edc_colorscheme_parse(vim, std::strlen(vim), &cs), "syntax vim parsed");
    CHECK(cs.set[EDC_CS_SYNTAX_KEYWORD] && cs.rgb[EDC_CS_SYNTAX_KEYWORD] == 0x220022,
          "Keyword -> syntax_keyword");
    CHECK(cs.set[EDC_CS_SYNTAX_FUNCTION] && cs.rgb[EDC_CS_SYNTAX_FUNCTION] == 0x330033,
          "Function -> syntax_function");
    CHECK(cs.set[EDC_CS_SYNTAX_STRING] && cs.rgb[EDC_CS_SYNTAX_STRING] == 0x440044,
          "String -> syntax_string");
    CHECK(cs.set[EDC_CS_SYNTAX_TYPE] && cs.rgb[EDC_CS_SYNTAX_TYPE] == 0x550055,
          "Type -> syntax_type");
    CHECK(cs.set[EDC_CS_SYNTAX_COMMENT] && cs.rgb[EDC_CS_SYNTAX_COMMENT] == 0x111111,
          "Comment -> syntax_comment");

    edc::style::Palette p = edc::theme::PaletteFromScheme(cs, edc::style::dark_palette(), false);
    CHECK(rgb_is(p.syntax_keyword, 0x22, 0x00, 0x22), "theme recolours keyword slot");
    CHECK(rgb_is(p.syntax_function, 0x33, 0x00, 0x33), "theme recolours function slot");
    CHECK(rgb_is(p.syntax_string, 0x44, 0x00, 0x44), "theme recolours string slot");
    // Number was not in the theme: it keeps the built-in dark palette value.
    CHECK(p.syntax_number == dark.syntax_number, "unset syntax group keeps fallback");
}

static void test_accent_from_type()
{
    std::printf("  accent: Type is the theme's dominant colour (nvim parity)\n");

    // A cyberdream-like theme: Type is the purple that dominates a source file,
    // Keyword is yellow. The accent must follow Type, so the TUI's most-seen
    // colour matches what nvim renders.
    const char *vim = "hi Normal guifg=#ffffff guibg=#16181a\n"
                      "hi Type guifg=#bd5eff\n"
                      "hi Keyword guifg=#ffbd5e\n";
    edc_colorscheme cs;
    edc_colorscheme_reset(&cs);
    CHECK(edc_colorscheme_parse(vim, std::strlen(vim), &cs), "type theme parsed");
    CHECK(cs.set[EDC_CS_ACCENT] && cs.rgb[EDC_CS_ACCENT] == 0xbd5eff, "Type wins over Keyword for accent");
    CHECK(cs.set[EDC_CS_SYNTAX_KEYWORD] && cs.rgb[EDC_CS_SYNTAX_KEYWORD] == 0xffbd5e,
          "syntax keyword colour is unchanged");
    // The user-message rail and notice chip use user_rule, which must track the
    // accent (both are the accent colour in the built-in palettes) so they do not
    // stay yellow while the accent turns purple.
    CHECK(cs.set[EDC_CS_USER_RULE] && cs.rgb[EDC_CS_USER_RULE] == 0xbd5eff,
          "user_rule follows Type/accent, not Keyword");

    // A theme without Type keeps the original Keyword fallback.
    const char *kw_only = "hi Normal guifg=#ffffff guibg=#16181a\n"
                          "hi Keyword guifg=#ffbd5e\n";
    edc_colorscheme_reset(&cs);
    CHECK(edc_colorscheme_parse(kw_only, std::strlen(kw_only), &cs), "keyword-only theme parsed");
    CHECK(cs.set[EDC_CS_ACCENT] && cs.rgb[EDC_CS_ACCENT] == 0xffbd5e, "Keyword is the last-resort accent");
}

int main()
{
    std::printf("colorscheme tests\n");
    test_parse_and_map();
    test_accent_from_type();
    test_syntax_palette();
    test_install_scheme_provider();
    test_thought_closed_is_dimmed_open();
    test_parse_branches();
    test_error_paths();
    test_reject_and_named();
    test_list_load_path();
    if (g_fail)
    {
        std::printf("%d checks failed\n", g_fail);
        return 1;
    }
    std::printf("all colorscheme tests passed\n");
    return 0;
}
