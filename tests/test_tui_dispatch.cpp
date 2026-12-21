// TUIWindow 的"喂通道消息"harness。
//
// 为什么需要它：通道消息进 TUI 的唯一入口是 `AppFacade::HandleChannelMessage`
// （P2 之前是 `TUIWindow::on_channel_adapter_send`）。适配器先**分类**
// （`edc_app_message_is_task_tree_changed` / `..._is_task_snapshot` / 其余按
// `port::ChatKind::{User,Tool,Thought,Reply,System}`）、再**取字段**
// （`edc_app_message_*`），翻成强类型事件后交给 `IChannelSink`（TUIWindow 实现）。
// 谓词本身有 `test_snapshot_claim.cpp` / `test_domain_policies.cpp` 钉住，但
// **分类 + 取字段这一段谁都没测过**：把 `edc_app_message_is_task_snapshot` 改成
// 恒 0，谓词测试不红、A/B 也不红（A/B 比的是状态机产物，不比屏幕）—— 于是
// "某类消息根本到不了它该去的 widget"这类故障没有任何判据。
//
// 这个 harness 把**真的** `struct edc_channel_message` 喂进**真的** TUIWindow
// （经它自己的 AppFacade），然后读屏幕（`OnRender()` 的帧）。它盖住的正是 A/B
// 看不到的那一层。
//
// 两个测试接缝：
//   1. `IAppFacade::HandleChannelMessage` 是公开的（生产路径注册的 C 回调最终
//      进这里），测试直接 `win.App()->HandleChannelMessage(m)` 喂一条真消息；
//   2. `EDGECLAW_TUI_NO_PULL=1` 让 `RequestTaskSnapshot()` 变 no-op —— 否则构造期
//      与回调里的拉取会经 app **异步**回包，而没 SetScreen() 时那回包内联在
//      runner 线程上（Post() 的 else 分支），会和本测试自己的断言抢同一个 widget。

#include "edc_tui_window.hpp"
#include "edc_state_store.h"
#include "edc_chat_bubble_page.hpp"
#include "edc_clipboard.hpp"
#include "edc_compat.h"
#include "edc_style.hpp"
#include "tui_dispatch_msgs.h"
#include "ftxui/component/mouse.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/screen.hpp"
#include "ftxui/screen/terminal.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <chrono>
#include <utility>

/* MSVC: <windows.h> defines RGB(r,g,b), which collides with the ftxui::Color::RGB
 * calls in the live-highlighting test below (C2589). We never use the Win32 macro. */
#ifdef RGB
#undef RGB
#endif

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

constexpr int kW = 100;
constexpr int kH = 40;

// 显示中的那个 session（测试自己点名要它，见 AdoptDisplayedSession()）。
constexpr const char *kShown = "harness-shown";
// 另一个 session：它的树/产出都不该出现在屏上。
constexpr const char *kOther = "harness-other";
// 首帧采纳那条用例用的 session：窗口启动时还没身份，由第一帧快照占位。
constexpr const char *kFirst = "harness-first";

// 临时 HOME + 最小 config：TUIWindow 的构造会真起一个 app
//
// 注意：本项目用 -fno-exceptions 编译（见 .bazelrc）。所以这里的文件系统调用一律用带
// error_code 的重载 —— 不带的那版失败时抛异常，而异常被关掉后它直接 abort，测试会死在
// 没有任何信息的地方。带 error_code 的版本返回错误码，下面统一用 Fail() 报出来。
bool SetupHome(std::string *out_home)
{
    const char *tmp = getenv("TEST_TMPDIR");
    if (!tmp || !*tmp)
        return false;

    const std::string home = std::string(tmp) + "/home";
    const std::string dir = home + "/.edgeclaw";

    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec)
    {
        std::cout << "  FAIL 建不出 " << dir << "：" << ec.message() << "\n";
        return false;
    }

    std::ofstream conf(dir + "/config.json");
    if (!conf)
        return false;
    // 明文 api_key（无 EDGECLAW_ENC: 前缀 → 不需要解密；EDGECLAW_MASTER_KEY 让
    // secret 模块不必问口令）。api_url 指向一个没人听的端口：本测试不跑 LLM。
    /* update_check=false: the release check runs on a worker thread and posts
     * its result through the facade trampoline. With no ftxui screen, Post()
     * runs inline on that thread, so the banner could land BETWEEN two FrameOf()
     * calls of ANY assertion and overwrite a character of the first chat row
     * (under ASan it reliably did: "HARNES|_SHOWN_LINE"). The banner is driven
     * deterministically in TestUpdateBanner instead. */
    conf << R"({"api_url":"https://127.0.0.1:1/v1/chat/completions",)"
            R"("model":"harness-model","api_key":"harness-plaintext-key","onboarded":true,"update_check":false})";
    conf.close();

    // 一个 prompt 模板：给补全弹层的 `/prompt <name>` 词表用（否则那份词表是空的）。
    const std::string prompts = dir + "/workspace/prompts";
    std::filesystem::create_directories(prompts, ec);
    if (ec)
    {
        std::cout << "  FAIL 建不出 " << prompts << "：" << ec.message() << "\n";
        return false;
    }
    std::ofstream pf(prompts + "/review.md");
    if (!pf)
        return false;
    pf << "---\ndescription: review the staged changes\n---\nReview the staged changes.\n";
    pf.close();

    // 一个 skill：给 `/skill <name>` 的词表用（与上面的模板同一套路）。
    const std::string skill = dir + "/workspace/skills/demo";
    std::filesystem::create_directories(skill, ec);
    if (ec)
    {
        std::cout << "  FAIL 建不出 " << skill << "：" << ec.message() << "\n";
        return false;
    }
    std::ofstream sf(skill + "/SKILL.md");
    if (!sf)
        return false;
    sf << "---\ndescription: a harness skill\n---\nbody\n";
    sf.close();

    setenv("HOME", home.c_str(), 1);
    /* libuv uv_os_homedir() prefers USERPROFILE on Windows, so a test that
     * relocates the home directory has to move both or it reads the real one. */
    setenv("USERPROFILE", home.c_str(), 1);
    setenv("EDGECLAW_MASTER_KEY", "harness-master-key", 1);
    setenv("EDGECLAW_TUI_NO_PULL", "1", 1); /* 接缝 2：构造期/回调里都不拉树 */
    *out_home = home;
    return true;
}

// ── 造一条真消息（生产路径用的是同一个构造器；那两个 sds 字段归 C 侧填）──────
// |type| 是 HARNESS_MSG_*（C++ 侧引不到 edc_config.h：它拉 sds）。
struct edc_channel_message *MakeMsg(int type, const char *content, const char *session_id, const char *header = nullptr,
                                    int from_active_task = 0, const char *highlight_lang = nullptr)
{
    return harness_msg_new(type, content, session_id, header, from_active_task, highlight_lang);
}

void Feed(edc::TUIWindow &win, struct edc_channel_message *m)
{
    /* P2: C 消息的分类/取字段已搬进 AppFacade, 窗口实现 IChannelSink。喂消息的
     * 缝因此从 static on_channel_adapter_send 换成端口的适配器入口
     * (App()->HandleChannelMessage) —— 与生产路径注册的是同一段翻译逻辑。 */
    win.App()->HandleChannelMessage(m);
    /* 生产路径由通道在回调之后释放（edc_channel_actor_handle）；测试里消息归调用方。 */
    harness_msg_free(m);
}

// ── 读屏幕：帧 ────────────────────────────────────────────────────────────
// 先渲染两遍再取第三遍：ftxui 的测量在 render 阶段提交，首帧是暂态
// （见 tests/test_task_widget.cpp 的同一个套路）。
std::string FrameOf(edc::TUIWindow &win)
{
    auto make_screen = [] {
        return ::ftxui::Screen::Create(::ftxui::Dimension::Fixed(kW), ::ftxui::Dimension::Fixed(kH));
    };
    ::ftxui::Screen screen = make_screen();
    for (int pass = 0; pass < 3; pass++)
    {
        screen = make_screen();
        ::ftxui::Render(screen, win.OnRender());
    }

    std::string frame;
    for (int y = 0; y < kH; y++)
    {
        for (int x = 0; x < kW; x++)
        {
            const std::string &cell = screen.CellAt(x, y).character;
            frame += cell.empty() ? " " : cell;
        }
        frame += "\n";
    }
    return frame;
}

bool Has(const std::string &frame, const std::string &needle)
{
    return frame.find(needle) != std::string::npos;
}

// The input prompt is a static "❯ " marker (U+276F); the mode is shown by the badge on the top
// rule. Both names are kept because different tests describe their intent differently, but they
// are the same glyph now.
const char *kPromptMsg = "\xE2\x9D\xAF"; // ❯ U+276F
const char *kPromptCmd = "\xE2\x9D\xAF"; // ❯ U+276F
const char *kUnread = "\xEF\x94\xAB";    //  U+F52B unread marker

/* 界面 chrome 不许夹中文。只查 CJK 区间 (CJK 统一表意 / 全角标点 / 中日韩符号),
 * 箱子与箭头 (● ▸ ▾ … ❯ ·) 不在其中, 所以这个谓词能直接用在整帧上。 */
bool HasCJK(const std::string &frame)
{
    for (size_t i = 0; i + 2 < frame.size(); i++)
    {
        const unsigned char *p = reinterpret_cast<const unsigned char *>(frame.data()) + i;
        if (p[0] < 0xE0)
            continue;
        const unsigned cp = ((p[0] & 0x0Fu) << 12) | ((p[1] & 0x3Fu) << 6) | (p[2] & 0x3Fu);
        if ((cp >= 0x3000 && cp <= 0x303F) || (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0xFF00 && cp <= 0xFFEF))
            return true;
    }
    return false;
}

std::string SnapJson(const char *session_id, const char *task_desc)
{
    std::string json = R"({"session_id":")";
    json += session_id;
    json += R"(","session_name":"harness","message_count":1,"created_at":"2026-09-16 05:00:00","groups":[)"
            R"({"id":"1","kind":"user","member_count":1,"msg_count":1,"orphaned":false,"fg":true,)"
            R"("tokens_total":3,"tasks":[{"id":"4242","state":"IDLE","leader":true,"active":true,)"
            R"("desc":")";
    json += task_desc;
    json += R"(","tokens_prompt":1,"tokens_completion":2,"tokens_total":3,"tokens_cached":0}]}]})";
    return json;
}

// 同 SnapJson，但把前台 active task 的状态设成 |state|（用来驱动工作态：只有
// 处理态才让 working_ 立起来）。
std::string SnapJsonState(const char *session_id, const char *task_desc, const char *state)
{
    std::string json = R"({"session_id":")";
    json += session_id;
    json += R"(","session_name":"harness","message_count":1,"created_at":"2026-09-16 05:00:00","groups":[)"
            R"({"id":"1","kind":"user","member_count":1,"msg_count":1,"orphaned":false,"fg":true,)"
            R"("tokens_total":3,"ctx_tokens":45000,"tasks":[{"id":"4242","state":")";
    json += state;
    json += R"(","leader":true,"active":true,"desc":")";
    json += task_desc;
    json += R"(","tokens_prompt":1,"tokens_completion":2,"tokens_total":3,"tokens_cached":0}]}]})";
    return json;
}

// 同 SnapJsonState，但带上 end —— 侧栏字形与启动提示都靠它。
std::string SnapJsonEnd(const char *session_id, const char *task_id, const char *state, const char *end)
{
    std::string json = R"({"session_id":")";
    json += session_id;
    json += R"(","session_name":"harness","message_count":1,"created_at":"2026-09-16 05:00:00","groups":[)"
            R"({"id":"1","kind":"user","member_count":1,"msg_count":1,"orphaned":false,"fg":true,)"
            R"("tokens_total":3,"ctx_tokens":45000,"tasks":[{"id":")";
    json += task_id;
    json += R"(","state":")";
    json += state;
    json += R"(","end":")";
    json += end;
    json += R"(","leader":true,"active":false,"desc":"hint task","tokens_prompt":1,"tokens_completion":2,)"
            R"("tokens_total":3,"tokens_cached":0}]}]})";
    return json;
}

// 同 SnapJsonEnd，但 active 由调用方给：用来造"在后台跑完"的任务（active=false
// 才会计入 unread，见 TaskTreeModel::Apply）。
std::string SnapJsonTask(const char *session_id, const char *task_id, const char *desc, const char *state, bool active)
{
    std::string json = R"({"session_id":")";
    json += session_id;
    json += R"(","session_name":"harness","message_count":1,"created_at":"2026-09-16 05:00:00","groups":[)"
            R"({"id":"1","kind":"user","member_count":1,"msg_count":1,"orphaned":false,"fg":true,)"
            R"("tokens_total":3,"ctx_tokens":45000,"tasks":[{"id":")";
    json += task_id;
    json += R"(","state":")";
    json += state;
    json += R"(","leader":true,"active":)";
    json += active ? "true" : "false";
    json += R"(,"desc":")";
    json += desc;
    json += R"(","has_output":true,"tokens_prompt":1,"tokens_completion":2,"tokens_total":3,"tokens_cached":0}]}]})";
    return json;
}

int CountOf(const std::string &hay, const std::string &needle)
{
    int n = 0;
    for (size_t p = hay.find(needle); p != std::string::npos; p = hay.find(needle, p + needle.size()))
        n++;
    return n;
}

// 让窗口把 |session_id| 当成"正在显示的那一棵" —— 走的是生产路径的同一条：
// tree-changed(reason=active) ⇒ LoadChatTranscript() ⇒ current_session_id_ = sid。
void AdoptDisplayedSession(edc::TUIWindow &win, const char *session_id)
{
    Feed(win, MakeMsg(HARNESS_MSG_TASK_TREE_CHANGED, "active", session_id));
}

// ── 各条断言 ──────────────────────────────────────────────────────────────

// 首帧采纳：窗口还没采纳任何 session（current_session_id_ 为空）时，第一帧快照
// 自证身份并占位 —— 这条盖住 TUIWindow 里那段采纳接缝，是"不再同步读 session 仓库"
// 的判据。**必须先于 AdoptDisplayedSession() 跑**（那时才真的没身份）。
//
// 第二条断言是这条测试的要害：采纳一旦没发生（身份一直空着），下面的 kOther 也会被
// 当成"第一帧"收下，于是它上屏 —— 所以"别人的树没出现"正是"身份真的立住了"的证据。
void TestFirstSnapshotIsAdopted(edc::TUIWindow &win)
{
    std::cout << "首帧采纳（未采纳时第一帧自证身份）\n";

    Feed(win, MakeMsg(HARNESS_MSG_TASK_SNAPSHOT, SnapJson(kFirst, "HARNESS_FIRST_TASK").c_str(), kFirst));
    Check(Has(FrameOf(win), "HARNESS_FIRST_TASK"), "未采纳时第一帧 → 采纳并上屏");

    Feed(win, MakeMsg(HARNESS_MSG_TASK_SNAPSHOT, SnapJson(kOther, "HARNESS_XTRA_TASK").c_str(), kOther));
    const std::string frame = FrameOf(win);
    Check(!Has(frame, "HARNESS_XTRA_TASK"), "采纳之后别人的树 → 丢弃（身份立住了）");
    Check(Has(frame, "HARNESS_FIRST_TASK"), "第一帧的树还在");
}

// v23 tab 条：喂一条 SESSION_TABS 回复（和真实 actor 回传同形），断言 tab 名上屏。
// 这条盖住 SESSION_TABS → dispatcher → SessionModel.tabs → RenderTabBar 的整条渲染链。
void TestSessionTabsRender(edc::TUIWindow &win)
{
    std::cout << "Session tab 条渲染 (nvim chrome 带)\n";
    // Short names so they fit the fixed 18-column tab width (long names are truncated by design).
    // The ACTIVE tab is the SECOND one (id=kShown == displayed): this exercises the separator
    // on its left edge, which must be part of the highlight block.
    const std::string payload =
        std::string("[{\"session_id\":\"") + kOther +
        "\",\"name\":\"BTAB_OTH\",\"is_active\":false}," +
        "{\"session_id\":\"" + kShown + "\",\"name\":\"BTAB_ACT\",\"is_active\":true}]";
    Feed(win, MakeMsg(HARNESS_MSG_SESSION_TABS, payload.c_str(), nullptr));
    const std::string frame = FrameOf(win);
    Check(Has(frame, "BTAB_ACT"), "active tab 名字上屏");
    Check(Has(frame, "BTAB_OTH"), "另一个 tab 名字也上屏");

    // Chrome band on the darker backdrop: the row stands apart from the chat's pane_bg by using
    // window_bg, inactive labels are grey, and the selected tab is a clearly brighter block.
    auto screen = ::ftxui::Screen::Create(::ftxui::Dimension::Fixed(kW), ::ftxui::Dimension::Fixed(kH));
    for (int pass = 0; pass < 3; pass++)
    {
        screen = ::ftxui::Screen::Create(::ftxui::Dimension::Fixed(kW), ::ftxui::Dimension::Fixed(kH));
        ::ftxui::Render(screen, win.OnRender());
    }
    // The session id is shown in the tab row itself (ids here start with "harn", clipped to the
    // 4-col field). Read row 0 only -- other rows contain "harness" from earlier test messages.
    std::string tab_row;
    for (int x = 0; x < screen.dimx(); ++x)
    {
        const std::string &ch = screen.CellAt(x, 0).character;
        tab_row += ch.empty() ? " " : ch;
    }
    Check(tab_row.find("ha-") != std::string::npos, "tab 行上显示 session id (id-name 格式)");
    // No gap: "ha-BTAB..." (id dash name), not "ha- BTAB...".
    Check(tab_row.find("ha-B") != std::string::npos, "id 和 name 用 - 连接且紧贴 (3-dev)");
    const auto &pal = edc::style::palette();
    const ftxui::Color selected_bg = ftxui::Color::Interpolate(0.34f, pal.window_bg, pal.text);
    const size_t a = frame.find("BTAB_ACT");
    const size_t b = frame.find("BTAB_OTH");
    bool active_filled = false, active_bold = false, active_italic = false, active_white_ink = false;
    bool inactive_on_band = false, inactive_dim_ink = false;
    if (a != std::string::npos)
        for (size_t x = a; x < a + std::string("BTAB_ACT").size() && x < (size_t)screen.dimx(); ++x)
        {
            const auto &c = screen.CellAt((int)x, 0);
            if (c.background_color == selected_bg) active_filled = true;
            if (c.bold) active_bold = true;
            if (c.italic) active_italic = true;
            if (c.foreground_color == ftxui::Color::RGB(255, 255, 255)) active_white_ink = true;
        }
    if (b != std::string::npos)
        for (size_t x = b; x < b + std::string("BTAB_OTH").size() && x < (size_t)screen.dimx(); ++x)
        {
            const auto &c = screen.CellAt((int)x, 0);
            if (c.background_color == pal.window_bg) inactive_on_band = true;
            if (c.foreground_color == pal.text_dim) inactive_dim_ink = true;
        }
    Check(active_filled && active_bold, "active tab = 更亮底色块 + 加粗 (nvim TabLineSel)");
    Check(active_italic, "active tab 字是 italic");
    Check(active_white_ink, "active tab 字用高亮白色 (nvim TabLineSel)");
    Check(inactive_on_band && inactive_dim_ink, "inactive tab = 深色带底 + 灰字 (nvim TabLine)");
    Check(pal.window_bg != pal.pane_bg, "tab 带底色(window_bg) 与 chat 底色(pane_bg) 有色差");

    bool stale_indicator = false, thin_sep = false;
    int icon_count = 0;
    bool icon_purple = false;
    for (int x = 0; x < screen.dimx(); ++x)
    {
        const auto &c = screen.CellAt(x, 0);
        if (c.character == "▐") stale_indicator = true;
        if (c.character == "▏") thin_sep = true;
        if (c.character == "󰬚")
        {
            icon_count++;
            if (c.foreground_color == pal.accent) icon_purple = true;
        }
    }
    Check(!stale_indicator, "去掉了冗余的 ▐ 竖光柱 (icon 已承担当前标记)");
    Check(icon_count == 2, "每个 tab 有 session icon (实测 " + std::to_string(icon_count) + ")");
    Check(icon_purple, "active tab 的 icon 直接用主题 accent (跟随 colorscheme)");
    Check(thin_sep, "tab 之间有 ▏ thin 分隔 (bufferline separator_style=thin)");

    // Equal width: count the run of selected_bg columns starting at the active icon.
    int active_cols = 0;
    bool started = false;
    for (int x = 0; x < screen.dimx(); ++x)
    {
        const auto &c = screen.CellAt(x, 0);
        if (!started && c.character == "󰬚" && c.background_color == selected_bg) started = true;
        if (started && c.background_color != selected_bg) break;
        if (started) active_cols++;
    }
    Check(active_cols == 18, "每个 tab 等宽 18 列 (实测 " + std::to_string(active_cols) + ")");

    // The active tab is the second one: its left separator must also carry the highlight colour,
    // otherwise a dark sliver appears on the left edge of the selected block.
    bool sep_highlighted = false;
    for (int x = 1; x < screen.dimx(); ++x)
    {
        const auto &sep = screen.CellAt(x, 0);
        if (sep.character == "▏" && sep.background_color == selected_bg &&
            screen.CellAt(x + 1, 0).background_color == selected_bg)
            sep_highlighted = true;
    }
    Check(sep_highlighted, "active tab 左侧分隔也属于高亮块 (无暗缝)");

    // nvim draws no rule beneath the tabline; row 1 is chat content, not a full-width line.
    int rule_cells = 0;
    for (int x = 0; x < screen.dimx(); ++x)
        if (screen.CellAt(x, 1).character == "─") rule_cells++;
    Check(rule_cells < kW / 2, "tab 带下方没有分隔横线 (实测 " + std::to_string(rule_cells) + " 格)");

    // Drive the session-navigation keymap actions with two tabs present. Ctrl+N/P resolve to
    // session.next/prev and Ctrl+W to session.close; each sends a command through the actor.
    // Assert the keys are consumed (they are window-level, not left to the input box).
    Check(win.OnEvent(::ftxui::Event::CtrlN), "Ctrl+N (next session) is consumed");
    Check(win.OnEvent(::ftxui::Event::CtrlP), "Ctrl+P (prev session) is consumed");
    Check(win.OnEvent(::ftxui::Event::CtrlW), "Ctrl+W (close session) is consumed");
}

// A running session uses the busy glyph with a breathing colour instead of the idle glyph.
void TestBusyTabIcon(edc::TUIWindow &win)
{
    std::cout << "busy tab 图标 + 呼吸\n";
    const std::string payload =
        std::string("[{\"session_id\":\"") + kOther + "\",\"name\":\"BTAB_IDLE\",\"is_active\":false}," +
        "{\"session_id\":\"" + kShown + "\",\"name\":\"BTAB_BUSY\",\"is_active\":true,\"busy\":true}]";
    Feed(win, MakeMsg(HARNESS_MSG_SESSION_TABS, payload.c_str(), nullptr));
    auto screen = ::ftxui::Screen::Create(::ftxui::Dimension::Fixed(kW), ::ftxui::Dimension::Fixed(kH));
    for (int pass = 0; pass < 3; pass++)
    {
        screen = ::ftxui::Screen::Create(::ftxui::Dimension::Fixed(kW), ::ftxui::Dimension::Fixed(kH));
        ::ftxui::Render(screen, win.OnRender());
    }
    // Both states use the same glyph and the same base hue (md_h5); the busy one breathes in that
    // hue (md_h5 <-> its dim version), the idle one is plain dim grey. So busy is simply NOT grey.
    int glyph_count = 0;
    bool busy_non_grey = false;
    bool idle_dim_colour = false;
    const auto &pal = edc::style::palette();
    for (int x = 0; x < screen.dimx(); ++x)
    {
        const auto &c = screen.CellAt(x, 0);
        if (c.character != "󰬚") continue;
        glyph_count++;
        if (c.foreground_color != pal.text_dim) busy_non_grey = true;
        if (c.foreground_color == pal.text_dim) idle_dim_colour = true;
    }
    Check(glyph_count == 2, "两个 tab 都用同一 session 图标 (实测 " + std::to_string(glyph_count) + ")");
    Check(idle_dim_colour, "空闲 tab 图标用暗色");
    Check(busy_non_grey, "运行中 tab 图标用自己的颜色呼吸 (非灰)");

    // Clean up: restore an all-idle tab list so later cases are unaffected.
    Feed(win, MakeMsg(HARNESS_MSG_SESSION_TABS,
                      (std::string("[{\"session_id\":\"") + kShown + "\",\"name\":\"BTAB_ACT\",\"is_active\":true}]").c_str(),
                      nullptr));
}

// 快照 → 侧栏。**这条是 task 558 那个 M1 缺口的判据**：分类器坏掉时它必须红。
void TestSnapshotReachesSidebar(edc::TUIWindow &win)
{
    std::cout << "快照 → 侧栏\n";
    Feed(win, MakeMsg(HARNESS_MSG_TASK_SNAPSHOT, SnapJson(kShown, "HARNESS_ALPHA_TASK").c_str(), kShown));
    const std::string frame = FrameOf(win);
    Check(Has(frame, "HARNESS_ALPHA_TASK"), "本 session 的树进了侧栏");
    Check(Has(frame, "4242"), "任务 id 也在");
}

// 别人的树 → 丢弃（SnapshotIsForSession 这条线不能绕过去）。
void TestForeignSnapshotDropped(edc::TUIWindow &win)
{
    std::cout << "快照（别人的 session）→ 丢弃\n";
    Feed(win, MakeMsg(HARNESS_MSG_TASK_SNAPSHOT, SnapJson(kOther, "HARNESS_BETA_TASK").c_str(), kOther));
    const std::string frame = FrameOf(win);
    Check(!Has(frame, "HARNESS_BETA_TASK"), "别人的树没上屏");
    Check(Has(frame, "HARNESS_ALPHA_TASK"), "我自己的树还在");
}

// 活产出：显示中的 session 的 active task 才上屏；同 session 的非 active 静默；
// 后台 session 的产出也不上屏（RouteLiveOutput + 转录分流）。
void TestLiveOutputRouting(edc::TUIWindow &win)
{
    std::cout << "活产出路由\n";

    {
        Feed(win, MakeMsg(HARNESS_MSG_RESP, "HARNESS_SHOWN_LINE", kShown, nullptr, /*from_active_task=*/1));
        Check(Has(FrameOf(win), "HARNESS_SHOWN_LINE"), "本 session 的 active task 产出 → 上屏");
    }
    {
        Feed(win, MakeMsg(HARNESS_MSG_RESP, "HARNESS_INACTIVE_LINE", kShown, nullptr, /*from_active_task=*/0));
        Check(!Has(FrameOf(win), "HARNESS_INACTIVE_LINE"), "同 session 的非 active task 产出 → 静默");
    }
    {
        Feed(win, MakeMsg(HARNESS_MSG_RESP, "HARNESS_BG_LINE", kOther, nullptr, /*from_active_task=*/1));
        Check(!Has(FrameOf(win), "HARNESS_BG_LINE"), "后台 session 的产出 → 不上屏");
    }
}

// 实时工具输出带语言标签时，气泡应显示语法高亮（与重启回放一致）。
void TestLiveToolOutputHighlighting(edc::TUIWindow &win)
{
    std::cout << "实时工具输出语法高亮\n";
    struct FixedPalette : edc::style::IPalette
    {
        edc::style::Palette p;
        explicit FixedPalette(edc::style::Palette q) : p(std::move(q)) {}
        const edc::style::Palette &colors() const override { return p; }
    };
    edc::style::Palette p = edc::style::palette();
    const ftxui::Color number_color = ftxui::Color::RGB(0, 0, 255);
    const ftxui::Color keyword_color = ftxui::Color::RGB(255, 0, 0);
    p.syntax_number = number_color;
    p.syntax_keyword = keyword_color;
    auto provider = std::make_shared<FixedPalette>(p);
    edc::style::SetPaletteProvider(provider);

    // 一条完整 C 片段：既有 number 也有 keyword，且 <=14 行（展开态）。
    Feed(win, MakeMsg(HARNESS_MSG_TOOL, "int main() { return 42; }", kShown, "read_file x.c",
                      /*from_active_task=*/1, /*highlight_lang=*/"c"));
    auto screen = ftxui::Screen::Create(::ftxui::Dimension::Fixed(kW), ::ftxui::Dimension::Fixed(kH));
    for (int pass = 0; pass < 3; pass++)
    {
        screen = ftxui::Screen::Create(::ftxui::Dimension::Fixed(kW), ::ftxui::Dimension::Fixed(kH));
        ::ftxui::Render(screen, win.OnRender());
    }
    bool has_number = false, has_keyword = false;
    for (int y = 0; y < screen.dimy(); ++y)
        for (int x = 0; x < screen.dimx(); ++x)
        {
            const ftxui::Color c = screen.CellAt(x, y).foreground_color;
            if (c == number_color) has_number = true;
            if (c == keyword_color) has_keyword = true;
        }
    Check(has_number, "实时 tool 输出的 number 有语法高亮");
    Check(has_keyword, "实时 tool 输出的 keyword 有语法高亮");

    edc::style::SetPaletteProvider(nullptr);
}

// 工具/思考/系统消息各归各位（kind 映射），todowrite 的 TOOL 不进对话区。
void TestKindRouting(edc::TUIWindow &win)
{
    std::cout << "kind 映射\n";
    {
        Feed(win, MakeMsg(HARNESS_MSG_TOOL, "HARNESS_TOOL_LINE", kShown, "exec_shell", /*from_active_task=*/1));
        Check(Has(FrameOf(win), "HARNESS_TOOL_LINE"), "工具输出 → 上屏");
    }
    {
        Feed(win, MakeMsg(HARNESS_MSG_TOOL, "HARNESS_TODO_LINE", kShown, "todowrite", /*from_active_task=*/1));
        Check(!Has(FrameOf(win), "HARNESS_TODO_LINE"), "todowrite 的 TOOL → 不进对话区（只看侧栏）");
    }
    {
        Feed(win, MakeMsg(HARNESS_MSG_THOUGHT, "HARNESS_THOUGHT_LINE", kShown, nullptr, /*from_active_task=*/1));
        const std::string frame = FrameOf(win);
        // 思考是一枚**折叠**开关（edc_message.cpp:123 的 "Thought" label）：上屏的证据
        // 是那枚开关出现在对话区，内容要用户展开才渲染 —— 所以这里断言标签，不断言正文。
        Check(Has(frame, "Thought"), "思考 → 上屏（折叠态，只露出开关标签）");
        Check(!Has(frame, "HARNESS_THOUGHT_LINE"), "折叠态不显示正文（展开才显示）");
    }
    {
        Feed(win, MakeMsg(HARNESS_MSG_SYS, "HARNESS_SYS_LINE", kShown, nullptr, /*from_active_task=*/1));
        Check(Has(FrameOf(win), "HARNESS_SYS_LINE"), "系统消息 → 上屏");
    }
}

// 兜底：认不出来的消息什么都不做（Kind::None → `default: return`）。
void TestUnknownMessageIgnored(edc::TUIWindow &win)
{
    std::cout << "未知消息 → 不动屏\n";
    const std::string before = FrameOf(win);
    Feed(win, MakeMsg(HARNESS_MSG_GARBAGE, "HARNESS_UNKNOWN_LINE", kShown));
    const std::string after = FrameOf(win);
    Check(before == after, "帧逐字节不变");
    Check(!Has(after, "HARNESS_UNKNOWN_LINE"), "内容没上屏");
}

// ── "任务建成" 事件：用户输入由 kernel 画上屏 ────────────────────────────────
// 用户敲的那条在 Submit 时立刻回显（前端自己画 —— 不建 task 的输入没有事件，
// 否则它什么都显示不出来）；它属于哪个 task 则由 kernel 说的算：任务建成那一刻
// 发"任务建成"事件，带 task_id + 用户原文，前端拿原文认出屏幕上那条气泡、把
// task_id 打上去。前端从前按转录顺序推断归属，那既依赖展示闸门、又会被"前端写
// 输入 / scheduler 收尾上一个任务"的跨线程顺序骗到。
//
// 这一条把整条链走通：侧栏选中一个 task（过滤生效）→ 敲一条输入（回显但没有归属，
// 回显立刻上屏；归属来自快照（task 自己的 raw_input，见 test_chat_filter），不经过
// 任何事件。会话用 harness 自己造的那个：scheduler 解析不到它，于是**不会有真的
// 任务被建**，测试是确定性的（不跟 app 的线程赛跑）。

// 用键盘事件把 |text| 敲进输入框并回车（Submit 走的是生产路径上的同一入口）。
void TypeAndSubmit(edc::TUIWindow &win, const std::string &text)
{
    for (char c : text)
        win.OnEvent(::ftxui::Event::Character(std::string(1, c)));
    win.OnEvent(::ftxui::Event::Return);
}

// 帧里包含 |needle| 的那一行，以及该行上 |glyph| 所在的列（找不到返回 {-1,-1}）。
std::pair<int, int> FindCell(const std::string &frame, const std::string &needle, const std::string &glyph)
{
    int row = 0;
    size_t pos = 0;
    while (pos <= frame.size())
    {
        const size_t end = frame.find('\n', pos);
        const std::string line = end == std::string::npos ? frame.substr(pos) : frame.substr(pos, end - pos);
        if (line.find(needle) != std::string::npos)
        {
            const size_t col = line.find(glyph);
            if (col != std::string::npos)
                return {static_cast<int>(col), row};
        }
        if (end == std::string::npos)
            break;
        row++;
        pos = end + 1;
    }
    return {-1, -1};
}

// The column of the FIRST row containing |needle|'s own text (not a glyph on that
// row), i.e. where the text itself starts. Used to locate the sidebar by its
// "Todos" header, which never appears in a chat bubble.
int ColumnOfText(const std::string &frame, const std::string &needle)
{
    size_t pos = 0;
    while (pos <= frame.size())
    {
        const size_t end = frame.find('\n', pos);
        const std::string line = end == std::string::npos ? frame.substr(pos) : frame.substr(pos, end - pos);
        const size_t col = line.find(needle);
        if (col != std::string::npos)
            return static_cast<int>(col);
        if (end == std::string::npos)
            break;
        pos = end + 1;
    }
    return -1;
}

// 终端失焦再回来（DECSET 1004 的 focus-in = CSI I）：这条报告必须被窗口吃掉、
// 不能落进输入框变成字符，也不能改动草稿。它会唤醒主循环重画一帧 —— 那一帧把
// ftxui 的 caret 位置/形状/可见性序列重新发给终端，用户不必再点一下输入框。
void TestFocusInRestoresCaret(edc::TUIWindow &win)
{
    std::cout << "切回窗口：focus-in 报告被吃掉且不改草稿\n";

    const std::string draft = "HARNESS_FOCUS_DRAFT";
    for (char c : draft)
        win.OnEvent(::ftxui::Event::Character(std::string(1, c)));
    Check(Has(FrameOf(win), draft), "打字后草稿在输入框里");

    // ftxui 的 terminal_input_parser 把 CSI I 原样交给 Event::Special（I=0x49 是
    // 合法 CSI 终止字节且没有重映射），所以窗口收到的是 "\x1b[I"。
    const auto focus_in = ::ftxui::Event::Special("\x1b[I");
    Check(win.OnEvent(focus_in), "focus-in 报告被窗口吃掉");
    const std::string after = FrameOf(win);
    Check(Has(after, draft), "focus-in 不改动草稿（没被当字符打字）");
    Check(!Has(after, "\x1b[I"), "focus-in 序列没被画到屏幕上");

    // 收尾：清掉草稿，别把脏输入留给后面的用例。提交后 draft 仍会以用户气泡
    // 出现在聊天区，所以不能拿整帧含不含它判断输入框 —— 看占位符有没有回来。
    win.OnEvent(::ftxui::Event::Return);
    Check(Has(FrameOf(win), "Type a message"), "提交后输入框清空（占位符回来）");
}

int RowOf(const std::string &frame, const std::string &needle);

// Alt+Enter 在输入框里应插入真实换行，而不是提交/被吞掉。终端把 Alt+Enter 编成好几种
// 键序列，全部都要变成草稿里的 '\n'：
//   - ESC+CR (raw 模式 Enter=CR) / ESC+LF：ftxui 合成 Special({27,13/10})
//   - kitty CSI-u：ESC [ 13 ; 3 u（3=Alt），以及 13;3:3u 扩展形式
//   - xterm modifyOtherKeys：ESC [ 27 ; 3 ; 13 ~
// 键序列以 Event::Special 的原始字节喂进窗口（与 ftxui 解析出来的一致）。
void TestAltEnterInsertsNewline(edc::TUIWindow &win)
{
    std::cout << "Alt+Enter 在输入框里插入换行\n";

    struct Encoding
    {
        const char *name;
        std::string bytes;
    };
    const Encoding encodings[] = {
        {"ESC+CR", std::string({27, 13})},
        {"ESC+LF", std::string({27, 10})},
        {"kitty CSI-u 13;3u", "\x1b[13;3u"},
        {"kitty CSI-u >13;3u", "\x1b[>13;3u"},
        {"kitty CSI-u 13;3:3u", "\x1b[13;3:3u"},
        {"xterm modifyOtherKeys", "\x1b[27;3;13~"},
    };

    int idx = 0;
    for (const auto &enc : encodings)
    {
        const std::string tag = "ALT_" + std::to_string(idx);
        const std::string first = tag + "_ONE";
        const std::string second = tag + "_TWO";
        ++idx;

        // 清掉上一条用例的草稿，确保断言针对新草稿。
        win.OnEvent(::ftxui::Event::Return);

        for (char c : first)
            win.OnEvent(::ftxui::Event::Character(std::string(1, c)));

        const auto alt = ::ftxui::Event::Special(enc.bytes);
        Check(win.OnEvent(alt), (std::string("Alt+Enter(") + enc.name + ") 事件被消费").c_str());
        for (char c : second)
            win.OnEvent(::ftxui::Event::Character(std::string(1, c)));

        const std::string frame = FrameOf(win);
        Check(Has(frame, first) && Has(frame, second),
              (std::string(enc.name) + ": 两行草稿都在").c_str());
        // 若没插入换行，两行会拼在同一行。
        Check(RowOf(frame, second) > RowOf(frame, first),
              (std::string(enc.name) + ": 第二行在下一行（插入了换行）").c_str());
    }
    // 收尾：提交清掉最后一条草稿。
    win.OnEvent(::ftxui::Event::Return);
    Check(Has(FrameOf(win), "Type a message"), "最后一条用例提交后输入框清空");
}

// A re-bound input-class action must actually fire on its new key, and the old key must stop
// firing it. Rebind submit from <CR> to <C-K>, reload, and drive real events through OnEvent.
void TestRebindTakesEffect(edc::TUIWindow &win)
{
    std::cout << "输入类按键改绑后生效\n";
    const bool set_ok = edc_state_store_keybinding_set("submit", "<C-K>", "normal", true);
    Check(set_ok, "改绑 submit → <C-K> 写入 store");
    win.ReloadKeymap();

    // Type a draft, then press the NEW key: it must submit (input box cleared).
    for (char c : std::string("REBIND_ONE"))
        win.OnEvent(::ftxui::Event::Character(std::string(1, c)));
    Check(!Has(FrameOf(win), "Type a message"), "草稿在输入框里");
    win.OnEvent(::ftxui::Event::CtrlK);
    Check(Has(FrameOf(win), "Type a message"), "新键 <C-K> 触发提交（输入框清空）");

    // The OLD key <CR> must no longer submit: type another draft and press Enter, the draft stays.
    for (char c : std::string("REBIND_TWO"))
        win.OnEvent(::ftxui::Event::Character(std::string(1, c)));
    Check(!Has(FrameOf(win), "Type a message"), "第二条草稿在输入框里");
    win.OnEvent(::ftxui::Event::Return);
    Check(!Has(FrameOf(win), "Type a message"), "旧键 <CR> 不再提交（草稿仍在）");

    // Clean up: restore defaults so later cases see the original bindings.
    win.OnEvent(::ftxui::Event::CtrlK); // submit the leftover draft via the still-bound key
    edc_state_store_keybinding_reset("submit");
    win.ReloadKeymap();
}

void TestUserInputIsEchoedImmediately(edc::TUIWindow &win)
{
    std::cout << "用户输入立刻回显（归属不由前端管）\n";

    TypeAndSubmit(win, "HARNESS_ECHO_LINE");
    Check(Has(FrameOf(win), "HARNESS_ECHO_LINE"), "敲下就上屏");

    // 归属不发往任何一个 task: 输入那条气泡不带 task id。
    const std::string frame = FrameOf(win);
    Check(Has(frame, "4242"), "侧栏里 task 行照旧");

    // 界面的固定文案是英文的 (与仓库注释的语言无关): 输入框占位符、footer 的
    // `/help` 提示符。footer 在窄帧里会被裁掉, 所以除了点名那两句, 再加一条整帧
    // 无 CJK 的守卫 —— 它同时钉住"以后新加的 chrome 也不许夹中文"。
    Check(Has(frame, "Type a message"), "输入框占位符是英文的");
    Check(!HasCJK(frame), "整帧无中文 (chrome 全英文)");
}

// ── `/task history` / `/group history` 的载荷 → 气泡 ──────────────────────
// 载荷是 kernel 给的 (scheduler 的 task->turns), 前端只做"拆成气泡 + 用 render 字段
// 决定渲染方式"。这里喂真载荷, 断言那几条消息真的落到了对话区。
void TestTaskHistoryPayloadBecomesBubbles(edc::TUIWindow &win)
{
    const char *task_payload =
        "{\"kind\":\"task\",\"id\":\"77\",\"input\":\"HIST_INPUT_MARKER\",\"messages\":["
        "{\"role\":\"user\",\"content\":\"HIST_INPUT_MARKER\",\"render\":\"plain\"},"
        "{\"role\":\"assistant\",\"content\":\"HIST_REPLY_MARKER\",\"render\":\"plain\"},"
        "{\"role\":\"assistant\",\"content\":\"\",\"tool_calls\":[{\"function\":{\"name\":\"read_file\"}}]},"
        "{\"role\":\"tool\",\"name\":\"HIST_TOOL_MARKER\",\"content\":\"int main(){}\",\"render\":\"plain\"}]}";
    Feed(win, MakeMsg(HARNESS_MSG_TASK_HISTORY, task_payload, "", ""));
    std::string frame = FrameOf(win);
    Check(Has(frame, "HIST_INPUT_MARKER"), "task 载荷: 第一条 user 消息上屏");
    Check(Has(frame, "HIST_REPLY_MARKER"), "task 载荷: assistant 消息上屏");
    Check(Has(frame, "read_file"), "task 载荷: 只有 tool_calls 的消息画成一行调用");
    Check(Has(frame, "HIST_TOOL_MARKER"), "task 载荷: tool 消息的工具名上屏");

    /* 组载荷: 每个成员一块, 块首是它那条输入。 */
    const char *group_payload =
        "{\"kind\":\"group\",\"id\":\"1\",\"tasks\":["
        "{\"id\":\"5\",\"input\":\"GRP_A_INPUT\",\"messages\":[{\"role\":\"user\",\"content\":\"GRP_A_MSG\"}]},"
        "{\"id\":\"6\",\"input\":\"GRP_B_INPUT\",\"messages\":[{\"role\":\"user\",\"content\":\"GRP_B_MSG\"}]}]}";
    Feed(win, MakeMsg(HARNESS_MSG_TASK_HISTORY, group_payload, "", ""));
    frame = FrameOf(win);
    Check(Has(frame, "GRP_A_INPUT") && Has(frame, "GRP_A_MSG"), "组载荷: 第一个成员一块");
    Check(Has(frame, "GRP_B_INPUT") && Has(frame, "GRP_B_MSG"), "组载荷: 第二个成员一块");

    /* 坏载荷 (不是 JSON) 不能把前端打崩, 也不能画出半个人。 */
    Feed(win, MakeMsg(HARNESS_MSG_TASK_HISTORY, "not json at all", "", ""));
    frame = FrameOf(win);
    Check(!Has(frame, "not json at all"), "坏载荷: 什么都不画");

    /* 只看模式: 历史替换对话区, 实时产出不再上屏, Esc 回到实时流 (重放转录)。 */
    Feed(win, MakeMsg(HARNESS_MSG_TASK_HISTORY, task_payload, "", ""));
    frame = FrameOf(win);
    Check(Has(frame, "HIST_REPLY_MARKER"), "只看模式: 历史替换了对话区");
    Check(win.InHistoryView(), "只看模式: 视图状态位立起来了");
    Check(!Has(frame, "Type a message"), "只看模式: 输入框消失");
    Check(Has(frame, "History · Esc to go back"), "只看模式: 历史面板徽标是英文的");
    Check(!HasCJK(frame), "只看模式: 整帧无中文");
    Check(win.OnEvent(::ftxui::Event::Character("x")) && win.OnEvent(::ftxui::Event::Return),
          "只看模式: 字符与回车都被吞掉 (不可输入)");
    Feed(win, MakeMsg(HARNESS_MSG_RESP, "LIVE_WHILE_HISTORY_MARKER", "", ""));
    frame = FrameOf(win);
    Check(!Has(frame, "LIVE_WHILE_HISTORY_MARKER"), "只看模式: 实时产出不上屏");
    Check(win.OnEvent(::ftxui::Event::Escape), "Esc 被吃掉");
    frame = FrameOf(win);
    Check(!Has(frame, "HIST_REPLY_MARKER"), "Esc 之后历史内容消失");
    /* BUG m376: history 期间到达的实时消息, Esc 之后必须仍在聊天区。
     * 旧实现把这条消息在 dispatcher 丢弃 (或混进 history model 后被快照覆盖),
     * Esc 只恢复进入前的快照 → 它永远不出现。这条断言在修复前必红。 */
    Check(Has(frame, "LIVE_WHILE_HISTORY_MARKER"), "Esc 之后 history 期间到达的实时消息仍在聊天区");
    /* "回到实时流"的可观测判据 = 实时产出又能上屏 (转录重放发生在 harness 里看不到文件那一侧)。 */
    Feed(win, MakeMsg(HARNESS_MSG_RESP, "LIVE_AFTER_ESC_MARKER", "", ""));
    frame = FrameOf(win);
    Check(!win.InHistoryView(), "Esc 之后视图状态位落下");
    Check(Has(frame, "LIVE_AFTER_ESC_MARKER"), "Esc 之后实时产出又上屏");
    Check(Has(frame, "LIVE_WHILE_HISTORY_MARKER"), "新实时产出没把 history 期间那条挤掉");

    /* m376: 再进一次 history —— 独立的只读视图必须干净重建, 不能带上一次
     * 的内容, 也不能把 live 消息混进来; Esc 之后 live 内容仍在。 */
    const char *second_payload =
        "{\"kind\":\"task\",\"id\":\"88\",\"input\":\"\",\"messages\":["
        "{\"role\":\"assistant\",\"content\":\"HIST_SECOND_MARKER\",\"render\":\"plain\"}]}";
    Feed(win, MakeMsg(HARNESS_MSG_TASK_HISTORY, second_payload, "", ""));
    frame = FrameOf(win);
    Check(Has(frame, "HIST_SECOND_MARKER"), "再进 history: 显示新的历史内容");
    Check(!Has(frame, "HIST_REPLY_MARKER") && !Has(frame, "LIVE_WHILE_HISTORY_MARKER"),
          "再进 history: 没有上一次的历史内容, 也没有 live 消息混进来");
    Feed(win, MakeMsg(HARNESS_MSG_RESP, "LIVE_SECOND_HISTORY_MARKER", "", ""));
    Check(win.OnEvent(::ftxui::Event::Escape), "第二次 Esc 被吃掉");
    frame = FrameOf(win);
    Check(!Has(frame, "HIST_SECOND_MARKER"), "第二次 Esc 之后历史内容消失");
    Check(Has(frame, "LIVE_WHILE_HISTORY_MARKER") && Has(frame, "LIVE_SECOND_HISTORY_MARKER"),
          "第二次 history 期间到达的实时消息也在");
}

// 帧里包含 |needle| 的那一行的行号（找不到返回 -1）。
int RowOf(const std::string &frame, const std::string &needle)
{
    int row = 0;
    size_t pos = 0;
    while (pos <= frame.size())
    {
        const size_t end = frame.find('\n', pos);
        const std::string line = end == std::string::npos ? frame.substr(pos) : frame.substr(pos, end - pos);
        if (line.find(needle) != std::string::npos)
            return row;
        if (end == std::string::npos)
            break;
        row++;
        pos = end + 1;
    }
    return -1;
}

// |row| 那一行的内容（超界返回空串）。
std::string LineOf(const std::string &frame, int row)
{
    if (row < 0)
        return "";
    int r = 0;
    size_t pos = 0;
    while (pos <= frame.size())
    {
        const size_t end = frame.find('\n', pos);
        if (r == row)
            return end == std::string::npos ? frame.substr(pos) : frame.substr(pos, end - pos);
        if (end == std::string::npos)
            break;
        r++;
        pos = end + 1;
    }
    return "";
}

// ── 输入框的命令补全弹层 ────────────────────────────────────────────────────
// 打 "/" 弹家族、"ta" 收敛、Tab 补全、Esc 关掉；Enter 默认仍是 Submit，只在上下浏览过
// 列表之后变成"选中"（见下面 TestPaletteEnterPicks）。
// ── 未读标记：读过的途径不止 `/task output` ────────────────────────────────
// 后台任务跑完 → 侧栏一枚 ``（unread）。原来只有 `/task output|status|fg` 会清掉它，
// 可 `/task history` 同样是"读它的产出"的途径 —— 整个转录（含最后那条 output）就摆在
// 眼前，标记却还留着，等于让用户去敲第二条命令才能消掉一个已经看过的提示。
//
// 判据落在屏幕上：`` 出现在那行 task 里 => 未读；消失 => 已读。
void TestHistoryMarksTaskRead(edc::TUIWindow &win)
{
    std::cout << "未读标记：/task history 也算读过了\n";
    const char *kUnreadTask = "UNREAD_TASK_DESC";

    /* 跑起来 → 后台结束：这是 unread 的产生条件（非 active + 进入终态）。 */
    Feed(win, MakeMsg(HARNESS_MSG_TASK_SNAPSHOT, SnapJsonTask(kShown, "4242", kUnreadTask, "LLM_PROCESSING", false).c_str(),
                      kShown));
    Feed(win, MakeMsg(HARNESS_MSG_TASK_SNAPSHOT, SnapJsonTask(kShown, "4242", kUnreadTask, "COMPLETED", false).c_str(),
                      kShown));
    Check(Has(FrameOf(win), std::string(kUnread) + " 4242"), "后台跑完 → 侧栏出现未读标记");

    /* 读它的 history（走生产路径：结构化载荷 → RenderTaskHistory）。 */
    const char *payload =
        R"({"kind":"task","id":"4242","input":"UNREAD_INPUT","messages":[)"
        R"({"role":"assistant","content":"UNREAD_OUTPUT_MARKER","render":"plain"}]})";
    Feed(win, MakeMsg(HARNESS_MSG_TASK_HISTORY, payload, "", ""));
    const std::string frame = FrameOf(win);
    Check(Has(frame, "UNREAD_OUTPUT_MARKER"), "history 里能看到它的产出");
    Check(!Has(frame, std::string(kUnread) + " 4242"), "看过 history → 未读标记消失（不必再敲 /task output）");

    /* Esc 回到实时流；标记不能复活（终态任务不会再"结束一次"）。 */
    Check(win.OnEvent(::ftxui::Event::Escape), "Esc 被吃掉");
    Check(!Has(FrameOf(win), std::string(kUnread) + " 4242"), "回到实时流后仍未读标记");
}

void TestCommandPalette(edc::TUIWindow &win)
{
    std::cout << "输入框补全弹层\n";
    auto type = [&](const char *s) {
        for (const char *p = s; *p; p++)
            win.OnEvent(::ftxui::Event::Character(std::string(1, *p)));
    };

    // 起点：输入框是空的（上一条输入用例提交后清空了它）。
    type("/");
    {
        const std::string f = FrameOf(win);
        Check(Has(f, "/task") && Has(f, "/session") && Has(f, "/group"), "裸 / 先列三个容器家族");
        Check(Has(f, "Tab complete"), "带了提示行");

        // 面板是输入框**上方**的一块，而且在输入框的**上分割线之上**（中间正好隔着那条
        // 规则线）—— 不然它会看起来像输入框长高了。
        const int input_row = RowOf(f, kPromptCmd);
        const int hint_row = RowOf(f, "Tab complete");
        Check(input_row >= 0 && hint_row >= 0 && hint_row < input_row, "补全列表在输入框上方");
        Check(input_row - hint_row == 2 && LineOf(f, input_row - 1).find("─") != std::string::npos,
              "列表在上分割线之上（两者之间隔着规则线）");
    }

    // 唯一命中一个家族（"/ta" -> /task）时直接列出它的子命令 —— 家族那一行只是把名字和
    // 简介再念一遍，没有用处。
    type("ta");
    {
        const std::string f = FrameOf(win);
        Check(Has(f, "/task new"), "唯一命中一个家族 -> 直接列出子命令");
        Check(!Has(f, "create, inspect and control tasks"), "家族行的简介不再单独占一行");
        Check(!Has(f, "/session"), "无关家族被过滤");

        // 同一件事在 10 行子的列表上也成立（面板最多 8 行 + 提示行）。
        const int hint_row = RowOf(f, "Tab complete");
        const int prompt_row = RowOf(f, kPromptCmd);
        Check(hint_row >= 0 && prompt_row >= 0 && prompt_row - hint_row == 2 &&
                  LineOf(f, prompt_row - 1).find("─") != std::string::npos,
              "子命令列表在上分割线之上");
    }

    // Tab 一次只补一个词：'/ta' -> '/task '（列表继续列出子命令）。
    win.OnEvent(::ftxui::Event::Tab);
    {
        const std::string f = FrameOf(win);
        Check(Has(f, std::string(kPromptCmd) + " /task "), "Tab 补成了一个词：'/task '");
        Check(Has(f, "Tab complete") && Has(f, "/task new"), "列表还在，继续列子命令");
    }
    // 再按一次才落到高亮那一行的下一个词；此时已无可补 -> 同一次 Tab 收起。
    win.OnEvent(::ftxui::Event::Tab);
    {
        const std::string f = FrameOf(win);
        Check(Has(f, std::string(kPromptCmd) + " /task new"), "再一次 Tab 取高亮行的下一个词");
        Check(!Has(f, "Tab complete"), "无可再补 -> 同一次 Tab 收起列表");
    }

    // Esc 仍然只是关列表、内容留着：重新开一次验证。
    win.OnEvent(::ftxui::Event::Return); // 提交上一条，输入清空
    type("/task");
    Check(Has(FrameOf(win), "Tab complete"), "重新敲 /task 又开出子命令列表");
    win.OnEvent(::ftxui::Event::Escape);
    {
        const std::string f = FrameOf(win);
        Check(!Has(f, "Tab complete"), "Esc 关掉弹层");
        Check(Has(f, "/task"), "输入内容留着");
    }

    // Tab 补到"最后一个"时，同一次 Tab 就是"就这个了"：列表当即收起，不再多按一次。
    // 先提交上一条把输入清空，再从干净状态走一遍。
    win.OnEvent(::ftxui::Event::Return);
    type("/model");
    win.OnEvent(::ftxui::Event::Tab); // -> "/model "
    win.OnEvent(::ftxui::Event::Tab); // -> "/model search "，已无可补 -> 同一次即收起
    {
        const std::string f = FrameOf(win);
        Check(Has(f, "/model search"), "子命令 search 是独立的表行，能进补全列表");
        Check(Has(f, std::string(kPromptCmd) + " /model search "), "Tab 补到了 '/model search '");
        Check(!Has(f, "Tab complete"), "补到最后一个即收起（不再多按一次）");
    }

    // 收尾：把 '/model ' 提交掉，别把脏输入留给后面的用例。
    win.OnEvent(::ftxui::Event::Return);

    // "/session memo" 的子命令是独立的表行，所以它们能进补全列表并被 Tab 补上（以前它们挤
    // 在同一行的参数形状 "[show [id] | search <q> | ...]" 里，按整行前缀永远匹配不到）。
    type("/session memo ");
    {
        const std::string f = FrameOf(win);
        Check(Has(f, "/session memo show") && Has(f, "/session memo search") &&
                  Has(f, "/session memo curate") && Has(f, "/session memo compact"),
              "/session memo 的子命令进入补全列表");
    }
    win.OnEvent(::ftxui::Event::Tab);
    Check(Has(FrameOf(win), std::string(kPromptCmd) + " /session memo show"), "Tab 补到 '/session memo show '");
    win.OnEvent(::ftxui::Event::Escape);
    win.OnEvent(::ftxui::Event::Return); // 清空，别把脏输入留给后面的用例

    // `/prompt <name>`：它的参数词表来自 workspace/prompts/*.md 的模板名（harness 预置了
    // review.md）。模板名**从命令词打完那一刻**就在列表里（不必先打空格）。
    type("/prompt");
    Check(Has(FrameOf(win), "/prompt review"), "只打到 /prompt（还没空格）模板名已在列");
    Check(!Has(FrameOf(win), "/prompt <name>"), "占位行（/prompt <name> …）不再是候选");
    win.OnEvent(::ftxui::Event::Tab); // 先把命令词补完 -> "/prompt "
    Check(Has(FrameOf(win), std::string(kPromptCmd) + " /prompt "), "Tab 先补完命令词");
    {
        const std::string f = FrameOf(win);
        Check(Has(f, "/prompt review"), "空格之后模板名仍在");
        Check(Has(f, "review the staged changes"), "带上模板自己的 description");
    }
    win.OnEvent(::ftxui::Event::Tab);
    Check(Has(FrameOf(win), std::string(kPromptCmd) + " /prompt review "), "Tab 补全到模板名");
    win.OnEvent(::ftxui::Event::Return); // 收尾清空

    // `/skill <name>` 走同一条路：词表来自 workspace/skills/*/SKILL.md 的技能名（harness
    // 预置了 demo）。
    type("/skill");
    Check(Has(FrameOf(win), "/skill demo"), "只打到 /skill（还没空格）技能名已在列");
    Check(!Has(FrameOf(win), "/skill <name>"), "占位行（/skill <name> …）不再是候选");
    win.OnEvent(::ftxui::Event::Tab); // 先把命令词补完 -> "/skill "
    Check(Has(FrameOf(win), std::string(kPromptCmd) + " /skill "), "Tab 先补完命令词");
    {
        const std::string f = FrameOf(win);
        Check(Has(f, "/skill demo"), "空格之后技能名仍在");
        Check(Has(f, "a harness skill"), "带上技能自己的 description");
    }
    win.OnEvent(::ftxui::Event::Tab);
    Check(Has(FrameOf(win), std::string(kPromptCmd) + " /skill demo "), "Tab 补全到技能名");
    win.OnEvent(::ftxui::Event::Return); // 收尾清空
}
// 上下浏览过补全列表之后，Enter 是"就选这条"，不是发送：光标在列表里指着某一行，按下去
// 显然不是要把半截命令发出去。没浏览过（只是打字）时 Enter 照旧发送，`/help⏎` 那条老路不变。
void TestPaletteEnterPicks(edc::TUIWindow &win)
{
    std::cout << "补全列表里 Enter 是选中而不是发送\n";
    auto type = [&](const char *s) {
        for (const char *p = s; *p; p++)
            win.OnEvent(::ftxui::Event::Character(std::string(1, *p)));
    };
    // 输入行整行文本（行尾填充空格去掉）。
    auto input_line = [&](const std::string &f) {
        std::string line = LineOf(f, RowOf(f, kPromptCmd));
        // 行首是模式图标（prompt），从这里截取 —— 图标本身由 TestInputModeTag 钉。
        const size_t at = line.find(kPromptCmd);
        if (at != std::string::npos)
            line = line.substr(at);
        while (!line.empty() && line.back() == ' ')
            line.pop_back();
        return line;
    };

    const std::string empty_line = input_line(FrameOf(win));

    // 1) 只打字、没上下浏览：Enter 仍然是发送（输入清空、弹层收起）。
    type("/model");
    Check(Has(FrameOf(win), "Tab complete"), "敲 /model 弹出列表");
    win.OnEvent(::ftxui::Event::Return);
    Check(input_line(FrameOf(win)) == empty_line, "没浏览时 Enter 仍然发送（输入被清空）");

    // 2) 基准：'↓' 走一行后按 Tab，取到高亮那一行的补全结果。
    type("/task ");
    Check(Has(FrameOf(win), "Tab complete"), "敲 '/task ' 弹出子命令列表");
    win.OnEvent(::ftxui::Event::ArrowDown);
    win.OnEvent(::ftxui::Event::Tab);
    const std::string picked_by_tab = input_line(FrameOf(win));
    Check(picked_by_tab.size() > std::string(std::string(kPromptCmd) + " /task").size(), "Tab 落到了高亮那一行（实际 '" + picked_by_tab + "'）");
    win.OnEvent(::ftxui::Event::Return); // 清空，准备第二轮

    // 3) 同样 '↓' 走一行，这次按 Enter：结果与 Tab 完全相同，而且**没有发送**。
    type("/task ");
    win.OnEvent(::ftxui::Event::ArrowDown);
    win.OnEvent(::ftxui::Event::Return);
    const std::string picked_by_enter = input_line(FrameOf(win));
    Check(picked_by_enter == picked_by_tab,
          "浏览后 Enter 与 Tab 选中同一行（Enter '" + picked_by_enter + "' vs Tab '" + picked_by_tab + "'）");
    Check(picked_by_enter != empty_line, "而且没有发送：输入框没被清空");

    // 4) 选中改变了文本，"走列表"状态清零 —— 再按一次 Enter 才是发送。
    win.OnEvent(::ftxui::Event::Return);
    Check(input_line(FrameOf(win)) == empty_line, "再按一次 Enter 才发送（输入被清空）");

    // 5) 正在打的词还能再长的时候（'/tas' 的词是 '/task'），Enter 不能只补那个词：上下
    //    浏览过之后 Enter 采纳的是高亮那一行整条。这里落到第二行，结果是 '/task ' 加一个词。
    type("/tas");
    Check(Has(FrameOf(win), "Tab complete"), "敲 /tas 弹出 task 的子命令");
    win.OnEvent(::ftxui::Event::ArrowDown);
    win.OnEvent(::ftxui::Event::Return);
    const std::string picked_after_growing = input_line(FrameOf(win));
    Check(picked_after_growing.size() > std::string(std::string(kPromptCmd) + " /task ").size(),
          "Enter 采纳整行，不是只补一个词（实际 '" + picked_after_growing + "'）");
    win.OnEvent(::ftxui::Event::Return); // 清空
}

// 回翻历史时补全弹层不能抢走上下键。历史里只要有一条以 '/' 开头的条目（`/task new` 这种
// 太常见了），回翻到它时弹层就会弹出来并接管 ArrowUp/ArrowDown —— 于是历史就地卡死在
// 那条上，再往上是"在列表里移动"而不是"回翻更早的一条"。
void TestHistoryRecallKeepsArrows(edc::TUIWindow &win)
{
    std::cout << "历史回翻不被补全弹层抢键\n";
    auto type = [&](const char *s) {
        for (const char *p = s; *p; p++)
            win.OnEvent(::ftxui::Event::Character(std::string(1, *p)));
    };

    // 输入行整行文本（行尾填充空格去掉）。必须整行比：`<icon> /task` 是 `<icon> /task new`
    // 的前缀，用子串判定会让"根本没回翻"也通过。
    auto input_line = [&](const std::string &f) {
        std::string line = LineOf(f, RowOf(f, kPromptCmd));
        // 行首是模式图标（prompt），从这里截取 —— 图标本身由 TestInputModeTag 钉。
        const size_t at = line.find(kPromptCmd);
        if (at != std::string::npos)
            line = line.substr(at);
        while (!line.empty() && line.back() == ' ')
            line.pop_back();
        return line;
    };

    // 两条历史：较新的 `/task new`（本来会开弹层的那种），较旧的 `/model`（两者前缀无关，
    // 回翻了哪一条一眼能分辨）。
    type("/model");
    win.OnEvent(::ftxui::Event::Return);
    type("/task new");
    win.OnEvent(::ftxui::Event::Return);
    Check(!Has(FrameOf(win), "Tab complete"), "提交后输入框清空，弹层收着");
    // 空草稿时输入行长什么样（带 dim placeholder 提示语）：下面"回到草稿"就是回到它。
    const std::string empty_line = input_line(FrameOf(win));

    // 空输入框 -> ArrowUp 回翻到最近一条。
    win.OnEvent(::ftxui::Event::ArrowUp);
    {
        const std::string f = FrameOf(win);
        Check(input_line(f) == std::string(kPromptCmd) + " /task new", "上键回翻到最近一条 /task new（实际 '" + input_line(f) + "'）");
        Check(!Has(f, "Tab complete"), "回翻出来的命令不算在打字：弹层不弹");
    }

    // 关键：这一次上键必须继续走历史（以前被弹层吃掉了，历史就停在这儿）。
    win.OnEvent(::ftxui::Event::ArrowUp);
    {
        const std::string f = FrameOf(win);
        Check(input_line(f) == std::string(kPromptCmd) + " /model", "上键继续回翻更早的一条（实际 '" + input_line(f) + "'）");
        Check(!Has(f, "Tab complete"), "回翻期间弹层一直收着");
    }
    win.OnEvent(::ftxui::Event::ArrowDown);
    Check(input_line(FrameOf(win)) == std::string(kPromptCmd) + " /task new", "下键回到较新的一条");
    win.OnEvent(::ftxui::Event::ArrowDown);
    Check(input_line(FrameOf(win)) == empty_line,
          "再下键越过最新一条：回到空草稿（实际 '" + input_line(FrameOf(win)) + "'）");
    Check(!Has(FrameOf(win), "Tab complete"), "草稿是空的，弹层也不该弹");

    // 一开始编辑就离开历史态：弹层按正常规则回来。
    win.OnEvent(::ftxui::Event::ArrowUp); // 重新回翻 /task new
    win.OnEvent(::ftxui::Event::Backspace);
    {
        const std::string f = FrameOf(win);
        Check(input_line(f) == std::string(kPromptCmd) + " /task ne", "退格编辑了回翻出来的那一行（实际 '" + input_line(f) + "'）");
        Check(Has(f, "Tab complete") && Has(f, "/task new"), "一编辑，补全弹层就回来");
    }

    // 收尾：Esc 关弹层，退格清空，别把脏输入留给后面的用例。
    win.OnEvent(::ftxui::Event::Escape);
    for (int i = 0; i < 32; i++)
        win.OnEvent(::ftxui::Event::Backspace);
}

// The prompt is a static "❯ ", and the mode is carried by a badge on the top rule.
// It reads the same predicate dispatch uses, so the badge and Enter agree.
void TestInputModeTag(edc::TUIWindow &win)
{
    std::cout << "mode badge names the input type; the prompt stays a plain ❯\n";
    auto type = [&](const char *s) {
        for (const char *p = s; *p; p++)
            win.OnEvent(::ftxui::Event::Character(std::string(1, *p)));
    };
    auto clear = [&]() {
        for (int i = 0; i < 40; i++)
            win.OnEvent(::ftxui::Event::Backspace);
    };

    // The empty box has no badge: the rule above the prompt is a clean line and the prompt is "❯ ".
    clear();
    {
        const std::string f = FrameOf(win);
        Check(Has(f, std::string(kPromptMsg) + " "), "空输入时 prompt 是 ❯");
        const int prompt_row = RowOf(f, kPromptMsg);
        const std::string rule_line = prompt_row > 0 ? LineOf(f, prompt_row - 1) : "";
        Check(rule_line.find("message") == std::string::npos &&
                  rule_line.find("command") == std::string::npos,
              "空输入时顶行无 badge");
    }

    // A plain message shows the "message" badge.
    type("hello");
    Check(Has(FrameOf(win), std::string(kPromptMsg) + " hello"), "prompt 始终是 ❯");
    Check(Has(FrameOf(win), "message"), "普通消息显示 message 徽标");

    // The badge wears the notice chips' pairing: faint accent-tinted background with
    // body-colour ink (not accent ink, which would be the same hue as its own surface).
    {
        auto make_screen = [] {
            return ::ftxui::Screen::Create(::ftxui::Dimension::Fixed(kW), ::ftxui::Dimension::Fixed(kH));
        };
        ::ftxui::Screen screen = make_screen();
        for (int pass = 0; pass < 3; pass++)
        {
            screen = make_screen();
            ::ftxui::Render(screen, win.OnRender());
        }
        const int prompt_row = RowOf(FrameOf(win), kPromptMsg);
        const int badge_row = prompt_row - 1; // the rule above the prompt carries the badge
        bool saw_badge_bg = false, saw_badge_ink = false;
        const auto &pal = edc::style::palette();
        for (int x = 0; x < kW && badge_row >= 0; x++)
        {
            const auto &c = screen.CellAt(x, badge_row);
            if (c.background_color == edc::style::notice_surface_bg(pal))
                saw_badge_bg = true;
            if (c.character == "m" && c.foreground_color == edc::style::badge_text_color(pal))
                saw_badge_ink = true; // first letter of "message"
        }
        Check(saw_badge_bg, "mode badge sits on the notice-tinted background");
        Check(saw_badge_ink, "mode badge ink is dimmed body text, not glaring");
    }
    clear();

    // A command switches the badge to "command".
    type("/task");
    Check(Has(FrameOf(win), std::string(kPromptCmd) + " /task"), "命令时 prompt 仍是 ❯");
    Check(Has(FrameOf(win), "command"), "命令显示 command 徽标");
    clear();
}

// Startup uses an ordinary cursor-0 page; this must show the DB row.
void TestStartupPageLoadsDbTail(edc::TUIWindow &win)
{
    std::cout << "启动分页直接加载 DB 尾页\n";

    const char *lines[] = {"reply\t0\t\t\tSTARTUP_DB_TAIL_MARKER"};
    const int64_t seqs[] = {7};
    const std::string payload = edc::EncodeChatBubblePageReply(kShown, /*before_seq=*/0, lines, seqs, 1, false);
    Feed(win, MakeMsg(HARNESS_MSG_CHAT_BUBBLE_PAGE, payload.c_str(), "", kShown));
    Check(Has(FrameOf(win), "STARTUP_DB_TAIL_MARKER"), "cursor-0 启动页的 DB 行上屏");
}

// 键盘中断：Esc 只在有任务在跑时被吃掉（停下来）；Ctrl+C 第一次清空输入框、连按两次
// 才退出。Ctrl+C 不走 OnEvent（main() 的 CatchEvent 把它路由到 OnInterrupt）。
// The interrupted-task hint is now a durable sys bubble written at shutdown by the
// scheduler and read back through chat_bubbles -- the UI never generates it from a
// snapshot. Feed it as a DB page row and verify it shows with its session and gives a
// recovery hint; a bare INTERRUPTED snapshot must NOT conjure one.
void TestInterruptedStartupHint(edc::TUIWindow &win)
{
    std::cout << "启动提示：被中断的任务\n";

    const char *hint_lines[] = {"sys\t0\t\t\ttask 42 was interrupted — `/task resume 42` to continue it"};
    const int64_t hint_seqs[] = {9001};

    // Switch to another session and load its page, which carries the persisted hint.
    AdoptDisplayedSession(win, kOther);
    const std::string hint_page =
        edc::EncodeChatBubblePageReply(kOther, 0, hint_lines, hint_seqs, 1, false);
    Feed(win, MakeMsg(HARNESS_MSG_CHAT_BUBBLE_PAGE, hint_page.c_str(), "", kOther));
    // A snapshot with an INTERRUPTED task alone must NOT generate a second hint.
    Feed(win, MakeMsg(HARNESS_MSG_TASK_SNAPSHOT, SnapJsonEnd(kOther, "HARNESS_INT", "INTERRUPTED", "INTERRUPTED").c_str(),
                      kOther));
    {
        const std::string f = FrameOf(win);
        Check(CountOf(f, "was interrupted") == 1, "DB 页里的提示上屏");
        Check(Has(f, "/task resume"), "并给出恢复方式");
    }

    // Another snapshot for the same session: still exactly one (no UI regeneration).
    Feed(win, MakeMsg(HARNESS_MSG_TASK_SNAPSHOT, SnapJsonEnd(kOther, "HARNESS_INT", "INTERRUPTED", "INTERRUPTED").c_str(),
                      kOther));
    Check(CountOf(FrameOf(win), "was interrupted") == 1, "snapshot 不再重复生成提示");

    // Switch back: that session's page has no hint, so none shows (it lives in the DB
    // row, not in some global UI flag).
    AdoptDisplayedSession(win, kShown);
    const std::string shown_page = edc::EncodeChatBubblePageReply(kShown, 0, nullptr, nullptr, 0, false);
    Feed(win, MakeMsg(HARNESS_MSG_CHAT_BUBBLE_PAGE, shown_page.c_str(), "", kShown));
    Feed(win, MakeMsg(HARNESS_MSG_TASK_SNAPSHOT, SnapJsonEnd(kShown, "HARNESS_IDLE", "IDLE", "NONE").c_str(), kShown));
    Check(!Has(FrameOf(win), "was interrupted"), "提示随 session 的 DB 页走，换会话就没了");
}

void TestInterruptKeys(edc::TUIWindow &win)
{
    std::cout << "键盘中断：Esc 停任务 / Ctrl+C 两段退出\n";

    // 空闲：前台任务不是处理态 → 没有任务可停，Esc 放行。
    Feed(win, MakeMsg(HARNESS_MSG_TASK_SNAPSHOT, SnapJsonState(kShown, "HARNESS_ESC_IDLE", "IDLE").c_str(), kShown));
    Check(!win.OnEvent(::ftxui::Event::Escape), "空闲时 Esc 放行（没有任务可停）");

    // 前台任务进入处理态 → 工作态立起来，Esc 被吃掉。
    Feed(win, MakeMsg(HARNESS_MSG_TASK_SNAPSHOT, SnapJsonState(kShown, "HARNESS_ESC_BUSY", "LLM_PROCESSING").c_str(),
                      kShown));
    Check(win.OnEvent(::ftxui::Event::Escape), "忙时 Esc 被吃掉（停前台任务）");

    // Ctrl+C：第一次清空输入框（不退出），紧接着第二次才退出。
    const std::string draft = "HARNESS_CTRLC_DRAFT";
    for (char c : draft)
        win.OnEvent(::ftxui::Event::Character(std::string(1, c)));
    Check(Has(FrameOf(win), draft), "打字后草稿在输入框里");
    Check(!win.OnInterrupt(), "第一次 Ctrl+C 不退出");
    Check(!Has(FrameOf(win), draft), "第一次 Ctrl+C 清空输入框");
    Check(Has(FrameOf(win), "Ctrl+C again to quit"), "第一次 Ctrl+C 后提示再按一次退出");
    Check(win.OnInterrupt(), "紧接着第二次 Ctrl+C 退出");
}

} // namespace

void TestUpdateSurface(edc::TUIWindow &win)
{
    std::cout << "更新入口（横幅 / /update / 升级协调）\n";

    auto *app = win.App();

    /* 这份二进制在 bazel-bin 里，不在 ~/.local/bin —— 正是"不是安装器装的"那种情况。
     * 它必须说自己不能升级，而不是给一个必然失败的按钮。 */
    Check(!app->UpdateCanSelfUpgrade(), "构建树里的二进制报告自己不能自升级");

    /* 不能升级就不该开始：既不取脚本，也不起子进程。 */
    bool done_called = false;
    Check(!app->UpdateStart("v9.9.9", [&](bool, std::string) { done_called = true; }),
          "不能自升级时 update_start 直接拒绝");
    Check(!done_called, "被拒绝时完成回调不会被调用");

    /* 什么都没跑的时候取消是空操作，不是崩溃：Esc 在任何状态都能到达这里。 */
    app->UpdateCancel();
    Check(true, "没有升级在跑时取消是空操作");

    /* 手动命令是不能自升级时的兜底，所以它永远不能是空的。 */
    const std::string hint = app->UpdateManualHint();
    Check(!hint.empty(), "手动升级命令非空");
    Check(hint.find("releases") != std::string::npos || hint.find("install.") != std::string::npos,
          "手动命令指向 release 页或安装器");

    /* 构造之后再注册观察者是允许的（前端就是构造完才注册）。 */
    app->SetUpdateObserver([](std::string) {});
    Check(true, "构造后可以再注册更新观察者");
}

/* 横幅 / `/update` 弹框：驱动"检查找到版本"之后的那一段 UI。
 *
 * 从前这里靠构造期自动跑的 update check（本地假发布服务器 + 环境变量注入）。
 * 那条路径是异步的：worker 线程把结果经 AppFacade::UpdateFoundTrampoline
 * -> Post() 投递，而 harness 没有 ftxui screen，Post() 内联在那个 worker
 * 线程上。于是 banner 可能在任意两条断言之间落地，盖住聊天区首行的一个字符
 * （ASan 下实测 "HARNES|_SHOWN_LINE"），造成 PR Check 的 ASan job 随机红而
 * 同一 commit 的 Tests job 绿。
 *
 * 现在 harness 的 config 里 update_check=false，这里显式把结果喂进同一个
 * trampoline：覆盖的仍是"actor 回调 -> UI 线程 -> 横幅/对话框"这条生产路径，
 * 但时机完全确定。 */
void TestUpdateBanner(edc::TUIWindow &win)
{
    std::cout << "更新横幅（检查找到版本之后）\n";

    auto *app = win.App();
    /* TestUpdateSurface 换过 observer（它测的是"能重新注册"）；把它注册回
     * 窗口自己，然后走 facade 的 trampoline 投递 v9.9.9。 */
    app->SetUpdateObserver([&win](std::string tag) { win.OnUpdateFound(std::move(tag)); });
    app->EmitUpdateFoundForTest("v9.9.9");
    const std::string frame = FrameOf(win);

    Check(Has(frame, "v9.9.9"), "横幅上屏：检查找到的版本号出现了");
    Check(Has(frame, "is available"), "横幅说明了有新版本可用");
    Check(Has(frame, "/update"), "横幅提示用 /update 安装");

    /* `/update` 打开模态对话框。这份二进制在 bazel-bin 里（不是安装器的副本），所以它走的是
     * "无法自升级"那一页 —— 而不是"确认更新"那一页。这正是要断言的分支：能给的手动命令
     * 才是它该说的话，而不是一个必然失败的按钮。
     *
     * （"确认更新"那一页由 test_update_dialog 直接驱动，不需要这里再走一遍。） */
    TypeAndSubmit(win, "/update");
    /* The dialog must read as a rectangle, and the ground it sits on must be one colour.
     *
     * The two go together: a borderless panel's only edge is where its surface stops, so if the
     * backdrop alternates (the chat's own rows switch between the message surface and the gap
     * between messages) the straight edge meets a striped neighbour and looks jagged -- worst on
     * the left, where the transcript's text also comes and goes. The fix is to flatten the
     * pane's background behind the modal, so this asserts both halves.
     *
     * The selected button is legitimately a third colour; it is the only cell allowed to be
     * neither the panel's surface nor the flattened ground. */
    {
        auto mk = [] { return ::ftxui::Screen::Create(::ftxui::Dimension::Fixed(kW), ::ftxui::Dimension::Fixed(kH)); };
        ::ftxui::Screen sc = mk();
        for (int pass = 0; pass < 3; pass++)
        {
            sc = mk();
            ::ftxui::Render(sc, win.OnRender());
        }
        const auto panel_bg = edc::style::palette().dialog_bg;
        const auto ground_bg = edc::style::palette().window_bg;

        int first = -1, last = -1, rows = 0;
        bool columns_constant = true;
        for (int y = 0; y < kH; y++)
        {
            int row_first = -1, row_last = -1;
            for (int x = 0; x < kW; x++)
            {
                if (sc.CellAt(x, y).background_color == panel_bg)
                {
                    if (row_first < 0)
                        row_first = x;
                    row_last = x;
                }
            }
            if (row_first < 0)
                continue;
            rows++;
            if (first < 0)
            {
                first = row_first;
                last = row_last;
            }
            else if (row_first != first || row_last != last)
            {
                columns_constant = false;
            }
        }
        Check(rows > 0, "对话框已经上屏");
        Check(columns_constant, "面板左右两列在它覆盖的每一行都相同（矩形，不是凹凸边界）");

        /* Outside the panel, everything must be the flattened ground. Inside it, the panel owns
         * its own cells (the selected button carries an accent band, spaces included), so the
         * assertion stops at its edge -- which is also the edge the eye looks at. */
        int striped = 0;
        int outside = 0;
        for (int y = 0; y < kH; y++)
            for (int x = 0; x < kW; x++)
            {
                if (first >= 0 && x >= first && x <= last)
                    continue;
                outside++;
                if (sc.CellAt(x, y).background_color != ground_bg)
                    striped++;
            }
        Check(outside > 0, "面板之外确实有格子（断言不是空转）");
        Check(striped == 0, "面板之外只有一种底色：背景被摊平，边界不再挨着条纹");
    }

    const std::string modal = FrameOf(win);
    Check(Has(modal, "cannot update itself"), "/update 打开了对话框，并说明这份副本不能自升级");
    Check(Has(modal, "To update by hand"), "并把该手敲的命令给出来");
    Check(Has(modal, "Close"), "对话框有关闭按钮");

    /* Esc 关掉它。 */
    Check(win.OnEvent(::ftxui::Event::Escape), "Esc 被吃掉");
    const std::string after = FrameOf(win);
    Check(!Has(after, "cannot update itself"), "Esc 把对话框关掉了");
    Check(Has(after, "v9.9.9"), "横幅还在（它是个常驻事实，不是一次提示）");
}

/* A left-button release at different coordinates from its press is a text
 * selection drag: the window arms a clipboard copy on the next frame. Feed a
 * real press/release pair through TUIWindow::OnEvent to pin that path, which
 * also exercises the chat widget's indicator-drag query gating the copy. */
void TestSelectionDragArmsCopy(edc::TUIWindow &win)
{
    auto mouse = [](ftxui::Mouse::Motion motion, int x, int y) {
        return ftxui::Event::Mouse("", ftxui::Mouse{ftxui::Mouse::Left, motion, false, false, false, x, y});
    };
    const bool press_handled = win.OnEvent(mouse(ftxui::Mouse::Pressed, 3, 5));
    // Different coordinates from the press => IsSelectionDrag() is true. Away
    // from the indicator column the widget is not indicator-dragging, so the
    // normal copy path must be taken.
    const bool release_handled = win.OnEvent(mouse(ftxui::Mouse::Released, 12, 9));
    // A render consumes copy_pending_; GetSelection() is empty here (no real
    // selection was built), so it is a no-op -- but reaching the frame proves
    // the release did not leave the window in a broken state.
    (void)FrameOf(win);
    (void)press_handled;
    (void)release_handled;
    // The coordinates differ, so IsSelectionDrag() classifies this as a drag;
    // reaching the frame afterwards without a crash is the point of this probe
    // (the copy itself is a no-op here: no real selection was built).
    Check(edc::IsSelectionDrag(3, 5, 12, 9), "probe coordinates are not a selection drag");
}

// `/sidebar` hot-applies: the task label must jump from the right half to the left
// half when side flips, vanish entirely when hidden, and come back when restored.
// The layout write goes through the real config setters (via the facade's test
// seam -- /sidebar's command layer is covered separately in test_commands_sidebar);
// what this asserts is the rev -> SyncSidebar -> RebuildSplit hot-apply path.
void TestSidebarToggleAndSide(edc::TUIWindow &win)
{
    std::cout << "/sidebar 开关与左右切换（即时生效）\n";
    // A known label in the sidebar gives us an unambiguous column to track.
    Feed(win, MakeMsg(HARNESS_MSG_TASK_SNAPSHOT, SnapJson(kShown, "SIDEBAR_LAYOUT_TASK").c_str(), kShown));

    // Locate the sidebar by its own "Todos" header -- unlike a task label, that
    // text never appears in a chat bubble (e.g. a command's "moved to the right"
    // reply), so the column can't be fooled by the log.
    const auto sidebar_col = [&win] { return ColumnOfText(FrameOf(win), "Todos"); };
    // Default: sidebar on the right half.
    Check(sidebar_col() > kW / 2, "default sidebar sits on the right");

    win.App()->SetSidebarForTest(/*visible=*/true, /*on_left=*/true);
    Check(sidebar_col() >= 0 && sidebar_col() < kW / 2, "left side moves it to the left half");

    win.App()->SetSidebarForTest(/*visible=*/false, /*on_left=*/true);
    Check(sidebar_col() < 0, "hidden removes the whole sidebar");

    win.App()->SetSidebarForTest(/*visible=*/true, /*on_left=*/false);
    Check(sidebar_col() > kW / 2, "restored to the right brings it back on the right");

    /* The real command path (harness issue aside): send `/sidebar left` then
     * `/sidebar right` through SendUserMessage with an empty session id, which the
     * scheduler resolves to the active session, and wait for the rev to move. This
     * is exactly what a user typing the command in the running TUI exercises. */
    const int rev_before = win.App()->SidebarRev();
    win.App()->SendUserMessage("", "/sidebar left", "", "");
    for (int i = 0; i < 50 && win.App()->SidebarRev() == rev_before; i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    Check(win.App()->SidebarOnLeft() && sidebar_col() < kW / 2,
          "real `/sidebar left` command moves it to the left half");

    // FOCUS: after any rebuild, typing must still land in the input box without a
    // click. A rebuilt split has a fresh Horizontal container with selector=0; in
    // Direction::Left that makes the sidebar (child 0) active and steals focus from
    // the input, so this probe pins the fix (TakeFocus after rebuild).
    auto input_line = [](const std::string &f) {
        std::string line = LineOf(f, RowOf(f, kPromptMsg));
        const size_t at = line.find(kPromptMsg);
        if (at != std::string::npos) line = line.substr(at);
        while (!line.empty() && line.back() == ' ') line.pop_back();
        return line;
    };
    auto typing_reaches_input = [&](const char *what) {
        const std::string before = input_line(FrameOf(win));
        for (const char c : std::string("FOCUSPROBE"))
            win.OnEvent(::ftxui::Event::Character(std::string(1, c)));
        const std::string after = input_line(FrameOf(win));
        Check(after.find("FOCUSPROBE") != std::string::npos, what);
        for (int i = 0; i < 40; i++) win.OnEvent(::ftxui::Event::Backspace); // leave a clean draft
    };
    typing_reaches_input("typing after the left-side rebuild reaches the input (no click needed)");

    const int rev_left = win.App()->SidebarRev();
    win.App()->SendUserMessage("", "/sidebar right", "", "");
    for (int i = 0; i < 50 && win.App()->SidebarRev() == rev_left; i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    Check(!win.App()->SidebarOnLeft() && sidebar_col() > kW / 2,
          "real `/sidebar right` command moves it back to the right half");
    typing_reaches_input("typing after the right-side rebuild reaches the input (no click needed)");
}

int main()
{
    // ftxui 的测试进程没有 tty：先声明颜色支持，断言前再看文本（见 test_theme.cpp）。
    ::ftxui::Terminal::SetColorSupport(::ftxui::Terminal::Color::TrueColor);

    std::string home;
    if (!SetupHome(&home))
    {
        std::cout << "  FAIL 准备临时 HOME 失败（没有 TEST_TMPDIR？）\n";
        return 1;
    }

    edc::TUIWindow win(/*sandbox_override=*/0);
    if (!win.Ready())
    {
        std::cout << "  FAIL 窗口没起来（app 起不来 —— 临时 HOME 里的 config.json 检查一下）\n";
        return 1;
    }
    Check(true, "窗口起来了（临时 HOME + 最小 config）");

    // 先跑首帧采纳（此刻窗口还没采纳任何 session），它顺带把身份立成 kFirst；
    // 再切到 kShown 供其余用例使用 —— 这条切换同时压住"TreeChanged(active) ⇒
    // LoadChatTranscript"那条生产路径。
    TestFirstSnapshotIsAdopted(win);
    AdoptDisplayedSession(win, kShown);

    TestSessionTabsRender(win);
    TestBusyTabIcon(win);
    TestSnapshotReachesSidebar(win);
    TestForeignSnapshotDropped(win);
    TestLiveOutputRouting(win);
    TestLiveToolOutputHighlighting(win);
    TestKindRouting(win);
    TestUnknownMessageIgnored(win);
    TestFocusInRestoresCaret(win);
    TestAltEnterInsertsNewline(win);
    TestRebindTakesEffect(win);
    TestUserInputIsEchoedImmediately(win);
    TestTaskHistoryPayloadBecomesBubbles(win);
    TestHistoryMarksTaskRead(win);
    TestCommandPalette(win);
    TestPaletteEnterPicks(win);
    TestHistoryRecallKeepsArrows(win);
    TestInputModeTag(win);
    TestInterruptKeys(win);
    TestStartupPageLoadsDbTail(win);
    TestInterruptedStartupHint(win);
    TestUpdateSurface(win);
    TestUpdateBanner(win);
    TestSelectionDragArmsCopy(win);
    TestSidebarToggleAndSide(win); // last: it leaves the sidebar on the right (updated)

    if (g_failures)
    {
        std::cout << "\n" << g_failures << " 个断言失败\n";
        return 1;
    }
    std::cout << "\n全部通过\n";
    return 0;
}
