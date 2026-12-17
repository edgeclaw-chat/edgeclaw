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
} // namespace ui

class ChatWidget;
class EdcInput;
class TaskWidget;
class TodoWidget;

// Snapshot ownership: a reply belongs to the frontend only when it is the tree
// it is currently displaying. An empty |displayed_session| means nothing is
// adopted yet: the snapshot claims the slot (snapshots are pulled, never
// pushed, so the first reply can only be the bootstrap pull's).
bool SnapshotIsForSession(const TaskSnapshot *snap, const std::string &displayed_session);

// "session |event_session| changed for |reason|" -> should the frontend pull?
// "active" (the user switched tabs) always pulls; anything else only if it is
// the tree on screen.
bool TreeChangedEventWantsPull(const std::string &event_session, const std::string &reason,
                               const std::string &displayed_session);

// Where one live output goes: on screen, silent (a non-active task of the same
// session), or into its own session's transcript. Output with no session tag
// (command replies) is kShown.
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
    // |sandbox_override| mirrors --sandbox/--no-sandbox: -1 keeps the persisted
    // config.json value, 0 forces off, 1 forces on (per-run only).
    // |memo_extract_override| mirrors --memo-extract/--no-memo-extract with the same
    // tri-state meaning (config.json default is off). |mcp_override| mirrors --mcp/--no-mcp.
    // |terminal| supplies the width the footer trims against (nullptr = the real terminal).
    explicit TUIWindow(int sandbox_override = -1, int memo_extract_override = -1, int mcp_override = -1,
                       std::shared_ptr<const port::ITerminalInfo> terminal = nullptr);
    virtual ~TUIWindow();

    TUIWindow(const TUIWindow &) = delete;
    TUIWindow &operator=(const TUIWindow &) = delete;

    bool OnEvent(ftxui::Event) override;
    ::ftxui::Element OnRender() override;

    // The app's actors run on their own threads; adapter callbacks are
    // marshalled through this screen's task queue, so the tree is only touched
    // by the render thread.
    void SetScreen(::ftxui::ScreenInteractive *screen);

    // False when the app failed to start (bad/missing config, bad master key,
    // no terminal for the passphrase); main() then exits instead of
    // dereferencing a NULL app.
    bool Ready() const
    {
        return app_ && app_->Ready();
    }

    // Pace the window's own animations from the main-loop iteration.
    void TickAnimations();

    // Ctrl+C: the first press clears the input box, a second one in a row (within a
    // short window) quits. Returns true when the caller should exit the screen. Called
    // by main()'s top-level CatchEvent -- Ctrl+C never reaches OnEvent.
    bool OnInterrupt();

    // Reload key bindings from the store (after /keymap set; also used by tests to inject a
    // rebind without restarting).
    void ReloadKeymap();

    // ── IChannelHost hooks ───────────────────────────────────────
    // Called by ChannelDispatcher for the view actions that live outside the
    // models; events themselves are handled by the dispatcher (the AppFacade
    // sink), so production and tests share one path.
    /* History is a separate read-only view now (m376): the dispatcher never has to
     * know one is up. Kept for the harness / diagnostics, no longer a routing gate. */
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
    // A payload pull came back: header = the mid it answers ("" = that message is gone).
    void PresentMessagePayload(const std::string &mid, const std::string &payload_json) override;
    void ApplyChatBubblePage(const std::string &session_id, const std::string &payload) override;
    void RefreshSessionTabs() override;
    void RequestSessionTabs() override;
    void RequestTaskSnapshot() override;
    void RequestFrame() override;

    // IUiDispatcher: post a task to the UI thread. With no screen, Post() runs
    // synchronously.
    void Post(std::function<void()> task) override;

    // The update-check result, marshalled onto the UI thread by AppFacade.
    // Public so a harness can re-register it after exercising SetUpdateObserver
    // and drive the banner deterministically.
    void OnUpdateFound(std::string tag);

    // A session was created in a workdir with project agent config; open the selection dialog.
    void OnProjectConfigPrompt(int64_t session_id, std::string workdir, std::string findings);

    // Application port (lifetime tied to the window).
    port::IAppFacade *App()
    {
        return app_.get();
    }

    // Leave the read-only history view and return to the live chat. Esc calls it.
    // Live messages keep arriving in the live model while history is up, so this
    // is just a view swap -- no snapshot/restore and no buffering (m376).
    void ExitHistoryView();

  private:
    // True while the chat pane shows the separate read-only history view. Live
    // output keeps flowing into chat_model_/chat_widget_ the whole time.
    bool history_view_ = false;

    // Append the current input as a user message and clear the box. A bare
    // "/connect" opens the setup wizard instead of sending anything.
    void Submit();
    // Clear the sidebar's unread marker when a command names that task.
    void MarkReadFromInput(const std::string &line);
    // Esc: stop the foreground group's running task. Sends the same "/task stop" a user
    // would type (no chat bubble: the command layer's reply is the feedback).
    void StopForegroundTask();
    // While the "press Ctrl+C again to quit" hint is up: push its text to whichever
    // bottom row is showing (the footer, or the working row that replaces it).
    void PushInterruptHint();
    void ClearInterruptHint();
    // Expire the hint (called once per main-loop iteration from TickAnimations).
    void TickInterruptHint(std::chrono::steady_clock::time_point now);
    // Seed + open the setup wizard (reads the persisted config).
    void OpenConnect();

    /* Show the update dialog for whatever the check found (or the "cannot upgrade" page when
     * this copy cannot). Backs the /update command and the banner's click; a no-op when there
     * is nothing to offer. */
    void OpenUpdate();
    /* The banner element: one line, shown while a release is on offer and the modal is
     * closed. Empty element otherwise. */
    ::ftxui::Element UpdateBannerElement();
    /* Re-read config->theme once per frame; (re)install the palette provider when it
     * changed. `/theme use|off|reload` writes config on the actor thread, so a
     * per-frame compare (the /shell pattern) is the race-free way to hot-apply it. */
    void SyncTheme();
    // Seed the input history from $EDC_HOME/.tui_history (a missing file is fine).
    void LoadInputHistory();
    void SaveInputHistory();
    // `/task history <id>` / `/group history <id>` payload: split into bubbles
    // and append to the chat pane.
    void RenderTaskHistory(const std::string &payload);
    // Ask the DB-backed channel for |session_id|'s newest chat_bubbles page.
    // The reply replaces the chat model; there is no file fallback.
    void LoadChatTranscript(const char *session_id);
    // Show "processing" exactly while the foreground group's active task runs.
    void SyncWorkingFromSnapshot(const TaskSnapshot *snap);
    // Switch the log to |session_id|: the log is cleared and that session's
    // messages re-derived, so it always belongs to the displayed session.
    ::ftxui::Element RenderMain();
    // The open-session tab strip (v23). Rendered above the chat, never in the focus chain.
    ::ftxui::Element RenderTabBar();
    // Execute a keymap-resolved window action; returns true when handled.
    bool HandleKeymapAction(const std::string &action, const std::string &chord);
    // The input box's top rule, which doubles as the "how will this line be read" label
    // ("──── shell ────") when the line is anything but a plain message. Reads the live
    // draft through the facade (the same predicate the dispatch uses), so it is
    // re-evaluated every frame and cannot drift from what Enter will do.
    ::ftxui::Element InputSeparatorElement();
    // Put the selection on the clipboard and raise the chip; runs on the frame
    // after the drag was released, once FTXUI's selection is complete.
    void CopySelectionToClipboard();

    // Input mode, replacing the old if-ordering in OnEvent: paste / history /
    // normal (the dialog is judged first -- it is innermost and owns every
    // event). Each handler only handles its own mode.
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
    // Insert the collected paste (folded, when it is large enough to be worth folding).
    void CommitPasteBuffer();
    // true = consumed; false = pass through to the normal path (mouse/wheel/Alt+Enter).
    bool HandleHistoryEvent(::ftxui::Event event);
    bool HandleNormalEvent(::ftxui::Event event);
    // Refresh the completion popup from the current input text (and load its source
    // from the command table on first use).
    void RecomputeCommandPalette();
    // Fold the highlighted popup row into the input -- what Tab does, and what Enter does
    // once the user has walked the list (so Enter picks instead of sending). Returns true
    // when the input text actually changed (Enter only falls back to sending when it did
    // not: there was nothing to pick).
    // |take_selected|: Enter (the user walked the list with Up/Down) takes the highlighted
    // row whole; Tab (the default) grows the word being typed.
    bool AcceptCompletion(bool take_selected = false);

    std::shared_ptr<edc::ChatWidget> chat_widget_;
    /* The read-only task-history view (m376). It owns a SEPARATE ChatModel, so
     * filling it never touches the live log: live messages arriving while history
     * is up go straight into chat_widget_ and are there when Esc swaps back. */
    std::shared_ptr<edc::ChatWidget> history_widget_;
    std::shared_ptr<edc::TaskWidget> task_widget_;
    std::shared_ptr<edc::TodoWidget> todo_widget_;
    // Multi-line input with soft wrapping; also handed to |container_| for focus.
    std::shared_ptr<edc::EdcInput> input_;
    ::ftxui::Element prompt_;
    /* Tasks whose output was presented since the last task-tree snapshot: finished
     * ones among them are read, not unread. */
    std::set<std::string> presented_tasks_;

    std::string input_text_;

    // The completion popup, shown while the input starts with '/'. Hangs just below the
    // input. Its source (the shell's command table, via the facade) is loaded once, lazily.
    model::CommandPalette command_palette_;
    bool palette_loaded_ = false;

    // Routes keyboard focus between the chat log and the input (1 = input).
    // Declared before |container_| because the container borrows it.
    int focused_ = 1;
    // Forwards chat-pane events to whichever view (live / history) is on screen.
    ::ftxui::Component chat_router_;
    ::ftxui::Component container_;

    // Drag-adjustable split hosting the task sidebar on either edge. Rebuilt
    // whenever `/sidebar` changes visibility or side (ResizableSplit fixes its
    // child order at construction, so a rebuild is the reliable way to flip).
    // sidebar_/main_area_ are held so they outlive every split handed out.
    int sidebar_width_ = 36;
    bool sidebar_visible_ = true;
    bool sidebar_on_left_ = false;
    int applied_sidebar_rev_ = -1;
    ::ftxui::Component split_;
    ::ftxui::Component main_area_;
    // The sidebar column; held so it outlives the split it was handed to.
    std::shared_ptr<ui::SidebarView> sidebar_;
    // Rebuild |split_| from the current visible/side state and re-attach it as
    // this component's single child. Called once in the ctor and on every
    // `/sidebar` change detected by SyncSidebar().
    void RebuildSplit();
    // Per-frame watcher: if config's sidebar revision moved, adopt the new
    // visibility/side and rebuild. Mirrors SyncTheme's race-free polling.
    void SyncSidebar();

    // Set between the bracketed-paste ESC[200~ and ESC[201~, where Return is
    // inserted as a newline instead of submitting.
    bool in_paste_ = false;
    // Everything between the two markers, held until the paste ends. Pastes are
    // inserted in one go at ESC[201~: only there do we know the whole thing, and only
    // there can a large paste become ONE folded block instead of forty rows of text.
    std::string paste_buffer_;
    // Monotone per-run counter for the block labels (`[Pasted #3 · 42 lines]`): the label
    // is the payload key, so two pastes in one draft must never share one.
    int paste_seq_ = 0;

    // The mid of a submitted message: `<session>#<n>#<ms>` -- unique in this run and
    // across restarts, opaque to the kernel, remembered by the input history. It is how a
    // recalled folded block asks the store for its bytes (RequestMessagePayload).
    long long mid_seq_ = 0;
    std::string NewMessageMid();
    // history entry text -> mid. Entries submitted before this feature existed have none.
    std::map<std::string, std::string> history_mid_;
    // Mids the store no longer knows: the entry is dropped from the history instead of
    // being offered again, and nothing is asked a second time.
    std::set<std::string> dead_mids_;
    // Raised when a recall needs its payload.
    void OnRecalledHistory(const std::string &entry);
    // Ask for the payload of the draft's placeholders. False when there is nothing to ask
    // (no matching history entry: those placeholders were typed by hand).
    bool RequestPayloadForDraft();
    void RaisePasteHint(const std::string &label);
    std::string paste_hint_label_;
    Toast paste_hint_;

    // Chat log state (messages + filter + task inputs) and the displayed
    // session's identity. Widgets render them; the dispatcher writes them.
    std::shared_ptr<model::ChatModel> chat_model_;
    std::shared_ptr<model::SessionModel> session_model_;
    // v24: configurable key bindings; loaded once at construction, reloaded on /keymap changes.
    edc::keymap::Keymap keymap_;

    // App port: owns the edc_app (assembly + the only C boundary).
    std::unique_ptr<port::AppFacade> app_;
    // The AppFacade sink: turns typed events into model updates + IChannelHost hooks.
    std::unique_ptr<control::ChannelDispatcher> dispatcher_;
    // Terminal geometry port: the footer trims its fields against this width.
    std::shared_ptr<const port::ITerminalInfo> terminal_;
    /* Cursor of the older-page request currently in flight (-1 = none). A
     * wheel gesture arrives as a burst of WheelUp events while the reader sits
     * at the top (offset stays 0 as pages load); without this guard each event
     * would pull another page, auto-loading the whole log on one flick. Cleared
     * when the page reply is applied (or the session changes). */
    int64_t older_page_in_flight_ = -1;
    /* Minimum gap between older-page requests. A single wheel flick emits a
     * burst of WheelUp events over a few tens of ms; the in-flight guard alone
     * is not enough because a fast reply can clear it mid-burst. */
    std::chrono::steady_clock::time_point last_older_page_req_{};

    // True once bracketed paste was enabled, so the destructor only emits the
    // "disable" sequence when the matching "enable" ran.
    bool bracketed_paste_on_ = false;
    // Focus reporting (DECSET 1004) is enabled alongside bracketed paste; the
    // destructor emits the matching disable only when we enabled it.
    bool focus_reporting_on_ = false;
    ::ftxui::ScreenInteractive *screen_ = nullptr;
    ClipboardToast clipboard_toast_;
    // Where the left-button drag started, and whether a copy is still due. The
    // copy waits for the next frame: FTXUI rebuilds its selection while that
    // frame is drawn, and a click without movement is not a selection.
    int press_x_ = 0;
    int press_y_ = 0;
    bool copy_pending_ = false;

    /* The theme name currently installed into style::palette_provider_slot(). "" means
     * the built-in palette; SyncTheme() compares it with config->theme each frame. */
    int applied_theme_rev_ = -1;
    std::shared_ptr<theme::FixedSchemePalette> scheme_provider_;

    /* The /connect setup wizard: a modal shown on first run (and by /connect). */
    std::shared_ptr<ui::SetupDialog> setup_dialog_;

    /* The update dialog: confirm -> running -> done/failed, and the "cannot upgrade here"
     * page. Modal, same as the wizard. */
    std::shared_ptr<ui::UpdateDialog> update_dialog_;
    std::shared_ptr<ui::ProjectConfigDialog> project_config_dialog_;
    int64_t pending_project_session_id_ = 0;
    std::string pending_project_workdir_;

    /* The release the check found, empty when there is nothing to offer. This is the banner's
     * whole state: it appears when this is non-empty and the dialog is closed. */
    std::string update_tag_;
    /* The version whose dialog the user already dismissed or acted on, so re-opening the
     * banner does not re-pop the modal on every frame. */
    std::string update_acknowledged_;

    // True while the foreground group's active task runs. Owned exclusively by
    // SyncWorkingFromSnapshot(), never toggled by channel messages.
    bool working_ = false;
    // The animated "working" row, swapped in for the footer while working_.
    std::shared_ptr<ui::WorkingIndicatorView> working_indicator_;
    // Footer: working directory on the left, model/sandbox//help on the right.
    std::shared_ptr<ui::StatusBarView> status_bar_;
    // When the spinner's next repaint is due.
    std::chrono::steady_clock::time_point last_spinner_frame_;
    // When Ctrl+C was last pressed (the second press within a short window quits).
    std::chrono::steady_clock::time_point last_interrupt_{};
    // The "press Ctrl+C again to quit" hint: its text ("" = hidden) and when it expires.
    std::string interrupt_hint_;
    std::chrono::steady_clock::time_point interrupt_hint_until_{};
    // When the chat log's next post-resize re-measure frame is due (see
    // TickAnimations).
    std::chrono::steady_clock::time_point last_remeasure_frame_;
    // Whether the sidebar is currently breathing, and when that run started.
    bool dot_breathing_ = false;
    std::chrono::steady_clock::time_point breath_started_;
    // Busy session-tab icons breathe on their own clock; when the first busy tab appears the
    // breath starts at its dim end. Frames are paced by last_tab_breath_frame_ in TickAnimations.
    bool tabs_breathing_ = false;
    std::chrono::steady_clock::time_point tab_breath_started_;
    std::chrono::steady_clock::time_point last_tab_breath_frame_;
    // Throttles the periodic snapshot refresh (which is what catches background
    // task-state changes, since they send no channel message).
    std::chrono::steady_clock::time_point last_snapshot_request_;

};
} // namespace edc
