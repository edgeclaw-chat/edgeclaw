#pragma once

#include "edc_app_facade.hpp"
#include "edc_channel_dispatcher.hpp"
#include "edc_keymap.hpp"
#include "edc_clipboard.hpp"
#include "edc_colorscheme_palette.hpp"
#include "edc_ports.hpp"
#include "edc_project_config_dialog.hpp"
#include "edc_setup_dialog.hpp"
#include "edc_update_dialog.hpp"
#include "edc_task_snapshot.hpp"
#include "edc_working_indicator_view.hpp"
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <functional>
#include <memory>
#include <map>
#include <set>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace edc
{
namespace ui
{
class SidebarView;
class StatusBarView;
}

class ChatWidget;
class EdcInput;
class TaskWidget;
class TodoWidget;

bool SnapshotIsForSession(const TaskSnapshot *snap, const std::string &displayed_session);

bool TreeChangedEventWantsPull(const std::string &event_session, const std::string &reason,
                               const std::string &displayed_session);

enum class LiveOutputRoute
{
    kShown,
    kSilent,
    kOtherSession,
};
LiveOutputRoute RouteLiveOutput(const std::string &session_id, bool from_active_task,
                                const std::string &displayed_session);

class TUIWindow : public ::ftxui::ComponentBase, public control::IChannelHost, public port::IUiDispatcher
{
  public:
    explicit TUIWindow(int sandbox_override = -1, int memo_extract_override = -1, int mcp_override = -1,
                       std::shared_ptr<const port::ITerminalInfo> terminal = nullptr);
    virtual ~TUIWindow();

    TUIWindow(const TUIWindow &) = delete;
    TUIWindow &operator=(const TUIWindow &) = delete;

    bool OnEvent(ftxui::Event) override;
    ::ftxui::Element OnRender() override;

    void SetScreen(::ftxui::ScreenInteractive *screen);

    bool Ready() const
    {
        return app_ && app_->Ready();
    }

    void TickAnimations();

    bool OnInterrupt();

    void ReloadKeymap();

    bool InHistoryView() const override
    {
        return history_view_;
    }
    bool PresentChat(const port::ChatMessageEvent &event, const std::string &kind_str) override;
    void LoadSessionTranscript(const std::string &session_id) override;
    void SetTaskTree(const TaskSnapshot &snap) override;
    void SyncWorking(const TaskSnapshot &snap) override;
    void SetTodos(const TaskSnapshot &snap) override;
    void PresentHistory(const std::string &payload) override;
    void PresentMessagePayload(const std::string &mid, const std::string &payload_json) override;
    void ApplyChatBubblePage(const std::string &session_id, const std::string &payload) override;
    void RefreshSessionTabs() override;
    void RequestSessionTabs() override;
    void RequestTaskSnapshot() override;
    void RequestFrame() override;

    void Post(std::function<void()> task) override;

    void OnUpdateFound(std::string tag);

    void OnProjectConfigPrompt(int64_t session_id, std::string workdir, std::string findings);

    port::IAppFacade *App()
    {
        return app_.get();
    }

    void ExitHistoryView();

  private:
    bool history_view_ = false;

    void Submit();
    void MarkReadFromInput(const std::string &line);
    void StopForegroundTask();
    void PushInterruptHint();
    void ClearInterruptHint();
    void TickInterruptHint(std::chrono::steady_clock::time_point now);
    void OpenConnect();

    void OpenUpdate();
    ::ftxui::Element UpdateBannerElement();
    void SyncTheme();
    void LoadInputHistory();
    void SaveInputHistory();
    void RenderTaskHistory(const std::string &payload);
    void LoadChatTranscript(const char *session_id);
    void SyncWorkingFromSnapshot(const TaskSnapshot *snap);
    ::ftxui::Element RenderMain();
    ::ftxui::Element RenderTabBar();
    bool HandleKeymapAction(const std::string &action, const std::string &chord);
    ::ftxui::Element InputSeparatorElement();
    void CopySelectionToClipboard();

    enum class InputMode
    {
        Paste,
        History,
        Normal,
    };
    InputMode inputMode() const
    {
        if (in_paste_)
            return InputMode::Paste;
        if (history_view_)
            return InputMode::History;
        return InputMode::Normal;
    }
    bool HandlePasteEvent(::ftxui::Event event);
    void CommitPasteBuffer();
    bool HandleHistoryEvent(::ftxui::Event event);
    bool HandleNormalEvent(::ftxui::Event event);
    void RecomputeCommandPalette();
    bool AcceptCompletion(bool take_selected = false);

    std::shared_ptr<edc::ChatWidget> chat_widget_;
    std::shared_ptr<edc::ChatWidget> history_widget_;
    std::shared_ptr<edc::TaskWidget> task_widget_;
    std::shared_ptr<edc::TodoWidget> todo_widget_;
    std::shared_ptr<edc::EdcInput> input_;
    std::set<std::string> presented_tasks_;

    std::string input_text_;

    model::CommandPalette command_palette_;
    bool palette_loaded_ = false;

    int focused_ = 1;
    ::ftxui::Component chat_router_;
    ::ftxui::Component container_;

    int sidebar_width_ = 36;
    bool sidebar_visible_ = true;
    bool sidebar_on_left_ = false;
    int applied_sidebar_rev_ = -1;
    ::ftxui::Component split_;
    ::ftxui::Component main_area_;
    std::shared_ptr<ui::SidebarView> sidebar_;
    void RebuildSplit();
    void SyncSidebar();

    bool in_paste_ = false;
    std::string paste_buffer_;
    int paste_seq_ = 0;

    long long mid_seq_ = 0;
    std::string NewMessageMid();
    std::map<std::string, std::string> history_mid_;
    std::set<std::string> dead_mids_;
    void OnRecalledHistory(const std::string &entry);
    bool RequestPayloadForDraft();
    void RaisePasteHint(const std::string &label);
    std::string paste_hint_label_;
    Toast paste_hint_;

    std::shared_ptr<model::ChatModel> chat_model_;
    std::shared_ptr<model::SessionModel> session_model_;
    edc::keymap::Keymap keymap_;

    std::unique_ptr<port::AppFacade> app_;
    std::unique_ptr<control::ChannelDispatcher> dispatcher_;
    std::shared_ptr<const port::ITerminalInfo> terminal_;
    int64_t older_page_in_flight_ = -1;
    std::chrono::steady_clock::time_point last_older_page_req_{};

    bool bracketed_paste_on_ = false;
    bool focus_reporting_on_ = false;
    ::ftxui::ScreenInteractive *screen_ = nullptr;
    ClipboardToast clipboard_toast_;
    int press_x_ = 0;
    int press_y_ = 0;
    bool copy_pending_ = false;

    int applied_theme_rev_ = -1;
    std::shared_ptr<theme::FixedSchemePalette> scheme_provider_;

    std::shared_ptr<ui::SetupDialog> setup_dialog_;

    std::shared_ptr<ui::UpdateDialog> update_dialog_;
    std::shared_ptr<ui::ProjectConfigDialog> project_config_dialog_;
    int64_t pending_project_session_id_ = 0;
    std::string pending_project_workdir_;

    std::string update_tag_;
    std::string update_acknowledged_;

    bool working_ = false;
    std::shared_ptr<ui::WorkingIndicatorView> working_indicator_;
    std::shared_ptr<ui::StatusBarView> status_bar_;
    std::chrono::steady_clock::time_point last_spinner_frame_;
    std::chrono::steady_clock::time_point last_interrupt_{};
    std::string interrupt_hint_;
    std::chrono::steady_clock::time_point interrupt_hint_until_{};
    std::chrono::steady_clock::time_point last_remeasure_frame_;
    bool dot_breathing_ = false;
    std::chrono::steady_clock::time_point breath_started_;
    bool tabs_breathing_ = false;
    std::chrono::steady_clock::time_point tab_breath_started_;
    std::chrono::steady_clock::time_point last_tab_breath_frame_;
    std::chrono::steady_clock::time_point last_snapshot_request_;

};
}
