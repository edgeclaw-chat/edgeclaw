#include "edc_tui_window.hpp"
#include "edc_chat_bubble_page.hpp"
#include "edc_api.h"
#include "edc_chat_transcript.hpp"
#include "edc_chat_widget.hpp"
#include "edc_command_palette.hpp"
#include "edc_domain.hpp"
#include "edc_history_line.hpp"
#include "edc_icons.hpp"
#include "edc_token_style.hpp"
#include "edc_input.hpp"
#include "edc_modal.hpp"
#include "edc_scroll_view.hpp"
#include "edc_sidebar.hpp"
#include "edc_status_bar_view.hpp"
#include "edc_style.hpp"
#include "edc_task_widget.hpp"
#include "edc_todo_widget.hpp"
#include "edc_working_indicator_view.hpp"
#include "ftxui/component/component.hpp"
#include "ftxui/component/component_options.hpp"
#include "ftxui/component/event.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/string.hpp"
#include <algorithm>
#include <atomic>
#include <cJSON.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstring>
#include <ctime>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace edc
{
namespace
{
static void EnableBracketedPaste()
{
    std::fputs("\x1b[?2004h", stdout);
    std::fflush(stdout);
}
static void DisableBracketedPaste()
{
    std::fputs("\x1b[?2004l", stdout);
    std::fflush(stdout);
}

static void EnableFocusReporting()
{
    std::fputs("\x1b[?1004h", stdout);
    std::fflush(stdout);
}
static void DisableFocusReporting()
{
    std::fputs("\x1b[?1004l", stdout);
    std::fflush(stdout);
}

class ChatPaneRouter : public ::ftxui::ComponentBase
{
  public:
    ChatPaneRouter(std::shared_ptr<ChatWidget> live, std::shared_ptr<ChatWidget> history,
                   std::function<bool()> in_history)
        : live_(std::move(live)), history_(std::move(history)), in_history_(std::move(in_history))
    {
    }
    bool OnEvent(::ftxui::Event event) override
    {
        return (in_history_() ? history_ : live_)->OnEvent(std::move(event));
    }
    ::ftxui::Element OnRender() override
    {
        return (in_history_() ? history_ : live_)->Render();
    }

  private:
    std::shared_ptr<ChatWidget> live_;
    std::shared_ptr<ChatWidget> history_;
    std::function<bool()> in_history_;
};

static const ::ftxui::Event kFocusIn = ::ftxui::Event::Special("\x1b[I");

static bool IsAltEnter(const ::ftxui::Event &event)
{
    const std::string &in = event.input();

    if (in.size() == 2 && in[0] == 27 && (in[1] == 13 || in[1] == 10))
        return true;

    if (in.size() >= 6 && in[0] == 27 && in[1] == '[')
    {
        size_t i = 2;
        if (in[i] == '>')
            ++i;
        const size_t semi = in.find(';', i);
        if (semi != std::string::npos)
        {
            const std::string key = in.substr(i, semi - i);
            if (key == "13" || key == "10")
            {
                const size_t mod_end = in.find_first_of(":;u", semi + 1);
                if (mod_end != std::string::npos &&
                    in.compare(semi + 1, mod_end - semi - 1, "3") == 0 &&
                    in.back() == 'u')
                    return true;
            }
        }

        if (in.compare(0, 7, "\x1b[27;3;") == 0 && in.size() >= 10)
        {
            const std::string tail = in.substr(7);
            if (tail == "13~" || tail == "10~")
                return true;
        }
    }
    return false;
}

constexpr auto kQuitWindow = std::chrono::milliseconds(1500);

constexpr float kUpdateBannerAlpha = 0.35f;

constexpr auto kHintHold = kQuitWindow;
constexpr char kInterruptHint[] = "Ctrl+C again to quit";

constexpr int kPasteFoldLines = 3;
constexpr int kPasteFoldChars = 150;

const char *ForegroundActiveTaskState(const TaskSnapshot *snap)
{
    if (!snap)
        return "";

    for (const TaskGroup &g : snap->groups)
    {
        if (!g.fg)
            continue;
        for (const TaskInfo &t : g.tasks)
        {
            if (!t.is_active)
                continue;
            return t.state.c_str();
        }
        return "";
    }
    return "";
}

bool ForegroundProcessBusy(const TaskSnapshot *snap)
{
    return style::TaskStateProcessing(ForegroundActiveTaskState(snap));
}

constexpr long long kSpinnerFrameMs = 50;

constexpr long long kRemeasureFrameMs = 33;

struct ActiveTaskTodos
{
    std::string task_id;
    std::vector<TodoWidget::Item> items;
};

ActiveTaskTodos ActiveTaskTodosOf(const TaskSnapshot *snap)
{
    ActiveTaskTodos todos;
    if (!snap)
        return todos;

    for (const TaskGroup &g : snap->groups)
    {
        if (!g.fg)
            continue;
        for (const TaskInfo &t : g.tasks)
        {
            if (!t.is_active)
                continue;
            todos.task_id = t.task_id;
            todos.items.reserve(t.todos.size());
            for (const TodoItem &todo : t.todos)
            {
                TodoWidget::Item item;
                item.content = todo.content;
                item.status = todo.status;
                item.priority = todo.priority;
                todos.items.push_back(std::move(item));
            }
            return todos;
        }
        return todos;
    }
    return todos;
}

}

TUIWindow::TUIWindow(int sandbox_override, int memo_extract_override, int mcp_override,
                     std::shared_ptr<const port::ITerminalInfo> terminal)
    : input_text_(""), terminal_(terminal ? std::move(terminal) : port::TerminalInfo::Shared())
{
    chat_model_ = std::make_shared<model::ChatModel>();
    session_model_ = std::make_shared<model::SessionModel>();

    chat_widget_ = std::make_shared<ChatWidget>(chat_model_);
    history_widget_ = std::make_shared<ChatWidget>();
    task_widget_ = std::make_shared<TaskWidget>();
    todo_widget_ = std::make_shared<TodoWidget>();
    working_indicator_ = std::make_shared<ui::WorkingIndicatorView>();
    status_bar_ = std::make_shared<ui::StatusBarView>(
        session_model_, terminal_, [this] { return app_ && app_->SandboxEnabled(); },
        [this] { return sidebar_visible_ ? sidebar_width_ : 0; },
        [this] { return app_ ? app_->ContextWindow() : 0; });
    working_indicator_->SetRight([this] { return status_bar_->RightElements(/*left_width=*/20); });

    input_ = std::make_shared<edc::EdcInput>(
        &input_text_, "Type a message, or /help for commands, Alt+Enter for a newline...");
    edc::SetMentionPathCheck([this](const std::string &path) {
        return app_ && app_->MentionExists(session_model_->workdir(), path);
    });
    input_->SetRecallHook([this](const std::string &entry) { OnRecalledHistory(entry); });

    chat_router_ = std::make_shared<ChatPaneRouter>(chat_widget_, history_widget_, [this] { return history_view_; });
    container_ = ::ftxui::Container::Vertical({chat_router_, input_}, &focused_);

    main_area_ = ::ftxui::Renderer(container_, [this] {
        return RenderMain();
    });
    sidebar_ = std::make_shared<ui::SidebarView>(task_widget_, todo_widget_);
    RebuildSplit();

    dispatcher_ = std::make_unique<control::ChannelDispatcher>(*chat_model_, *session_model_, *this);

    chat_widget_->SetReachedTopCallback([this]() {
        if (!app_ || !app_->Ready() || !chat_model_ || !chat_model_->has_more())
            return;
        if (older_page_in_flight_ >= 0)
            return;
        const auto now = std::chrono::steady_clock::now();
        if (last_older_page_req_.time_since_epoch().count() > 0 &&
            now - last_older_page_req_ < std::chrono::milliseconds(200))
            return;
        last_older_page_req_ = now;
        const int64_t cursor = chat_model_->oldest_seq();
        older_page_in_flight_ = cursor;
        app_->RequestChatBubblePage(chat_model_->session_id(), cursor, 200);
    });

    app_ = std::make_unique<port::AppFacade>(sandbox_override, memo_extract_override, mcp_override,
                                            this, dispatcher_.get());

    if (!app_->Ready())
        return;

    if (const char *recovery = std::getenv("EDGECLAW_RECOVERY"))
    {
        if (recovery[0])
            input_->ReplaceAll("Read RECOVERY.md in my home and help me recover the damaged "
                               "database from the evidence copy. The real files are read-only.");
    }

    EnableBracketedPaste();
    bracketed_paste_on_ = true;
    EnableFocusReporting();
    focus_reporting_on_ = true;

    {
        std::string model;
        if (app_->ConfigModel(&model))
            status_bar_->SetModel(model);
    }

    setup_dialog_ = std::make_shared<ui::SetupDialog>(App(), [this] {
        std::string model;
        if (app_->ConfigModel(&model))
            status_bar_->SetModel(model);
        if (screen_)
            screen_->RequestAnimationFrame();
    });
    if (!App()->Onboarded())
    {
        port::SetupConfig seed;
        std::string s;
        if (App()->ConfigApiUrl(&s))
            seed.api_url = s;
        seed.has_stored_key = App()->HasApiKey();
        if (App()->ConfigModel(&s))
            seed.model = s;
        setup_dialog_->Open(seed);
    }

    update_dialog_ = std::make_shared<ui::UpdateDialog>(
        [this](const std::string &tag) {
            const bool started = app_->UpdateStart(tag, [this](bool ok, std::string detail) {
                update_dialog_->OnResult(ok, detail);
                if (screen_)
                    screen_->RequestAnimationFrame();
            });
            if (!started)
            {
                update_dialog_->OnResult(false, "could not start the installer");
                if (screen_)
                    screen_->RequestAnimationFrame();
            }
        },
        [this]() { return app_->UpdateManualHint(); },
        [this]() { app_->UpdateCancel(); });

    app_->SetUpdateObserver([this](std::string tag) { OnUpdateFound(std::move(tag)); });

    project_config_dialog_ = std::make_shared<ui::ProjectConfigDialog>([this](const std::string &keys) {
        app_->ApplyProjectMcpDecision(pending_project_session_id_, pending_project_workdir_, keys);
    });
    app_->SetProjectConfigPromptObserver(
        [this](int64_t session_id, std::string workdir, std::string findings) {
            OnProjectConfigPrompt(session_id, std::move(workdir), std::move(findings));
        });

    LoadInputHistory();

    RequestTaskSnapshot();
    RequestSessionTabs();
    ReloadKeymap();
}

void TUIWindow::Submit()
{
    if (input_->HasUnresolvedBlocks() && RequestPayloadForDraft())
    {
        RaisePasteHint(" Fetching the pasted block… ");
        if (screen_)
            screen_->RequestAnimationFrame();
        return;
    }

    const std::string expanded = input_->ExpandedDraft();
    const auto first = expanded.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
    {
        input_text_.clear();
        input_->Reset();
        return;
    }
    const auto last = expanded.find_last_not_of(" \t\r\n");
    std::string message = expanded.substr(first, last - first + 1);

    std::string draft_entry = input_text_;
    const auto d_first = draft_entry.find_first_not_of(" \t\r\n");
    const auto d_last = draft_entry.find_last_not_of(" \t\r\n");
    draft_entry = d_first == std::string::npos ? std::string() : draft_entry.substr(d_first, d_last - d_first + 1);

    if (message == "/connect")
    {
        input_text_.clear();
        input_->Reset();
        RecomputeCommandPalette();
        OpenConnect();
        return;
    }

    if (message == "/update")
    {
        input_text_.clear();
        input_->Reset();
        RecomputeCommandPalette();
        if (update_tag_.empty())
            RaisePasteHint(" No update available ");
        else
            OpenUpdate();
        if (screen_)
            screen_->RequestAnimationFrame();
        return;
    }

    const std::string &shown = draft_entry.empty() ? message : draft_entry;
    app_->PublishBubble(session_model_->displayed_id(), "user", shown);
    const struct edc_payload *draft_payload = input_->DraftPayload();
    std::string payload_json;
    if (!edc_payload_empty(draft_payload))
    {
        char *json = edc_payload_to_json(draft_payload);
        if (json)
        {
            payload_json.assign(json);
            edc_payload_string_free(json);
        }
    }
    const std::string mid = NewMessageMid();
    input_text_.clear();
    input_->Reset();
    RecomputeCommandPalette();
    if (!draft_entry.empty())
    {
        input_->AddHistory(draft_entry);
        history_mid_[draft_entry] = mid;
        SaveInputHistory();
    }

    MarkReadFromInput(message);

    app_->ResetFileCandidates();
    app_->SendUserMessage(session_model_->displayed_id(), message, payload_json, mid);
    chat_widget_->ScrollToBottom();

    RequestTaskSnapshot();

    if (screen_)
        screen_->RequestAnimationFrame();
}

void TUIWindow::StopForegroundTask()
{
    app_->SendUserMessage(session_model_->displayed_id(), "/task stop", "", "");
    RequestTaskSnapshot();
    if (screen_)
        screen_->RequestAnimationFrame();
}

bool TUIWindow::OnInterrupt()
{
    const auto now = std::chrono::steady_clock::now();
    if (now - last_interrupt_ <= kQuitWindow)
    {
        ClearInterruptHint();
        return true;
    }
    last_interrupt_ = now;

    if (!input_text_.empty())
    {
        input_text_.clear();
        input_->Reset();
        RecomputeCommandPalette();
    }

    interrupt_hint_ = kInterruptHint;
    interrupt_hint_until_ = now + kHintHold;
    PushInterruptHint();

    if (screen_)
        screen_->RequestAnimationFrame();
    return false;
}

void TUIWindow::PushInterruptHint()
{
    if (status_bar_)
        status_bar_->SetHint(interrupt_hint_);
    if (working_indicator_)
        working_indicator_->SetHint(interrupt_hint_);
}

void TUIWindow::ClearInterruptHint()
{
    if (interrupt_hint_.empty())
        return;
    interrupt_hint_.clear();
    PushInterruptHint();
}

void TUIWindow::TickInterruptHint(std::chrono::steady_clock::time_point now)
{
    if (interrupt_hint_.empty())
        return;
    if (now < interrupt_hint_until_)
    {
        if (screen_)
            screen_->RequestAnimationFrame();
        return;
    }
    ClearInterruptHint();
    if (screen_)
        screen_->RequestAnimationFrame();
}

void TUIWindow::OpenConnect()
{
    port::SetupConfig seed;
    std::string s;
    if (app_->ConfigApiUrl(&s))
        seed.api_url = s;
    seed.has_stored_key = app_->HasApiKey();
    if (app_->ConfigModel(&s))
        seed.model = s;
    setup_dialog_->Open(seed);
    if (screen_)
        screen_->RequestAnimationFrame();
}

std::string TUIWindow::NewMessageMid()
{
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count();
    char buf[128];
    snprintf(buf, sizeof(buf), "%s#%lld#%lld", session_model_->displayed_id().c_str(),
             static_cast<long long>(++mid_seq_), static_cast<long long>(ms));
    return buf;
}

void TUIWindow::RaisePasteHint(const std::string &label)
{
    paste_hint_label_ = label;
    paste_hint_.Raise(std::chrono::steady_clock::now());
}

void TUIWindow::OnRecalledHistory(const std::string &entry)
{
    if (!input_->HasUnresolvedBlocks())
        return;
    const auto mid = history_mid_.find(entry);
    if (mid == history_mid_.end() || dead_mids_.count(mid->second))
        return;
    app_->RequestMessagePayload(mid->second);
}

bool TUIWindow::RequestPayloadForDraft()
{
    if (!input_->HasUnresolvedBlocks())
        return false;

    const std::string draft = input_text_;
    bool asked = false;
    for (const auto &entry : history_mid_)
    {
        if (dead_mids_.count(entry.second))
            continue;
        if (draft.find(entry.first) == std::string::npos)
            continue;
        app_->RequestMessagePayload(entry.second);
        asked = true;
    }
    return asked;
}

void TUIWindow::ApplyChatBubblePage(const std::string &session_id, const std::string &payload)
{
    struct GuardClear
    {
        int64_t &slot;
        ~GuardClear() { slot = -1; }
    } guard{older_page_in_flight_};

    if (!chat_model_ || session_id != session_model_->displayed_id())
        return;

    edc::ChatBubblePageReply reply;
    if (!edc::DecodeChatBubblePageReply(session_id.c_str(), payload.c_str(), &reply))
        return;

    const bool applied = reply.before_seq == 0 ? chat_model_->LoadFromPage(session_id, payload)
                                               : chat_model_->ApplyOlderPage(session_id, payload);
    if (!applied)
        return;
    if (reply.before_seq == 0)
        chat_widget_->ScrollToBottom();
    RequestFrame();
}

void TUIWindow::PresentMessagePayload(const std::string &mid, const std::string &payload_json)
{
    struct edc_payload *payload = edc_payload_from_json(payload_json.c_str());
    if (edc_payload_empty(payload))
    {
        edc_payload_free(payload);
        dead_mids_.insert(mid);
        for (auto it = history_mid_.begin(); it != history_mid_.end(); ++it)
        {
            if (it->second != mid)
                continue;
            const std::string entry = it->first;
            history_mid_.erase(it);
            input_->RemoveHistoryEntry(entry);
            SaveInputHistory();
            if (input_text_.find(entry) != std::string::npos)
            {
                input_text_.clear();
                input_->Reset();
                RecomputeCommandPalette();
            }
            break;
        }
        RaisePasteHint(" Pasted block is gone ");
        if (screen_)
            screen_->RequestAnimationFrame();
        return;
    }

    input_->RestoreBlocks(payload);
    edc_payload_free(payload);
    if (screen_)
        screen_->RequestAnimationFrame();
}

void TUIWindow::LoadInputHistory()
{
    std::string path;
    if (!app_->HistoryPath(&path))
        return;

    std::ifstream file(path, std::ios::binary);
    if (!file)
        return;

    input_->ClearHistory();
    history_mid_.clear();
    std::string line;
    while (std::getline(file, line))
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.empty())
            continue;
        const HistoryLine decoded = DecodeHistoryLine(line);
        input_->AddHistory(decoded.text);
        if (!decoded.mid.empty())
            history_mid_[decoded.text] = decoded.mid;
    }
}

void TUIWindow::SaveInputHistory()
{
    std::string path;
    if (!app_->HistoryPath(&path))
        return;

    std::string out;
    for (const std::string &entry : input_->History())
    {
        const auto mid = history_mid_.find(entry);
        out += EncodeHistoryLine(mid == history_mid_.end() ? std::string() : mid->second, entry) + "\n";
    }
    app_->WriteFile(path, out.data(), out.size(), /*append=*/false,   false);
}

void TUIWindow::RequestSessionTabs()
{
    if (getenv("EDGECLAW_TUI_NO_PULL"))
        return;
    if (app_)
        app_->RequestSessionTabs();
}

void TUIWindow::RefreshSessionTabs()
{
    RequestFrame();
}

void TUIWindow::ReloadKeymap()
{
    keymap_.LoadFromStore();
}

bool TUIWindow::HandleKeymapAction(const std::string &action, const std::string &chord)
{
    (void)chord;
    using edc::keymap::action::kSessionClose;
    using edc::keymap::action::kSessionNext;
    using edc::keymap::action::kSessionPrev;

    const auto send = [this](const std::string &cmd) {
        app_->SendUserMessage(session_model_->displayed_id(), cmd, "", "");
        RequestFrame();
    };

    const auto &tabs = session_model_->tabs();
    const std::string &displayed = session_model_->displayed_id();

    if (action == kSessionNext || action == kSessionPrev)
    {
        if (tabs.size() < 2)
            return true;
        int cur = -1;
        for (size_t i = 0; i < tabs.size(); i++)
            if (tabs[i].id == displayed)
            {
                cur = (int)i;
                break;
            }
        int target = action == kSessionNext ? (cur + 1) : (cur - 1);
        if (target < 0)
            target += (int)tabs.size();
        if (target >= (int)tabs.size())
            target -= (int)tabs.size();
        send("/session switch " + tabs[target].id);
        return true;
    }

    if (action == kSessionClose)
    {
        send("/session close");
        return true;
    }

    return false;
}

void TUIWindow::RequestTaskSnapshot()
{
    if (getenv("EDGECLAW_TUI_NO_PULL"))
        return;
    last_snapshot_request_ = std::chrono::steady_clock::now();
    app_->RequestTaskSnapshot(session_model_->displayed_id());
}

static std::shared_ptr<Message> MakeChatWidget(const std::string &kind, const std::string &header,
                                               const std::string &content, const std::string &task_id, int render_pref,
                                               time_t ts, const std::string &highlight_lang = "")
{
    return MakeChatBubble(kind, header, content, task_id, render_pref, ts, highlight_lang);
}

bool SnapshotIsForSession(const TaskSnapshot *snap, const std::string &displayed_session)
{
    if (!snap)
        return false;
    return domain::SnapshotClaimPolicy::Default().Claims(*snap, displayed_session);
}

bool TreeChangedEventWantsPull(const std::string &event_session, const std::string &reason,
                               const std::string &displayed_session)
{
    return domain::SnapshotClaimPolicy::Default().WantsPull(event_session, reason, displayed_session);
}

LiveOutputRoute RouteLiveOutput(const std::string &session_id, bool from_active_task,
                                const std::string &displayed_session)
{
    switch (domain::OutputRoutingPolicy::Default().Route(session_id, from_active_task, displayed_session))
    {
    case domain::OutputRoute::Shown:
        return LiveOutputRoute::kShown;
    case domain::OutputRoute::Silent:
        return LiveOutputRoute::kSilent;
    case domain::OutputRoute::OtherSession:
        return LiveOutputRoute::kOtherSession;
    }
    return LiveOutputRoute::kShown;
}

void TUIWindow::LoadChatTranscript(const char *session_id)
{
    older_page_in_flight_ = -1;
    chat_widget_->Clear();
    const std::string id = session_id ? session_id : "";
    session_model_->Reset(id);

    if (!getenv("EDGECLAW_TUI_NO_PULL") && !id.empty() && app_ && app_->Ready())
        app_->RequestChatBubblePage(id, 0, 200);
}

void TUIWindow::SyncWorkingFromSnapshot(const TaskSnapshot *snap)
{
    const bool busy = ForegroundProcessBusy(snap);
    if (busy == working_)
        return;
    working_ = busy;
    if (busy)
    {
        working_indicator_->Restart();
        last_spinner_frame_ = std::chrono::steady_clock::now();
    }
    if (screen_)
        screen_->RequestAnimationFrame();
}

void TUIWindow::TickAnimations()
{
    if (!screen_)
        return;

    const auto now = std::chrono::steady_clock::now();
    TickInterruptHint(now);

    const bool processing = task_widget_ && task_widget_->HasProcessingTask();
    if (processing && !dot_breathing_)
        breath_started_ = now;
    dot_breathing_ = processing;
    const auto breath_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - breath_started_).count();

    if (task_widget_)
        task_widget_->SetBreath(breath_ms);

    bool any_tab_busy = false;
    for (const auto &tab : session_model_->tabs())
        if (tab.busy)
        {
            any_tab_busy = true;
            break;
        }
    if (any_tab_busy && !tabs_breathing_)
        tab_breath_started_ = now;
    tabs_breathing_ = any_tab_busy;

    if (chat_widget_ && chat_widget_->NeedsRemeasure())
    {
        const auto since_remeasure =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - last_remeasure_frame_).count();
        if (since_remeasure >= kRemeasureFrameMs)
        {
            last_remeasure_frame_ = now;
            screen_->RequestAnimationFrame();
        }
    }

    if (!working_ && !processing && !tabs_breathing_)
        return;

    const auto since = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_spinner_frame_).count();
    if (since < kSpinnerFrameMs)
        return;

    last_spinner_frame_ = now;
    screen_->RequestAnimationFrame();
}

::ftxui::Element TUIWindow::InputSeparatorElement()
{
    const edc_input_mode mode = app_ ? app_->InputMode(input_->ExpandedDraft()) : EDC_INPUT_TEXT;
    const auto &pal = style::palette();
    const ::ftxui::Color rule = style::input_frame_color(pal);
    if (input_text_.empty())
        return ::ftxui::hbox({::ftxui::separator() | ::ftxui::flex | ::ftxui::color(rule)});

    const ::ftxui::Color mode_col = mode == EDC_INPUT_REJECTED ? pal.error : style::badge_text_color(pal);
    const std::string label = " " + InputModeIcon(mode) + " " + InputModeLabel(mode) + " ";

    return ::ftxui::hbox({::ftxui::separator() | ::ftxui::size(::ftxui::WIDTH, ::ftxui::EQUAL, 3) |
                              ::ftxui::color(rule),
                          ::ftxui::text(label) | ::ftxui::color(mode_col) | ::ftxui::bold |
                              ::ftxui::bgcolor(style::notice_surface_bg(pal)),
                          ::ftxui::separator() | ::ftxui::flex | ::ftxui::color(rule)});
}

::ftxui::Element TUIWindow::RenderTabBar()
{
    const auto &pal = style::palette();
    const auto &tabs = session_model_->tabs();
    if (tabs.empty())
        return ::ftxui::text("") | ::ftxui::bgcolor(pal.window_bg);

    constexpr int kTabWidth = 18;
    const char *kIdleIcon = icons::Icon(icons::Id::Session);
    const char *kBusyIcon = icons::Icon(icons::Id::Session);
    const long long tab_breath_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                              tab_breath_started_)
            .count();
    const ::ftxui::Color band_bg = pal.window_bg;
    const ::ftxui::Color selected_bg = ::ftxui::Color::Interpolate(0.34f, pal.window_bg, pal.text);
    const ::ftxui::Color inactive_fg = pal.text_dim;

    ::ftxui::Elements cells;
    for (size_t i = 0; i < tabs.size(); i++)
    {
        const bool active = tabs[i].id == session_model_->displayed_id();
        const std::string name = tabs[i].name.empty() ? tabs[i].id : tabs[i].name;
        constexpr int kMaxIdDigits = 2;
        std::string id = tabs[i].id.substr(0, (size_t)kMaxIdDigits);
        const std::string id_field = id + "-";
        const int name_budget = kTabWidth - 1 - 1 - (int)id_field.size();
        std::string short_name = name.substr(0, (size_t)name_budget);
        short_name.append((size_t)(name_budget - (int)short_name.size()), ' ');
        const std::string label = id_field + short_name;

        const ::ftxui::Color bg = active ? selected_bg : band_bg;
        if (i > 0)
            cells.push_back(::ftxui::text("▏") | ::ftxui::color(pal.line_dim) | ::ftxui::bgcolor(bg));
        const ::ftxui::Color fg = active ? ::ftxui::Color::RGB(255, 255, 255) : inactive_fg;
        if (tabs[i].busy)
            cells.push_back(::ftxui::text(kBusyIcon) |
                            ::ftxui::color(style::breath_accent(tab_breath_ms)) |
                            ::ftxui::bgcolor(bg));
        else
            cells.push_back(::ftxui::text(kIdleIcon) |
                            ::ftxui::color(active ? pal.accent : inactive_fg) | ::ftxui::bgcolor(bg));
        cells.push_back((active ? ::ftxui::text(" " + label) | ::ftxui::bold | ::ftxui::italic
                                : ::ftxui::text(" " + label)) |
                        ::ftxui::color(fg) | ::ftxui::bgcolor(bg));
    }
    cells.push_back(::ftxui::text(" ") | ::ftxui::bgcolor(band_bg) | ::ftxui::flex);
    return ::ftxui::hbox(std::move(cells));
}

::ftxui::Element TUIWindow::RenderMain()
{
    auto tab_bar = RenderTabBar();
    const auto prompt = ::ftxui::text("❯ ") |
                        ::ftxui::color(style::input_prompt_color(style::palette())) | ::ftxui::bold;
    auto input_row = ::ftxui::hbox({prompt, input_->Render() | ::ftxui::flex});

    auto chat = history_view_ ? history_widget_->Render() : chat_widget_->Render();
    const auto toast_now = std::chrono::steady_clock::now();

    const bool banner_up = !update_tag_.empty() && !update_dialog_->IsOpen();
    if (banner_up)
        chat = ::ftxui::dbox({std::move(chat), UpdateBannerElement()});
    const int rows_below_banner = banner_up ? kChipTopMargin + kChipRows : 0;

    if (clipboard_toast_.Visible(toast_now))
    {
        chat = ::ftxui::dbox(
            {std::move(chat), ClipboardToastElement(clipboard_toast_.Fade(toast_now), rows_below_banner)});
        if (screen_)
            screen_->RequestAnimationFrame();
    }

    if (paste_hint_.Visible(toast_now))
    {
        chat = ::ftxui::dbox({std::move(chat),
                              ToastChipElement(paste_hint_label_, paste_hint_.Fade(toast_now), rows_below_banner)});
        if (screen_)
            screen_->RequestAnimationFrame();
    }

    ::ftxui::Elements children;
    if (!history_view_)
    if (!history_view_)
        children.push_back(std::move(tab_bar));
    children.push_back(chat | ::ftxui::flex);
    if (!history_view_ && command_palette_.open() && !setup_dialog_->IsOpen())
        children.push_back(ui::CommandPaletteElement(command_palette_));
    children.push_back(InputSeparatorElement());
    if (!history_view_)
    {
        children.push_back(input_row);
        children.push_back(::ftxui::separator() | ::ftxui::color(style::input_frame_color(style::palette())));
    }

    if (history_view_)
    {
        children.push_back(
            ::ftxui::hbox({::ftxui::text(" History · Esc to go back ") | ::ftxui::color(style::palette().accent)}));
        children.push_back(::ftxui::text(""));
        return ::ftxui::vbox(std::move(children));
    }

    if (working_)
    {
        children.push_back(working_indicator_->Render());
    }
    else
    {
        children.push_back(status_bar_->Render());
    }

    children.push_back(::ftxui::text(""));

    return ::ftxui::vbox(std::move(children));
}

::ftxui::Element TUIWindow::UpdateBannerElement()
{
    return TranslucentChipElement(" EdgeClaw " + update_tag_ + " is available  ·  /update to install ",
                                  kUpdateBannerAlpha);
}

void TUIWindow::OpenUpdate()
{
    if (update_tag_.empty())
        return;
    const bool can = app_ && app_->UpdateCanSelfUpgrade();
    update_dialog_->Open(update_tag_, can);
    if (screen_)
        screen_->RequestAnimationFrame();
}

void TUIWindow::RebuildSplit()
{
    DetachAllChildren();

    if (!sidebar_visible_)
    {
        split_ = main_area_;
    }
    else if (sidebar_on_left_)
    {
        split_ = ::ftxui::ResizableSplit({
            sidebar_->pane(),
            main_area_,
            ::ftxui::Direction::Left,
            &sidebar_width_,
            style::split_gutter,
        });
    }
    else
    {
        split_ = ::ftxui::ResizableSplit({
            sidebar_->pane(),
            main_area_,
            ::ftxui::Direction::Right,
            &sidebar_width_,
            style::split_gutter,
        });
    }
    Add(split_);
}

void TUIWindow::SyncSidebar()
{
    if (!app_ || !app_->Ready())
        return;
    const int rev = app_->SidebarRev();
    if (rev == applied_sidebar_rev_)
        return;
    const bool visible = app_->SidebarVisible();
    const bool on_left = app_->SidebarOnLeft();
    applied_sidebar_rev_ = rev;
    if (visible == sidebar_visible_ && on_left == sidebar_on_left_)
        return;
    sidebar_visible_ = visible;
    sidebar_on_left_ = on_left;
    RebuildSplit();
    input_->TakeFocus();
    if (screen_)
        screen_->RequestAnimationFrame();
}

void TUIWindow::SyncTheme()
{
    if (!app_ || !app_->Ready())
        return;
    const int rev = app_->ConfigThemeRev();
    if (rev == applied_theme_rev_)
        return;
    std::string name;
    app_->ConfigTheme(&name);

    if (name.empty() || name == "off" || name == "builtin")
    {
        theme::ClearScheme();
        scheme_provider_.reset();
    }
    else
    {
        std::string home;
        if (app_->ConfigHome(&home))
        {
            auto provider = theme::InstallScheme(home, name);
            if (provider)
                scheme_provider_ = std::move(provider);
            else
                theme::ClearScheme();
        }
    }
    applied_theme_rev_ = rev;

    if (screen_)
        screen_->RequestAnimationFrame();
}

::ftxui::Element TUIWindow::OnRender()
{
    SyncTheme();
    SyncSidebar();

    if (copy_pending_)
    {
        copy_pending_ = false;
        CopySelectionToClipboard();
    }

    auto base = split_->Render() | ::ftxui::bgcolor(style::palette().window_bg);

    const auto &pal = style::palette();
    if (project_config_dialog_ && project_config_dialog_->IsOpen())
        return edc::ModalOverlay(base | ::ftxui::dim, project_config_dialog_->Render(),
                                 ui::ProjectConfigDialog::PanelWidth(), pal.window_bg, pal.dialog_bg);
    if (update_dialog_ && update_dialog_->IsOpen())
        return edc::ModalOverlay(base | ::ftxui::dim, update_dialog_->Render(),
                                 ui::UpdateDialog::PanelWidth(), pal.window_bg, pal.dialog_bg);
    if (!setup_dialog_->IsOpen())
        return base;
    return edc::ModalOverlay(base | ::ftxui::dim, setup_dialog_->Render(), ui::SetupDialog::PanelWidth(),
                             pal.window_bg, pal.dialog_bg);
}

bool TUIWindow::OnEvent(::ftxui::Event event)
{
    if (event == kFocusIn)
    {
        input_->TakeFocus();
        if (screen_)
            screen_->RequestAnimationFrame();
        return true;
    }

    if (event.is_mouse() && event.mouse().button == ::ftxui::Mouse::Left)
    {
        if (event.mouse().motion == ::ftxui::Mouse::Pressed)
        {
            press_x_ = event.mouse().x;
            press_y_ = event.mouse().y;
        }
        else if (event.mouse().motion == ::ftxui::Mouse::Released &&
                 IsSelectionDrag(press_x_, press_y_, event.mouse().x, event.mouse().y))
        {
            const auto &active_chat = history_view_ ? history_widget_ : chat_widget_;
            const bool indicator_drag =
                active_chat && active_chat->IsIndicatorDragging();
            if (!indicator_drag)
            {
                copy_pending_ = true;
                if (screen_)
                    screen_->RequestAnimationFrame();
            }
        }
    }

    if (project_config_dialog_ && project_config_dialog_->IsOpen())
        return project_config_dialog_->OnEvent(event);

    if (update_dialog_ && update_dialog_->IsOpen())
        return update_dialog_->OnEvent(event);

    if (setup_dialog_ && setup_dialog_->IsOpen())
        return setup_dialog_->OnEvent(event);

    if (!interrupt_hint_.empty() &&
        (event.is_character() || event == ::ftxui::Event::Return || event == ::ftxui::Event::Backspace ||
         event == ::ftxui::Event::Delete || event == ::ftxui::Event::Escape))
    {
        ClearInterruptHint();
        if (screen_)
            screen_->RequestAnimationFrame();
    }

    static const auto kPasteStart = ::ftxui::Event::Special("\x1b[200~");
    static const auto kPasteEnd = ::ftxui::Event::Special("\x1b[201~");
    if (event == kPasteStart)
    {
        in_paste_ = true;
        paste_buffer_.clear();
        return true;
    }
    if (event == kPasteEnd)
    {
        in_paste_ = false;
        CommitPasteBuffer();
        RecomputeCommandPalette();
        return true;
    }

    switch (inputMode())
    {
    case InputMode::Paste:
        return HandlePasteEvent(event);
    case InputMode::History:
        if (HandleHistoryEvent(event))
            return true;
        return HandleNormalEvent(event);
    case InputMode::Normal:
        return HandleNormalEvent(event);
    }
    return false;
}

bool TUIWindow::HandlePasteEvent(::ftxui::Event event)
{
    if (event == ::ftxui::Event::Return)
    {
        paste_buffer_ += '\n';
        return true;
    }
    if (event.is_character())
    {
        paste_buffer_ += event.character();
        return true;
    }
    const std::string &paste_input = event.input();
    if (paste_input.size() == 1 && paste_input[0] != '\x1b' &&
        static_cast<unsigned char>(paste_input[0]) < 0x20)
    {
        paste_buffer_ += paste_input[0];
        return true;
    }
    return false;
}

void TUIWindow::CommitPasteBuffer()
{
    std::string text = std::move(paste_buffer_);
    paste_buffer_.clear();
    if (text.empty())
        return;

    std::string normalised;
    normalised.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i)
    {
        if (text[i] == '\r')
        {
            if (i + 1 < text.size() && text[i + 1] == '\n')
                continue;
            normalised += '\n';
            continue;
        }
        normalised += text[i];
    }

    const auto first = normalised.find_first_not_of(" \t\n");
    if (first == std::string::npos)
        return;
    const auto last = normalised.find_last_not_of(" \t\n");
    const std::string body = normalised.substr(first, last - first + 1);

    int lines = 1;
    for (char c : body)
        if (c == '\n')
            ++lines;

    if (!input_)
        return;
    if (lines < kPasteFoldLines && static_cast<int>(body.size()) <= kPasteFoldChars)
    {
        input_->ReplaceRange(input_->CursorPosition(), input_->CursorPosition(), body);
        return;
    }

    char label[64];
    snprintf(label, sizeof(label), "[Pasted #%d \xc2\xb7 %d line%s]", ++paste_seq_, lines, lines == 1 ? "" : "s");
    input_->InsertPasteBlock(label, body);
}

bool TUIWindow::HandleHistoryEvent(::ftxui::Event event)
{
    if (event == ::ftxui::Event::Escape)
    {
        ExitHistoryView();
        return true;
    }
    if (event.is_character() || event == ::ftxui::Event::Return)
        return true;
    return false;
}

bool TUIWindow::HandleNormalEvent(::ftxui::Event event)
{
    if (IsAltEnter(event))
    {
        input_->OnEvent(::ftxui::Event::Character("\n"));
        return true;
    }

    if (command_palette_.open())
    {
        if (event == ::ftxui::Event::ArrowUp)
        {
            command_palette_.MoveUp();
            return true;
        }
        if (event == ::ftxui::Event::ArrowDown)
        {
            command_palette_.MoveDown();
            return true;
        }
        if (event == ::ftxui::Event::Tab)
        {
            AcceptCompletion();
            return true;
        }
        const bool mention = command_palette_.mode() == model::CommandPalette::Mode::Mention;
        if (event == ::ftxui::Event::Return && (mention || command_palette_.navigated()))
        {
            if (!AcceptCompletion(  true))
                Submit();
            return true;
        }
        if (event == ::ftxui::Event::Escape)
        {
            command_palette_.Close();
            input_->ClearCompletingMention();
            return true;
        }
    }

    {
        const std::string chord = edc::keymap::Normalize(event);
        if (!chord.empty())
        {
            const auto scope = edc::keymap::Scope::Normal;
            const std::string action = keymap_.Resolve(scope, chord);
            if (!action.empty())
            {
                if (HandleKeymapAction(action, chord))
                    return true;
                const std::string def = keymap_.DefaultChordFor(action);
                if (!def.empty() && def != chord)
                {
                    const ::ftxui::Event canonical = edc::keymap::FromChord(def);
                    if (canonical != ::ftxui::Event())
                        event = canonical;
                }
            }
            else if (keymap_.IsStaleDefault(scope, chord))
                return true;
        }
    }

    if (event == ::ftxui::Event::Escape)
    {
        if (working_)
        {
            StopForegroundTask();
            return true;
        }
        return false;
    }

    if (event == ::ftxui::Event::Return)
    {
        Submit();
        return true;
    }
    const bool handled = split_->OnEvent(event);
    if (event.is_character() || event == ::ftxui::Event::Backspace || event == ::ftxui::Event::Delete ||
        event == ::ftxui::Event::ArrowLeft || event == ::ftxui::Event::ArrowRight ||
        event == ::ftxui::Event::ArrowUp || event == ::ftxui::Event::ArrowDown ||
        event == ::ftxui::Event::Home || event == ::ftxui::Event::End)
        RecomputeCommandPalette();
    return handled;
}

bool TUIWindow::AcceptCompletion(bool take_selected)
{
    if (command_palette_.mode() == model::CommandPalette::Mode::Mention)
    {
        const std::string insert = command_palette_.MentionInsert();
        if (insert.empty())
            return false;
        const int trigger = command_palette_.trigger_begin();
        input_->ReplaceRange(trigger, input_->CursorPosition(), insert);
        if (insert.back() == '/')
        {
            RecomputeCommandPalette();
            return true;
        }
        input_->MarkMentionAccepted(trigger, trigger + static_cast<int>(insert.size()) - 1);
        command_palette_.Close();
        input_->ClearCompletingMention();
        return true;
    }

    const std::string completed =
        take_selected ? command_palette_.AcceptSelected() : command_palette_.Accept();
    const bool changed = completed != input_text_;
    if (changed)
    {
        input_->ReplaceAll(completed);
        RecomputeCommandPalette();
    }
    if (!command_palette_.HasMore())
        command_palette_.Close();
    return changed;
}

void TUIWindow::RecomputeCommandPalette()
{
    if (input_->IsBrowsingHistory())
    {
        command_palette_.Close();
        input_->ClearCompletingMention();
        return;
    }

    if (!palette_loaded_ && app_)
    {
        command_palette_.SetSource(app_->CommandFamilies(), app_->Commands());
        palette_loaded_ = true;
    }
    if (app_)
        command_palette_.SetShellOptionSource(app_->ShellOptions());
    const int cursor = input_->CursorPosition();
    const model::CommandPalette::MentionHit mention = model::CommandPalette::ParseMention(input_text_, cursor);
    if (app_ && mention.active)
    {
        if (input_->IsAcceptedMention(mention.begin, cursor))
        {
            command_palette_.Close();
            input_->UpdateCompletionRange(mention.begin, cursor);
            return;
        }
        command_palette_.SetFileSource(app_->FileCandidates(session_model_->workdir(), mention.query));
        command_palette_.Update(input_text_, cursor);
        input_->UpdateCompletionRange(mention.begin, cursor);
        return;
    }
    input_->ClearCompletingMention();

    if (app_)
    {
        const std::string &wd = session_model_->workdir();
        if (input_text_.compare(0, 7, "/prompt") == 0)
            command_palette_.SetArgSource("/prompt", app_->PromptNames(wd));
        else if (input_text_.compare(0, 6, "/skill") == 0)
            command_palette_.SetArgSource("/skill", app_->SkillNames(wd));
        else
            command_palette_.SetArgSource("", {});
    }
    command_palette_.Update(input_text_, cursor);
}

TUIWindow::~TUIWindow()
{
    if (bracketed_paste_on_)
        DisableBracketedPaste();
    if (focus_reporting_on_)
        DisableFocusReporting();
}

void TUIWindow::SetScreen(::ftxui::ScreenInteractive *screen)
{
    screen_ = screen;
}

void TUIWindow::CopySelectionToClipboard()
{
    if (!screen_)
        return;

    const std::string selected = screen_->GetSelection();
    if (selected.empty())
        return;

    CopyToClipboard(selected);

    clipboard_toast_.Raise(std::chrono::steady_clock::now());
    screen_->RequestAnimationFrame();
}

static void AppendHistoryBubbles(const cJSON *messages, const std::string &task_id,
                                 std::vector<std::shared_ptr<Message>> *out)
{
    const cJSON *m = NULL;
    cJSON_ArrayForEach(m, messages)
    {
        const char *role = cJSON_GetStringValue(cJSON_GetObjectItem(m, "role"));
        const char *name = cJSON_GetStringValue(cJSON_GetObjectItem(m, "name"));
        const char *body = cJSON_GetStringValue(cJSON_GetObjectItem(m, "content"));
        const char *render = cJSON_GetStringValue(cJSON_GetObjectItem(m, "render"));
        const int render_pref =
            (render && strcmp(render, "markdown") == 0) ? EDC_APP_RENDER_MARKDOWN : EDC_APP_RENDER_PLAIN;
        const cJSON *ts_json = cJSON_GetObjectItem(m, "ts");
        const time_t ts = (ts_json && cJSON_IsNumber(ts_json)) ? (time_t)ts_json->valuedouble : 0;

        std::string kind = "sys";
        std::string header;
        if (role && strcmp(role, "user") == 0)
        {
            kind = "user";
        }
        else if (role && strcmp(role, "assistant") == 0)
        {
            kind = "reply";
        }
        else if (role && strcmp(role, "tool") == 0)
        {
            kind = "tool";
            header = name ? name : "";
        }
        else if (role)
        {
            header = role;
        }

        std::string text = body ? body : "";
        if (kind == "user")
        {
            const cJSON *payload = cJSON_GetObjectItem(m, "payload");
            if (cJSON_IsObject(payload))
            {
                char *printed = cJSON_PrintUnformatted(payload);
                if (printed)
                {
                    text = FoldPastedText(std::move(text), printed);
                    cJSON_free(printed);
                }
            }
        }
        const cJSON *calls = cJSON_GetObjectItem(m, "tool_calls");
        if (text.empty() && calls && cJSON_GetArraySize(calls) > 0)
        {
            kind = "sys";
            header.clear();
            text = "→ ";
            const cJSON *call = NULL;
            cJSON_ArrayForEach(call, calls)
            {
                const cJSON *fn = cJSON_GetObjectItem(call, "function");
                const char *fn_name = fn ? cJSON_GetStringValue(cJSON_GetObjectItem(fn, "name")) : NULL;
                text += (fn_name ? fn_name : "tool");
                text += " ";
            }
        }
        out->push_back(MakeChatWidget(kind, header, text, task_id, render_pref, ts));
    }
}

void TUIWindow::ExitHistoryView()
{
    if (!history_view_)
        return;
    history_view_ = false;
    history_widget_->Clear();
    if (screen_)
        screen_->RequestAnimationFrame();
}

void TUIWindow::RenderTaskHistory(const std::string &payload)
{
    cJSON *root = cJSON_Parse(payload.c_str());
    if (!root)
        return;

    std::vector<std::shared_ptr<Message>> bubbles;
    const char *kind = cJSON_GetStringValue(cJSON_GetObjectItem(root, "kind"));
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(root, "id"));
    const std::string sid = id ? id : "?";
    const bool group = kind && strcmp(kind, "group") == 0;

    if (group)
    {
        const cJSON *block = NULL;
        cJSON_ArrayForEach(block, cJSON_GetObjectItem(root, "tasks"))
        {
            const char *block_id = cJSON_GetStringValue(cJSON_GetObjectItem(block, "id"));
            const cJSON *msgs = cJSON_GetObjectItem(block, "messages");
            const char *input = cJSON_GetStringValue(cJSON_GetObjectItem(block, "input"));
            std::string head = "— task " + std::string(block_id ? block_id : "?") + " · " +
                               std::to_string(cJSON_GetArraySize(msgs)) + " messages";
            if (input && *input)
                head += " · input: " + std::string(input);
            head += " —";
            bubbles.push_back(MakeChatWidget("sys", "", head, "", EDC_APP_RENDER_PLAIN, 0));
            AppendHistoryBubbles(msgs, block_id ? block_id : "", &bubbles);
            if (block_id && *block_id)
                task_widget_->model()->MarkRead(block_id);
        }
    }
    else
    {
        const cJSON *msgs = cJSON_GetObjectItem(root, "messages");
        const char *input = cJSON_GetStringValue(cJSON_GetObjectItem(root, "input"));
        std::string head = "history of task " + sid + " · " + std::to_string(cJSON_GetArraySize(msgs)) + " messages";
        if (input && *input)
            head += " · input: " + std::string(input);
        bubbles.push_back(MakeChatWidget("sys", "", head, "", EDC_APP_RENDER_PLAIN, 0));
        AppendHistoryBubbles(msgs, sid, &bubbles);
        task_widget_->model()->MarkRead(sid);
    }
    cJSON_Delete(root);

    history_widget_->Clear();
    for (const auto &bubble : bubbles)
        history_widget_->AddMessage(bubble);
    history_view_ = true;
    screen_ ? screen_->RequestAnimationFrame() : void();
}

void TUIWindow::Post(std::function<void()> task)
{
    if (screen_)
        screen_->Post(std::move(task));
    else
        task();
}

void TUIWindow::MarkReadFromInput(const std::string &line)
{
    static const char *const kCommands[] = {"/task output ", "/task status ", "/task fg ",
                                            "/task history ", "/group history "};
    for (const char *cmd : kCommands)
    {
        const size_t len = std::strlen(cmd);
        if (line.compare(0, len, cmd) != 0)
            continue;
        const std::string rest = line.substr(len);
        size_t p = 0;
        while (p < rest.size())
        {
            const size_t start = rest.find_first_not_of(" \t", p);
            if (start == std::string::npos)
                break;
            const size_t end = rest.find_first_of(" \t\r\n", start);
            const std::string word =
                rest.substr(start, end == std::string::npos ? std::string::npos : end - start);
            if (!word.empty() && word[0] != '-')
                task_widget_->model()->MarkRead(word);
            if (end == std::string::npos)
                break;
            p = end;
        }
        return;
    }
}

void TUIWindow::OnUpdateFound(std::string tag)
{
    if (tag.empty())
        return;
    update_tag_ = std::move(tag);
    if (screen_)
        screen_->RequestAnimationFrame();
}

void TUIWindow::OnProjectConfigPrompt(int64_t session_id, std::string workdir, std::string findings)
{
    if (!project_config_dialog_ || workdir.empty() || findings.empty())
        return;
    pending_project_session_id_ = session_id;
    pending_project_workdir_ = workdir;
    project_config_dialog_->Open(workdir, findings);
    RequestFrame();
}

void TUIWindow::RequestFrame()
{
    if (screen_)
        screen_->RequestAnimationFrame();
}

void TUIWindow::PresentHistory(const std::string &payload)
{
    RenderTaskHistory(payload);
}

void TUIWindow::LoadSessionTranscript(const std::string &session_id)
{
    LoadChatTranscript(session_id.c_str());
}

void TUIWindow::SetTaskTree(const TaskSnapshot &snap)
{
    task_widget_->SetSnapshot(&snap);

    task_widget_->model()->DropSeen(presented_tasks_);
    presented_tasks_.clear();

    const std::vector<std::string> just_finished = task_widget_->TakeFinished();
    if (!just_finished.empty())
    {
        std::string line;
        for (size_t i = 0; i < just_finished.size(); i++)
        {
            std::string state;
            for (const TaskGroup &g : snap.groups)
                for (const TaskInfo &t : g.tasks)
                    if (t.task_id == just_finished[i])
                        state = t.state;
            if (i > 0)
                line += ", ";
            line += "task " + just_finished[i];
            if (!state.empty())
                line += " (" + state + ")";
        }
        line += just_finished.size() == 1 ? " finished · /task output " + just_finished.front()
                                          : " finished";
        app_->PublishBubble(session_model_->displayed_id(), "sys", line);
    }

    long long ctx = 0;
    bool estimated = false;
    long long cache_prompt = 0;
    long long cache_hit = 0;
    for (const TaskGroup &g : snap.groups)
    {
        if (!g.fg)
            continue;
        ctx = g.ctx_tokens;
        estimated = g.ctx_estimated;
        cache_prompt = g.tokens_prompt;
        cache_hit = g.tokens_cached;
        break;
    }
    status_bar_->SetContextUsage(ctx, estimated);
    status_bar_->SetCacheUsage(cache_prompt, cache_hit);
}

void TUIWindow::SyncWorking(const TaskSnapshot &snap)
{
    SyncWorkingFromSnapshot(&snap);
}

void TUIWindow::SetTodos(const TaskSnapshot &snap)
{
    const ActiveTaskTodos todos = ActiveTaskTodosOf(&snap);
    todo_widget_->SetItems(todos.items, todos.task_id);
    todo_widget_->SetOwnerState(ForegroundActiveTaskState(&snap));
}

bool TUIWindow::PresentChat(const port::ChatMessageEvent &event, const std::string &kind_str)
{
    if (!event.session_id.empty() && event.session_id != session_model_->displayed_id())
        return false;

    if (std::shared_ptr<Message> widget =
            MakeChatWidget(kind_str, event.header, event.content, event.task_id, event.render_pref, event.ts,
                           event.highlight_lang))
        chat_widget_->AddMessage(widget);

    if (!event.task_id.empty())
    {
        presented_tasks_.insert(event.task_id);
        task_widget_->model()->MarkRead(event.task_id);
    }

    return true;
}
}
