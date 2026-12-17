// StatusBarView 的右段丢弃策略单测 (纯函数, 无需终端/屏幕)。
//
// 页脚右端只留三样: "model <ctx icon> 45k/128k <sandbox icon>"; 图标即分隔符, 用空格隔开; 窄屏时从最前面往外丢
// 字段: 先丢 model, 再丢 ctx, 永远保留 sandbox。这里**不出现** shell:on|off 与 /help:
// 开关状态不是常驻信息（它的效果在输入行上体现），/help 挪进了输入框的 placeholder。
// 这条策略原来藏在 TUIWindow::RenderFooter() 里, 只能靠渲染整个窗口验证; 现在它是
// StatusBarView::RightText() 纯函数, 直接钉住。
//
// 另外钉住 ContextText(): 上下文容量那一格的格式 ("ctx 45k/128k" / 估算加 "~" /
// 无窗口时只给已用值)。

#include "edc_status_bar_view.hpp"
#include "ftxui/screen/string.hpp"

#include <cstdlib>
#include <iostream>
#include <string>

namespace
{

int g_failures = 0;

void Check(bool ok, const std::string &what)
{
    if (ok)
    {
        std::cout << "  ok   " << what << "\n";
        return;
    }
    std::cout << "  FAIL " << what << "\n";
    g_failures++;
}

const char *kFolder = "";
const char *kSbOn = "󰕥";
const char *kSbOff = "󰦞";
const char *kCtxIcon = "󰆼";
const char *kCtxHighIcon = "󱘺";
const char *kModelIcon = "";
const char *kCacheIcon = "";
const char *kSep = "  "; // two spaces between fields

const char *kLeft = "  /home/user/project";
const char *kModel = "gpt-x";
const std::string kModelField = std::string(kModelIcon) + " " + kModel;
const std::string kCtx = std::string(kCtxIcon) + " 45k/128k";
const int kLeftW = static_cast<int>(::ftxui::string_width(kLeft));

void TestWideShowsEverything()
{
    std::cout << "wide pane: model + the sandbox state, nothing else\n";
    // No context yet: the field is simply absent. Both sandbox states have to render.
    const std::string r =
        edc::ui::StatusBarView::RightText(80, kLeft, kModel, /*cache=*/"", /*ctx=*/"", /*sandbox_on=*/true);
    Check(r == kModelField + kSep + kSbOn, "all fields present (got: " + r + ")");
    Check(edc::ui::StatusBarView::RightText(80, kLeft, kModel, "", "", /*sandbox_on=*/false) ==
              kModelField + kSep + kSbOff,
          "the sandbox field reflects its flag");
    Check(r.find("shell:") == std::string::npos, "no shell switch cell (it is not a footer field)");
    Check(r.find("/help") == std::string::npos, "/help is not a footer field (it moved to the input)");
}

void TestWideWithContext()
{
    std::cout << "wide pane: the context field sits between model and the sandbox state\n";
    const std::string r = edc::ui::StatusBarView::RightText(80, kLeft, kModel, /*cache=*/"", kCtx, true);
    Check(r == kModelField + kSep + kCtx + kSep + kSbOn, "ctx shown (got: " + r + ")");
}

void TestNarrowDropsModelFirst()
{
    std::cout << "narrow pane: drop model, keep the sandbox state\n";
    const int pane = kLeftW + 1 + ::ftxui::string_width(kSbOn);
    const std::string r = edc::ui::StatusBarView::RightText(pane, kLeft, kModel, "", "", true);
    Check(r == kSbOn, "model dropped, the sandbox state kept (got: " + r + ")");
}

void TestContextDroppedBeforeSandbox()
{
    std::cout << "narrower pane: drop model then ctx, keep the sandbox state\n";
    const std::string cand = kCtx + kSep + kSbOn;
    const int pane = kLeftW + 1 + ::ftxui::string_width(cand) - 1;
    const std::string r = edc::ui::StatusBarView::RightText(pane, kLeft, kModel, "", kCtx, true);
    Check(r == kSbOn, "model + ctx dropped (got: " + r + ")");
}

void TestNarrowestKeepsTheSandboxState()
{
    std::cout << "narrowest pane: the sandbox state is the last thing to go (it never does)\n";
    for (int extra = 0; extra >= -4; extra--)
    {
        const int pane = kLeftW + 1 + ::ftxui::string_width(kSbOn) + extra;
        const std::string r = edc::ui::StatusBarView::RightText(pane, kLeft, kModel, "", kCtx, true);
        Check(r == kSbOn, "still just the sandbox state (pane " + std::to_string(pane) + ", got: " + r + ")");
    }
}

void TestEmptyModelNeverShowsAModelField()
{
    std::cout << "no model name: the sandbox state only\n";
    const std::string r = edc::ui::StatusBarView::RightText(80, kLeft, /*model=*/"", /*cache=*/"", "", true);
    Check(r == kSbOn, "empty model -> no leading field (got: " + r + ")");
}

void TestContextText()
{
    std::cout << "the context field reads as used/window, with a warning glyph near the fold line\n";
    Check(edc::ui::StatusBarView::ContextText(45000, false, 128000) == kCtx, "used + window");
    Check(edc::ui::StatusBarView::ContextText(45000, true, 128000) ==
              std::string(kCtxIcon) + " ~45k/128k",
          "an estimate wears a tilde");
    Check(edc::ui::StatusBarView::ContextText(45000, false, 0) == std::string(kCtxIcon) + " 45k",
          "no window -> used only");
    Check(edc::ui::StatusBarView::ContextText(0, false, 128000) == "", "nothing used -> hidden");
    // Near fold water line: used >= window - 16384 -> the warning glyph.
    Check(edc::ui::StatusBarView::ContextText(113000, false, 128000) ==
              std::string(kCtxHighIcon) + " 113k/128k",
          "near fold line -> warning glyph");
    Check(edc::ui::StatusBarView::ContextText(45000, false, 128000).find(kCtxHighIcon) == std::string::npos,
          "far from fold line -> normal glyph");
}

void TestCacheText()
{
    std::cout << "the cache field reads as the hit glyph + rate, clamped and hidden at zero\n";
    Check(edc::ui::StatusBarView::CacheText(8192, 6144) == std::string(kCacheIcon) + " 75.0%",
          "hit rate to one decimal");
    Check(edc::ui::StatusBarView::CacheText(8192, 1000) == std::string(kCacheIcon) + " 12.2%",
          "another rate keeps one decimal");
    Check(edc::ui::StatusBarView::CacheText(1000, 2000) == std::string(kCacheIcon) + " 100.0%",
          "an over-reported cache is clamped to 100%");
    Check(edc::ui::StatusBarView::CacheText(0, 100) == "", "no prompt -> hidden");
    Check(edc::ui::StatusBarView::CacheText(100, 0) == "", "no cache -> hidden");
}

void TestCacheFieldInFooter()
{
    std::cout << "the cache field sits between model and ctx, and drops before ctx\n";
    const std::string cache = std::string(kCacheIcon) + " 75.0%";
    const std::string r = edc::ui::StatusBarView::RightText(80, kLeft, kModel, cache, kCtx, true);
    Check(r == kModelField + kSep + cache + kSep + kCtx + kSep + kSbOn,
          "model + cache + ctx + sandbox (got: " + r + ")");

    // Narrowing drops from the front: model -> cache -> ctx, sandbox always kept.
    // Budget = pane - leftWidth - 1, so to keep exactly [cache, ctx, sandbox] set
    // pane so the budget equals that trio's width (one more drops its front field).
    const std::string cache_ctx_sb = cache + kSep + kCtx + kSep + kSbOn;
    int pane = kLeftW + 1 + ::ftxui::string_width(cache_ctx_sb);
    Check(edc::ui::StatusBarView::RightText(pane, kLeft, kModel, cache, kCtx, true) == cache_ctx_sb,
          "model dropped, cache kept");

    const std::string ctx_sb = kCtx + kSep + kSbOn;
    pane = kLeftW + 1 + ::ftxui::string_width(ctx_sb);
    Check(edc::ui::StatusBarView::RightText(pane, kLeft, kModel, cache, kCtx, true) == ctx_sb,
          "model + cache dropped, ctx kept");

    const auto fields = edc::ui::StatusBarView::RightFields(80, kLeft, kModel, cache, kCtx, true);
    Check(fields.size() == 4 && fields[1].icon == kCacheIcon && fields[1].text == "75.0%",
          "cache icon/text split in RightFields");
}

void TestLeftText()
{
    std::cout << "the left end is the folder icon + dir, or the hint in its place\n";
    Check(edc::ui::StatusBarView::LeftText("/home/x", "") == std::string(" ") + kFolder + " /home/x",
          "no hint -> folder icon + dir");
    Check(edc::ui::StatusBarView::LeftText("/home/x", "Ctrl+C again to quit") ==
              " Ctrl+C again to quit",
          "the hint replaces the dir (same corner)");
}

void TestWithRecovery()
{
    std::cout << "recovery marker prefixes the left text only when enabled\n";
    const std::string base = " /home/user/project";
#ifdef _WIN32
    _putenv_s("EDGECLAW_RECOVERY", "1");
#else
    setenv("EDGECLAW_RECOVERY", "1", 1);
#endif
    Check(edc::ui::StatusBarView::WithRecovery(base) == " RECOVERY ·" + base,
          "recovery marker present when env is set");
#ifdef _WIN32
    _putenv_s("EDGECLAW_RECOVERY", "");
#else
    unsetenv("EDGECLAW_RECOVERY");
#endif
    Check(edc::ui::StatusBarView::WithRecovery(base) == base,
          "no marker when env is absent");
}

void TestRightFields()
{
    std::cout << "right fields split icon from text and carry semantic flags for colouring\n";
    const std::string high_ctx = std::string(kCtxHighIcon) + " 113k/128k";
    const auto fields =
        edc::ui::StatusBarView::RightFields(80, kLeft, kModel, /*cache=*/"", high_ctx, /*sandbox_on=*/false);
    Check(fields.size() == 3, "three fields (got " + std::to_string(fields.size()) + ")");
    Check(fields[0].icon == kModelIcon && fields[0].text == kModel, "model icon/text split");
    Check(fields[1].icon == kCtxHighIcon && fields[1].text == "113k/128k" && fields[1].warn,
          "ctx high-water icon/text split + warn flag");
    Check(fields[2].icon == kSbOff && fields[2].bad && !fields[2].good, "sandbox-off -> bad flag");

    const auto ok_fields =
        edc::ui::StatusBarView::RightFields(80, kLeft, kModel, /*cache=*/"", kCtx, /*sandbox_on=*/true);
    Check(!ok_fields[1].warn, "normal ctx -> no warn flag");
    Check(ok_fields[2].good && !ok_fields[2].bad, "sandbox-on -> good flag");
}

} // namespace

int main()
{
    TestWideShowsEverything();
    TestWideWithContext();
    TestNarrowDropsModelFirst();
    TestContextDroppedBeforeSandbox();
    TestNarrowestKeepsTheSandboxState();
    TestEmptyModelNeverShowsAModelField();
    TestContextText();
    TestCacheText();
    TestCacheFieldInFooter();
    TestRightFields();
    TestLeftText();
    TestWithRecovery();

    if (g_failures == 0)
    {
        std::cout << "\nall passed\n";
        return 0;
    }
    std::cout << "\n" << g_failures << " FAILED\n";
    return 1;
}
