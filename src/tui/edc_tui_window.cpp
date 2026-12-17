#include "edc_tui_window.hpp"
#include "edc_chat_bubble_page.hpp"
#include "edc_api.h" /* EDC_APP_RENDER_PLAIN / _MARKDOWN */
#include "edc_chat_transcript.hpp"
#include "edc_chat_widget.hpp"
#include "edc_command_palette.hpp"
#include "edc_domain.hpp"
#include "edc_history_line.hpp"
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

// Focus reporting (DECSET 1004). With it on the terminal sends CSI I on
// focus-in and CSI O on focus-out. ftxui's parser decodes CSI I as
// Event::Special("\x1b[I") (CSI O collides with its SCO F3 mapping, but we only
// need the focus-in edge). Without it a window switch produces no input at
// all, so the app stays idle and never re-emits the caret position/shape/
// visibility sequences the terminal dropped while we were away -- the user
// sees the caret gone until a click generates a redraw. See OnEvent.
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

/* m376: history is a separate read-only view with its own ChatWidget. The chat
 * pane is rendered directly by RenderMain(), but mouse/wheel events reach it
 * through |container_|'s child list. This router sits in that slot and forwards
 * events to whichever pane is on screen, so scrolling/clicking the history view
 * drives history_widget_, not the live one underneath. It is deliberately NOT
 * focusable (keyboard belongs to the input box); only mouse events are routed. */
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

// CSI I is focus-in; matched with Event::Special below (event equality
// compares only the raw input bytes).
static const ::ftxui::Event kFocusIn = ::ftxui::Event::Special("\x1b[I");

/* Is this event an Alt+Enter in one of the encodings terminals use?
 *
 * The classic encoding is ESC followed by CR (raw mode, ICRNL off) or LF: ftxui's
 * parser fuses those two bytes into one Event::Special({27,13}) / {27,10}.
 *
 * Terminals using the kitty keyboard protocol (also WezTerm/Ghostty) instead send
 * a CSI-u sequence: ESC [ <keycode> ; <modifiers> u, with modifier 3 = Alt. Enter
 * is keycode 13 (CR) -- 10 (LF) is accepted too -- and the extended form adds a
 * ':<event>' field. xterm's modifyOtherKeys sends ESC [ 27 ; <modifiers> ; <keycode> ~,
 * again with modifier 3 for Alt. Older code only recognised the two-byte form, so on
 * those terminals Alt+Enter was silently typed as text (the two lines ran together)
 * rather than inserting a newline.
 *
 * Matching the raw input bytes is safe: these are all complete CSI sequences that
 * cannot occur as typed text, and Event equality already compares only input bytes. */
static bool IsAltEnter(const ::ftxui::Event &event)
{
    const std::string &in = event.input();

    // Classic ESC+CR / ESC+LF.
    if (in.size() == 2 && in[0] == 27 && (in[1] == 13 || in[1] == 10))
        return true;

    // kitty CSI-u: ESC [ 13 (or 10) ; 3 [ : <event>] u, with an optional leading
    // '>' (kitty's "disambiguate escape codes" prefix).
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
                // The modifier field runs to the next ':' or ';', or to the final
                // 'u' when it is the last field (the common "13;3u" form).
                const size_t mod_end = in.find_first_of(":;u", semi + 1);
                if (mod_end != std::string::npos &&
                    in.compare(semi + 1, mod_end - semi - 1, "3") == 0 &&
                    in.back() == 'u')
                    return true;
            }
        }

        // xterm modifyOtherKeys: ESC [ 27 ; 3 ; 13 ~ (modifier 3 = Alt, key 13 = Enter).
        // The prefix "\x1b[27;3;" is 7 bytes (ESC + "[27;3;").
        if (in.compare(0, 7, "\x1b[27;3;") == 0 && in.size() >= 10)
        {
            const std::string tail = in.substr(7);
            if (tail == "13~" || tail == "10~")
                return true;
        }
    }
    return false;
}

// Ctrl+C pressed twice within this window quits; a lone press only clears the input box.
constexpr auto kQuitWindow = std::chrono::milliseconds(1500);

// How much of the chat shows through the update notice: 0 is the opaque surface a toast wears,
// 1 paints nothing. A third of the way gives a surface that is clearly there without hiding
// the messages under it -- and since only the background is blended, the label stays crisp at
// any value.
constexpr float kUpdateBannerAlpha = 0.35f;

// The "press Ctrl+C again to quit" hint stays up exactly as long as a second press
// would still quit, so the hint is never shown when the second press would do nothing.
constexpr auto kHintHold = kQuitWindow;
constexpr char kInterruptHint[] = "Ctrl+C again to quit";

/* 粘贴折叠的门槛（3 行 / 150 字节）。
 *
 * 折叠只在屏幕上有意义：一段两行的东西塞进输入框还不至于失控，一段四十行的会。所以
 * 低于门槛就原样插入 —— 行为与手打完全一致，用户看不出区别。 */
constexpr int kPasteFoldLines = 3;
constexpr int kPasteFoldChars = 150;

// The state of the foreground group's active task -- the task whose todo list
// the sidebar shows -- or "" when there is none. Only the foreground group's
// active task counts: a busy sibling in the same group is not the foreground
// process, so it must not light the spinner up or repaint the todo list, which
// belongs to this one task. Both ForegroundProcessBusy below and the todo widget
// read this, so they cannot disagree about which task owns the list.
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
        return ""; // foreground group exists but has no active task marked
    }
    return ""; // no foreground group at all
}

// The animated row reflects the scheduler's process state, not the channel
// stream: it spins exactly while the foreground group's active task runs (LLM
// generating or a tool chain in flight). Other members of the group, background
// groups, completed tasks and tasks waiting for input/deps never count as busy.
bool ForegroundProcessBusy(const TaskSnapshot *snap)
{
    return style::TaskStateProcessing(ForegroundActiveTaskState(snap));
}

// How often the working spinner (and the sidebar's breathing task marker, which
// shares this tempo) repaints. The whole tree is rebuilt and rewritten on every
// animated frame -- perf showed ~80% of CPU in the render loop while a task was
// processing -- so this is a smoothness/power trade-off. The breath is a 1.8s
// cosine curve (kBreathPeriodMs): 33ms gave 54 steps/cycle (smooth but ~0.5 core
// idle-busy), 100ms gave 18 steps/cycle and visibly stuttered. 50ms (~20fps, 36
// steps/cycle) keeps the breathing smooth while cutting repaints ~40% vs 33ms.
// See TickAnimations() for why the pacing cannot live in the render.
constexpr long long kSpinnerFrameMs = 50;

// Cadence of the frames that drain the chat log's post-resize re-measure (see
// TickAnimations). The work is invisible cleanup (off-screen rows only), so it
// runs on the spinner's tempo: a drag supplies its own frames anyway, and this
// only has to keep them coming until the log's scroll geometry has settled.
constexpr long long kRemeasureFrameMs = 33;

// Todo sidebar content: the foreground group's active task -- its id and its own
// todo list, which is part of the task state (todowrite attaches it to the task
// that called it). The snapshot already says which task is active, so it is the
// single source of truth here too; the id keeps the section readable once it is
// collapsed.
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
            // The id honesty: this is the task the section follows. Whether it is
            // worth showing is the widget's call -- an empty list shows none.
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
        return todos; // foreground group exists but has no active task marked
    }
    return todos; // no foreground group at all
}

// $EDC_HOME/.tui_history stores one recalled entry per line: see edc_history_line.hpp for
// the shape (`<mid>\t<text>`, with the text escaped so newlines and tabs survive).

} // namespace

TUIWindow::TUIWindow(int sandbox_override, int memo_extract_override, int mcp_override,
                     std::shared_ptr<const port::ITerminalInfo> terminal)
    : input_text_(""), terminal_(terminal ? std::move(terminal) : port::TerminalInfo::Shared())
{
    // Models first: the chat view renders them, the dispatcher writes them.
    chat_model_ = std::make_shared<model::ChatModel>();
    session_model_ = std::make_shared<model::SessionModel>();

    chat_widget_ = std::make_shared<ChatWidget>(chat_model_);
    /* History is a separate read-only view with its OWN model (m376). Live
     * messages therefore keep landing in chat_model_/chat_widget_ while a task
     * history is on screen; Esc is just a view swap, not a snapshot restore. */
    history_widget_ = std::make_shared<ChatWidget>(); // self-owned, separate model
    task_widget_ = std::make_shared<TaskWidget>();
    todo_widget_ = std::make_shared<TodoWidget>();
    working_indicator_ = std::make_shared<ui::WorkingIndicatorView>();
    // The status row reads the session model + terminal width; the sandbox state and the
    // sidebar width are pulled per frame (both change at runtime). The shell-like syntax
    // switch is NOT a footer field (it changes once in a blue moon and its effect is
    // shown where it matters -- see the input line).
    status_bar_ = std::make_shared<ui::StatusBarView>(
        session_model_, terminal_, [this] { return app_ && app_->SandboxEnabled(); },
        [this] { return sidebar_visible_ ? sidebar_width_ : 0; },
        [this] { return app_ ? app_->ContextWindow() : 0; });

    const auto &pal = style::palette();
    // The prompt glyph is a step darker than the input box's frame (style::input_prompt_color):
    // a one-cell glyph at the badge's brightness reads as a lamp, not as punctuation.
    prompt_ = ::ftxui::text("❯ ") | ::ftxui::color(style::input_prompt_color(pal)) | ::ftxui::bold;

    // Multiline chat draft with soft (visual) wrapping. Long unbroken lines
    // wrap onto following rows instead of overflowing the input width;
    // Alt+Enter / pasted newlines still create real '\n' in the content. The
    // placeholder is dimmed by the widget itself (no InputOption transform).
    input_ = std::make_shared<edc::EdcInput>(
        &input_text_, "Type a message, or /help for commands, Alt+Enter for a newline...");
    /* An `@path` wears its mark only when the reference is REAL. The check goes through the
     * app (session directory + sandbox + existence), which is also where the mention pass
     * resolves it at submit time -- so the colour cannot promise something the pass refuses. */
    edc::SetMentionPathCheck([this](const std::string &path) {
        return app_ && app_->MentionExists(session_model_->workdir(), path);
    });
    // A recalled line may carry folded blocks whose bytes only the store still has: ask
    // for them as soon as the entry lands in the box (they arrive in a few milliseconds).
    input_->SetRecallHook([this](const std::string &entry) { OnRecalledHistory(entry); });

    /* Route chat-pane mouse/wheel events to the widget currently on screen
     * (m376). RenderMain draws the active pane through this router as well, so
     * its hit box and its OnEvent stay in sync across a view swap. */
    chat_router_ = std::make_shared<ChatPaneRouter>(chat_widget_, history_widget_, [this] { return history_view_; });
    container_ = ::ftxui::Container::Vertical({chat_router_, input_}, &focused_);

    // Left pane = chat + input + footer (see RenderMain); right pane = the task tree
    // (TaskWidget) with the todo list (TodoWidget) stacked under it. Both sections
    // are always present (an empty list still shows its "▾/▸ Todos 0/0" header, so
    // the sidebar is stable from startup) and take only their natural height.
    // ResizableSplit keeps "main" on the right at a drag-adjustable width; its
    // separator is style::split_gutter, so the sidebar stays borderless while the
    // seam between the two panes is still findable (and grabbable).
    /* The left column keeps the backdrop, and the message bubbles keep pane_bg --
     * exactly the layout the widgets themselves draw, unchanged. It is deliberately
     * NOT painted pane_bg as a whole: a pane-coloured bubble on a pane-coloured panel
     * is 1:1, so two messages and the space between them became one flat field and no
     * block edge could be found at all. Against the backdrop a bubble is 1.29:1 -- a
     * real step -- and the backdrop is the palette's own colour (theme::palette's
     * window_bg, the same one the split gutter and the frame use) rather than whatever
     * the terminal happens to be themed with, which is what makes the edge measurable.
     * The pane's outer edge is still the gutter's hairline (style::split_gutter). */
    main_area_ = ::ftxui::Renderer(container_, [this] {
        return RenderMain();
    });
    // The sidebar column is a real component (ui::SidebarView, built in
    // edc_sidebar.cpp) so a test can compose the very same layout: both sections
    // fit-content with their headers pinned, the tree anchored to its bottom --
    // that anchoring keeps the active task's row on screen when the todo list has
    // a lot to say.
    sidebar_ = std::make_shared<ui::SidebarView>(task_widget_, todo_widget_);
    /* Build the first split with the defaults (visible, right). The real config
     * is adopted by SyncSidebar() on the first OnRender, once the app/facade
     * exists and can answer for sidebar_rev. That path also handles every later
     * `/sidebar` change, so there is exactly one place that rebuilds the split. */
    RebuildSplit();

    // The dispatcher is the AppFacade sink; it updates the models and calls back
    // into this window (IChannelHost) for the view actions. Created before the
    // app so the port can register it as its channel sink.
    dispatcher_ = std::make_unique<control::ChannelDispatcher>(*chat_model_, *session_model_, *this);

    // The app port owns the edc_app: it starts the app, registers the channel
    // adapter (translating C messages into typed events, handed to |dispatcher_|
    // as IChannelSink and marshalled through this window as IUiDispatcher), and
    // frees it in its destructor.
    /* Scrolling to the oldest loaded row asks the actor for the previous page.
     * The model owns the cursor; the UI only reports that it reached the top. */
    chat_widget_->SetReachedTopCallback([this]() {
        if (!app_ || !app_->Ready() || !chat_model_ || !chat_model_->has_more())
            return;
        /* A wheel flick is a burst of WheelUp events with offset pinned at 0.
         * Only one page may be in flight; the rest of the burst is ignored. */
        if (older_page_in_flight_ >= 0)
            return;
        /* Rate-limit across a whole gesture: a fast reply could otherwise clear
         * the in-flight guard mid-burst and let later events pull more pages. */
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

    // AppFacade is not Ready() (after logging the reason) when the app cannot
    // start: unreadable config, undecryptable API key, no terminal for the
    // passphrase, env init failure. Every call below needs it, so stop here.
    // main() sees Ready() == false and exits cleanly.
    if (!app_->Ready())
        return;

    /* Recovery mode: pre-fill the input with a short hint so the user can press Enter to have
     * the agent start salvaging. The full playbook is in <scratch home>/RECOVERY.md, which the
     * agent can read with its file tools. */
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

    // Read the model once for the footer (the app has just loaded its config);
    // the footer itself is rebuilt per frame so it can fit the pane.
    {
        std::string model;
        if (app_->ConfigModel(&model))
            status_bar_->SetModel(model);
    }

    // First-run setup page: a modal like /connect, opened ONCE while config.json is not
    // "onboarded". Finish persists (LLM settings + context window + the flag); Skip (or
    // Esc) just marks it done, leaving the settings as they are.
    setup_dialog_ = std::make_shared<ui::SetupDialog>(App(), [this] {
        /* Finish persisted a new model: refresh the footer with it. */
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
        /* Whether a key exists, never the key itself (see SetupConfig). */
        seed.has_stored_key = App()->HasApiKey();
        if (App()->ConfigModel(&s))
            seed.model = s; /* ticks the config's current provider/model in the lists */
        setup_dialog_->Open(seed);
    }

    /* The update dialog. The two callbacks are the whole of its coupling to the app: it asks
     * for an upgrade and it asks for the manual command. Everything else -- fetching, spawning,
     * timing out -- stays behind the facade. */
    update_dialog_ = std::make_shared<ui::UpdateDialog>(
        [this](const std::string &tag) {
            /* Start the upgrade; the dialog is already in RUNNING, so a failure here means
             * the work never began and has to be reported as such. */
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
        /* Esc while the installer runs: kill it. This is the difference between "abandoned"
         * and "hidden but still replacing your binary". A cancel during the download stage
         * waits for that fetch to return (it has no cancellation hook), which is at most its
         * own timeout. */
        [this]() { app_->UpdateCancel(); });

    /* The check reports here, on the UI thread (the facade marshals it). Record the tag and
     * ask for a frame: the screen is idle by the time the check lands, so without the request
     * the banner would only appear at the user's next keystroke. */
    app_->SetUpdateObserver([this](std::string tag) { OnUpdateFound(std::move(tag)); });

    /* The project-config dialog: one checkbox per discovered MCP server + select-all, native
     * ftxui controls. Its only coupling to the app is the decision callback. */
    project_config_dialog_ = std::make_shared<ui::ProjectConfigDialog>([this](const std::string &keys) {
        app_->ApplyProjectMcpDecision(pending_project_session_id_, pending_project_workdir_, keys);
    });
    app_->SetProjectConfigPromptObserver(
        [this](int64_t session_id, std::string workdir, std::string findings) {
            OnProjectConfigPrompt(session_id, std::move(workdir), std::move(findings));
        });

    // The transcript store owns the chat-log file I/O (path, append, replay); it
    // needs the app port for the workspace path and the symlink-safe writes.

    // Restore the recall history saved by previous runs (ArrowUp/ArrowDown in the
    // box). Missing file on first run just leaves the box with no history. Read
    // through the app port, so this must come after it is constructed.
    LoadInputHistory();

    // Populate the sidebar once the app is running (its response is routed
    // through the adapter into the dispatcher), and learn from that
    // first snapshot which session we are showing. Nothing here reads the
    // session store: it belongs to the actor thread, and the snapshot already
    // names what we need.
    RequestTaskSnapshot();
    // v23: learn the open-session tab strip the same way (actor read, no direct store access).
    RequestSessionTabs();
    // v24: load the persisted keymap (falls back to built-in defaults with no store).
    ReloadKeymap();
}

void TUIWindow::Submit()
{
    // A recalled block whose bytes have not arrived yet would go out as the literal
    // `[Pasted #1 · 42 lines]`. Ask again and hold the send: folding must never change what
    // is sent. (When there is nothing to ask for, those placeholders were typed by hand --
    // they are text, and sending them is right.)
    if (input_->HasUnresolvedBlocks() && RequestPayloadForDraft())
    {
        RaisePasteHint(" Fetching the pasted block… ");
        if (screen_)
            screen_->RequestAnimationFrame();
        return;
    }

    // What the line SAYS, not what the box shows: a folded block expands here, so the
    // bubble, the transcript, the history check and the message the app receives all see
    // the same bytes the user would have typed. Folding never changes meaning.
    const std::string expanded = input_->ExpandedDraft();
    const auto first = expanded.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
    {
        input_text_.clear();
        input_->Reset(); // the library keeps its blocks: a history entry still needs them
        return;
    }
    const auto last = expanded.find_last_not_of(" \t\r\n");
    std::string message = expanded.substr(first, last - first + 1);

    /* What the user SAW, and what the bubble/transcript record: a folded block stays the
     * placeholder it was in the box (the bytes go to the app, not to the screen). Without
     * a folded block the two strings are the same one. */
    std::string draft_entry = input_text_;
    const auto d_first = draft_entry.find_first_not_of(" \t\r\n");
    const auto d_last = draft_entry.find_last_not_of(" \t\r\n");
    draft_entry = d_first == std::string::npos ? std::string() : draft_entry.substr(d_first, d_last - d_first + 1);

    // "/connect" is handled locally: open the setup wizard and do not send anything to
    // the app or record it as a chat message. It is the same page the first run shows.
    if (message == "/connect")
    {
        input_text_.clear();
        input_->Reset();
        RecomputeCommandPalette();
        OpenConnect();
        return;
    }

    // "/update" is local for the same reason, and for one more: the dialog is the only place
    // that can say what the update costs, so the command must not become a chat message that
    // scrolls away. With nothing on offer it says so instead of opening an empty dialog.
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

    // The echo bubble names no task: the input predates its task and nothing here
    // guesses which task it will become. While no selection is active that is all
    // the log needs; under a selection the input is drawn from the task's own
    // raw_input, as the first user message of its history (ChatWidget::SetTaskInputs),
    // so it is hidden here and shown there. Publish it through the channel actor so
    // it is persisted to chat_bubbles and survives a restart; the actor hands the
    // same bytes back for display. |shown| keeps folded pastes as the placeholder
    // the user saw (not the expanded text), so the stored/read-back bubble matches
    // what was on screen.
    const std::string &shown = draft_entry.empty() ? message : draft_entry;
    app_->PublishBubble(session_model_->displayed_id(), "user", shown);
    // Only what this draft actually references travels with the message.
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
    // The mid is what lets a recalled line fetch its bytes back from the store.
    const std::string mid = NewMessageMid();
    input_text_.clear();
    input_->Reset(); // caret/scroll back to the start after the external clear
    RecomputeCommandPalette();
    // Record the submitted line for ArrowUp recall and persist it so history survives a
    // restart. A folded entry is recorded like any other: its bytes live on the message,
    // and the mid (stored next to the entry) is how a recall gets them back.
    if (!draft_entry.empty())
    {
        input_->AddHistory(draft_entry);
        history_mid_[draft_entry] = mid;
        SaveInputHistory();
    }

    /* Naming a task in a command counts as looking at it: drop its unread marker now,
     * without waiting for the next snapshot (the task's own state does not change). */
    MarkReadFromInput(message);

    app_->ResetFileCandidates(); /* a submission may have created files */
    app_->SendUserMessage(session_model_->displayed_id(), message, payload_json, mid);
    chat_widget_->ScrollToBottom();

    // A new message may spawn/attach a task, so refresh the sidebar tree. The
    // request is queued behind the user message on the scheduler thread, so
    // its snapshot already reflects the new foreground task's state.
    RequestTaskSnapshot();

    // The animated status is not started here and not tied to message types: the
    // snapshot (this one or the next periodic one) flips the spinner through
    // SyncWorkingFromSnapshot(). Ask for a frame so the submitted message paints now.
    if (screen_)
        screen_->RequestAnimationFrame();
}

void TUIWindow::StopForegroundTask()
{
    // The same thing a typed "/task stop" does, minus the chat bubble: nothing here was
    // typed, and the command layer's own reply is the feedback. With no id the command
    // stops the foreground group's active task.
    app_->SendUserMessage(session_model_->displayed_id(), "/task stop", "", "");
    RequestTaskSnapshot();
    if (screen_)
        screen_->RequestAnimationFrame();
}

bool TUIWindow::OnInterrupt()
{
    const auto now = std::chrono::steady_clock::now();
    // A second Ctrl+C within the window quits; a lone press just clears the input box
    // and arms the next one. (Ctrl+C never reaches OnEvent: main()'s top-level
    // CatchEvent routes it here.)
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

    // Say what the second press would do, in the bottom-left corner (the footer, or the
    // working row while a task runs).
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
        // Keep frames coming, so the hint goes away on time even while nothing else is
        // repainting.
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
    // Seed the setup wizard from the persisted config (the same seed the first-run
    // auto-open uses); the model ticks the config's current choice in the lists. The API key
    // is only reported as present/absent -- an existing key is never put into the field.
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
    /* <session>#<n>#<ms>: unique per run (the counter) and across runs (the millisecond
     * clock), readable in a log, and narrow enough that LooksLikeMid() can tell it from a
     * pasted line that happens to contain a tab. Opaque to the kernel -- it only stores it. */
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
    /* A recalled line whose placeholders this widget does not know: the bytes are in the
     * store, under the mid recorded with that entry. Nothing is asked twice. */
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

    /* The draft was recalled from the history: name the entry and ask for its payload.
     * A draft that matches no entry has placeholders the user typed by hand -- there is
     * nothing to fetch, and they are text. */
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
    /* Whatever this reply turns out to be, it ends the in-flight older-page
     * request so the next scroll burst may ask again. RAII keeps every early
     * return correct. */
    struct GuardClear
    {
        int64_t &slot;
        ~GuardClear() { slot = -1; }
    } guard{older_page_in_flight_};

    if (!chat_model_ || session_id != session_model_->displayed_id())
        return;

    /* A cursor-0 reply is the newest DB page (startup / session switch). A
     * positive cursor is an older page fetched while the reader scrolled up.
     * Both are ordinary async replies now: no 3s wait, no file fallback. */
    edc::ChatBubblePageReply reply;
    if (!edc::DecodeChatBubblePageReply(session_id.c_str(), payload.c_str(), &reply))
        return;

    const bool applied = reply.before_seq == 0 ? chat_model_->LoadFromPage(session_id, payload)
                                               : chat_model_->ApplyOlderPage(session_id, payload);
    if (!applied)
        return;
    if (reply.before_seq == 0)
        chat_widget_->ScrollToBottom();
    /* LoadFromPage / ApplyOlderPage already rebuilt visible_ and notified the widget. */
    RequestFrame();
}

void TUIWindow::PresentMessagePayload(const std::string &mid, const std::string &payload_json)
{
    struct edc_payload *payload = edc_payload_from_json(payload_json.c_str());
    if (edc_payload_empty(payload))
    {
        /* The message is gone (its session was removed, or the store never had it). Offering
         * that history line again would put a placeholder in the box that can never be
         * expanded, so it is dropped -- "查不到就跳过该条", never a literal placeholder. */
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

    /* Its bytes are back in the library: ExpandedDraft() starts working, the badge and the
     * next submit see the real line. */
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
        return; // first run (or unreadable): start with an empty history

    input_->ClearHistory();
    history_mid_.clear();
    std::string line;
    while (std::getline(file, line))
    {
        if (!line.empty() && line.back() == '\r') // tolerate CRLF files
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
    // Symlink-safe (the file sits in $EDC_HOME; still never follow a link).
    app_->WriteFile(path, out.data(), out.size(), /*append=*/false, /*under_workspace=*/false);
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
    using edc::keymap::action::kSessionJumpPrefix;
    using edc::keymap::action::kSessionNew;
    using edc::keymap::action::kSessionNext;
    using edc::keymap::action::kSessionPrev;

    // Send a command through the actor (the store/manager belong to that thread). Bubbles are
    // suppressed ("" content path is the command itself); the command layer's reply is the
    // feedback. Same mechanism as StopForegroundTask.
    const auto send = [this](const std::string &cmd) {
        app_->SendUserMessage(session_model_->displayed_id(), cmd, "", "");
        RequestFrame();
    };

    const auto &tabs = session_model_->tabs();
    const std::string &displayed = session_model_->displayed_id();

    if (action == kSessionNext || action == kSessionPrev)
    {
        if (tabs.size() < 2)
            return true; // nothing to switch to, but consume the key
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

    if (action.compare(0, strlen(kSessionJumpPrefix), kSessionJumpPrefix) == 0)
    {
        const std::string digit = action.substr(strlen(kSessionJumpPrefix));
        if (digit.size() == 1 && digit[0] >= '1' && digit[0] <= '9')
        {
            const size_t idx = (size_t)(digit[0] - '1');
            if (idx < tabs.size())
                send("/session switch " + tabs[idx].id);
            return true;
        }
    }

    if (action == kSessionNew)
    {
        // Bind the new session to the current workdir when known; else let /session new use cwd.
        const std::string wd = session_model_->workdir();
        send(wd.empty() ? "/session new ." : ("/session new " + wd));
        return true;
    }

    if (action == kSessionClose)
    {
        send("/session close");
        return true;
    }

    if (action == edc::keymap::action::kHelp)
    {
        send("/keymap list");
        return true;
    }

    return false; // not a window-level action we own; let the normal path handle it
}

void TUIWindow::RequestTaskSnapshot()
{
    /* Test mode: do not pull the tree. Pulls from the constructor and from
     * callbacks arrive as an async reply that, with no SetScreen(), runs inline on
     * the runner thread (Post()'s else branch) and races the test's own assertions
     * over the same widget. Setting this removes that path entirely
     * (tests/test_tui_dispatch.cpp). */
    if (getenv("EDGECLAW_TUI_NO_PULL"))
        return;
    last_snapshot_request_ = std::chrono::steady_clock::now();
    // Name the tree we are currently displaying; another session's tree is not ours.
    app_->RequestTaskSnapshot(session_model_->displayed_id());
}

// Build one chat bubble. The factory lives in edc_message.cpp so the live
// channel path, the restart replay and the windowed loader all construct the
// same shape. |kind| is the bridge's tag: user | tool | thought | reply | sys.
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
    // The rule lives in domain::SnapshotClaimPolicy; this is a thin legacy entry.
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
    // The legacy enum (LiveOutputRoute) maps one-to-one onto domain::OutputRoute.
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
    /* Any older-page request from the previous session is now irrelevant: a
     * late reply would be dropped by the displayed-id check anyway. Clear the
     * in-flight guard so the new session can page immediately. */
    older_page_in_flight_ = -1;
    chat_widget_->Clear();
    /* The cached workdir belongs to the session being replaced: SessionModel::Reset
     * drops it rather than show a value we already know is wrong. The next snapshot
     * (pulled right after every switch) refills it. */
    const std::string id = session_id ? session_id : "";
    session_model_->Reset(id);

    /* chat_bubbles is the only source. Request the newest page and let its reply
     * LoadFromPage() replace the model: no synchronous 3s wait and no actor runner
     * blocked waiting for its own reply. The authoritative page may clear live
     * bubbles when it arrives; until then the switched-to session starts empty.
     *
     * EDGECLAW_TUI_NO_PULL is the same harness switch RequestTaskSnapshot uses:
     * with no ftxui screen, a real actor reply would run inline on the runner
     * thread and race assertions. Tests feed the page explicitly. */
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
        // The view owns the timing: restart its clock on the busy transition
        // (the run always starts at the first cell).
        working_indicator_->Restart();
        // Start the spinner's cadence from the frame requested just below.
        last_spinner_frame_ = std::chrono::steady_clock::now();
    }
    // A transition here can happen while the render loop is otherwise idle
    // (e.g. the first snapshot after a submit starts the animation), so ask
    // for a frame to repaint the footer/spinner row.
    if (screen_)
        screen_->RequestAnimationFrame();
}

void TUIWindow::TickAnimations()
{
    // The spinner must not ask for a frame from inside its own render: that pins
    // the whole TUI to the loop's rate for as long as a task runs. Its repaints
    // are paced from this once-per-iteration hook (see main.cpp) instead.
    if (!screen_)
        return;

    const auto now = std::chrono::steady_clock::now();
    // Expire the "press Ctrl+C again to quit" hint (and keep repainting while it is up).
    TickInterruptHint(now);

    // The sidebar's breathing (a processing task's marker) runs on the working
    // bar's tempo. Feed it the clock here, off the render path; a run that starts
    // after nothing was breathing begins at the dim end and blooms in.
    //
    // The task tree answers for itself (its rows carry the state). The todo list
    // is deliberately *not* animated: its in_progress row is a static highlight
    // whose colour comes from the owning task's state, so it is set with the items
    // (see the snapshot handler) rather than fed a clock here.
    const bool processing = task_widget_ && task_widget_->HasProcessingTask();
    if (processing && !dot_breathing_)
        breath_started_ = now;
    dot_breathing_ = processing;
    const auto breath_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - breath_started_).count();

    if (task_widget_)
        task_widget_->SetBreath(breath_ms);

    // Busy session-tab icons breathe too. A busy tab can be in a BACKGROUND session (no working
    // bar, no sidebar processing), so drive its frames here independently. When the first busy
    // tab appears, restart the breath at its dim end.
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

    // The chat log is the other thing that finishes work off the render path: a
    // sidebar drag re-measures only the rows on screen and leaves the rest as
    // estimates (see MessageList). Keep a throttled frame coming until that
    // drains, so the scroll geometry settles right after the drag instead of the
    // next time the reader happens to scroll.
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

    // A background task can process while the foreground process is idle, so the
    // sidebar's breathing, not just the spinner, keeps requesting frames.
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
    // The badge answers "how will this line be read", so it reads the EXPANDED draft: a
    // folded block whose text starts with `/` is a command, and the badge must say so
    // before the user presses Enter (m175: 逐行判定可见).
    const edc_input_mode mode = app_ ? app_->InputMode(input_->ExpandedDraft()) : EDC_INPUT_TEXT;
    const std::string label = InputModeLabel(mode);
    const std::string icon = InputModeIcon(mode);

    // One colour for the whole frame: the rules and the badge's fill are the same mid-tone
    // accent, so the line runs straight into the badge. The label is black ink on that fill
    // (the contrast that works on both palettes); only the icon carries a semantic hue.
    const auto &pal = style::palette();
    const ::ftxui::Color rule = style::input_frame_color(pal);
    const ::ftxui::Color badge = rule;
    const ::ftxui::Color ink = style::input_frame_ink();
    // The icon's hue says what the line will be read as: a plain message stays neutral (black),
    // while command / local shell / shell-like / syntax error each get their own signal colour.
    const ::ftxui::Color icon_col = mode == EDC_INPUT_REJECTED ? pal.error
                                    : mode == EDC_INPUT_SHELL ? pal.warn
                                    : mode == EDC_INPUT_LOCALSHELL ? pal.accent
                                    : mode == EDC_INPUT_COMMAND ? pal.ok
                                                                : ink;

    // The empty box is the one state with no label: nothing is being read yet, and an
    // untouched input should not look decorated.
    if (input_text_.empty())
        return ::ftxui::separator() | ::ftxui::color(rule);

    // The exception writes its name INTO the rule, near its left end: a short run of the
    // line, then the label, then the line running to the right edge. (Centred between two
    // equal runs looked decorative and cost the eye a jump; the label belongs to the line
    // the input box starts on, so it sits where reading starts.)
    //
    // `| flex` is load-bearing on the trailing run: a bare separator in an hbox gets one
    // column and draws the VERTICAL glyph (│), while a stretched one sees a line box and
    // draws "─". The leading run is a fixed 3 columns, which is what keeps the label at the
    // left instead of floating to the middle of the row.
    //
    // A filled badge on the rule line: black bold label, with just the icon in its signal hue.
    return ::ftxui::hbox({::ftxui::separator() | ::ftxui::size(::ftxui::WIDTH, ::ftxui::EQUAL, 3) |
                              ::ftxui::color(rule),
                          ::ftxui::text(" " + icon) | ::ftxui::bgcolor(badge) |
                              ::ftxui::color(icon_col) | ::ftxui::bold,
                          ::ftxui::text(" " + label + " ") | ::ftxui::bgcolor(badge) |
                              ::ftxui::color(ink) | ::ftxui::bold,
                          ::ftxui::separator() | ::ftxui::flex | ::ftxui::color(rule)});
}

::ftxui::Element TUIWindow::RenderTabBar()
{
    const auto &pal = style::palette();
    const auto &tabs = session_model_->tabs();
    // A top "chrome" band in its own row. It uses the BACKDROP colour (window_bg), which is a
    // visible step darker than the chat's pane_bg, so the band reads as navigation chrome rather
    // than more conversation text -- this is the boundary nvim gets from the terminal edge.
    // Inactive labels are grey, the selected tab is a clearly brighter block with bright bold
    // text, and tabs are joined by a thin separator (bufferline's separator_style="thin").
    if (tabs.empty())
        return ::ftxui::text("") | ::ftxui::bgcolor(pal.window_bg);

    constexpr int kTabWidth = 18;
    // The same Nerd Font glyph (U+F0B1A, alpha-r-box-outline) marks every session; state is
    // carried by colour alone -- idle is dim/grey, running breathes with the theme accent. ftxui
    // counts private-use glyphs as one column, so it fits the fixed-width block.
    constexpr const char *kIdleIcon = "󰬚";
    constexpr const char *kBusyIcon = "󰬚";
    const long long tab_breath_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                              tab_breath_started_)
            .count();
    const ::ftxui::Color band_bg = pal.window_bg;                          // darker than the chat surface
    const ::ftxui::Color selected_bg = ::ftxui::Color::Interpolate(0.34f, pal.window_bg, pal.text);
    const ::ftxui::Color inactive_fg = pal.text_dim;                       // grey on the dark band

    ::ftxui::Elements cells;
    for (size_t i = 0; i < tabs.size(); i++)
    {
        const bool active = tabs[i].id == session_model_->displayed_id();
        const std::string name = tabs[i].name.empty() ? tabs[i].id : tabs[i].name;
        // Show the session id followed by a dash and the name -- "3-dev". The id is what
        // `/session switch <id>` takes; the name alone (often just "default") does not identify
        // it. The id is clipped to 2 digits; the name absorbs the rest of the fixed-width block.
        constexpr int kMaxIdDigits = 2;
        std::string id = tabs[i].id.substr(0, (size_t)kMaxIdDigits);
        const std::string id_field = id + "-";
        const int name_budget = kTabWidth - 1 - 1 - (int)id_field.size(); // icon + icon gap + id-
        std::string short_name = name.substr(0, (size_t)name_budget);
        short_name.append((size_t)(name_budget - (int)short_name.size()), ' ');
        const std::string label = id_field + short_name;

        const ::ftxui::Color bg = active ? selected_bg : band_bg;
        // bufferline's thin separator between tabs. Its background follows the tab on its RIGHT:
        // when that tab is selected the separator is part of the bright block, so the highlight
        // covers the tab's full width with no dark sliver on its left edge.
        if (i > 0)
            cells.push_back(::ftxui::text("▏") | ::ftxui::color(pal.line_dim) | ::ftxui::bgcolor(bg));
        // Pure white + bold for the active label, brighter than the theme's normal text (a muted
        // blue-white on tokyonight). The shell icon takes a distinct theme colour (md_h5 -- a
        // vivid purple on tokyonight) breaking the sea of yellow/green/blue. Inactive stays grey.
        const ::ftxui::Color fg = active ? ::ftxui::Color::RGB(255, 255, 255) : inactive_fg;
        // Icon colours come straight from the active colourscheme -- no local blending -- so a
        // theme switch recolours them consistently. The busy icon breathes in the ICON's own hue
        // (md_h5) rather than switching to the accent hue; idle-active is md_h5, inactive grey.
        if (tabs[i].busy)
            cells.push_back(::ftxui::text(kBusyIcon) |
                            ::ftxui::color(style::breath(pal.md_h5, tab_breath_ms)) |
                            ::ftxui::bgcolor(bg));
        else
            cells.push_back(::ftxui::text(kIdleIcon) |
                            ::ftxui::color(active ? pal.md_h5 : inactive_fg) | ::ftxui::bgcolor(bg));
        cells.push_back((active ? ::ftxui::text(" " + label) | ::ftxui::bold
                                : ::ftxui::text(" " + label)) |
                        ::ftxui::color(fg) | ::ftxui::bgcolor(bg));
    }
    // The unused tail of the band keeps the same surface, like nvim's TabLineFill.
    cells.push_back(::ftxui::text(" ") | ::ftxui::bgcolor(band_bg) | ::ftxui::flex);
    return ::ftxui::hbox(std::move(cells));
}

::ftxui::Element TUIWindow::RenderMain()
{
    // The tab strip is a pure render row: it is not part of container_ and never takes focus,
    // so the caret in the input stays put (m232). Tab switching is a window-level keymap action.
    auto tab_bar = RenderTabBar();
    auto input_row = ::ftxui::hbox({prompt_, input_->Render() | ::ftxui::flex});

    // The status row shares this pane's width (the input's), so the right-aligned
    // model + "/help" stop at the input's right edge and never spill into the
    // sidebar. The "Copied to clipboard" chip floats over the chat pane's own
    // top-right corner as an overlay, and asking for a frame while it is up is what
    // keeps the fade moving (an idle screen is not redrawn otherwise).
    /* History is a separate read-only view (m376): render its own widget while
     * it is up. The live widget keeps its model untouched underneath. */
    auto chat = history_view_ ? history_widget_->Render() : chat_widget_->Render();
    const auto toast_now = std::chrono::steady_clock::now();

    /* The update notice. An overlay rather than a layout row, and translucent (see
     * TranslucentChipElement): a line between the chat and the input used to cost one row of
     * conversation for as long as the release went uninstalled. Hidden while the dialog is
     * open, which says the same thing with more detail.
     *
     * It shares the top-right corner with the toasts, and the toasts give way by starting
     * below it (see rows_below_banner) rather than being painted over: the notice can stand
     * for days, so "the copy confirmation was never visible" would be a permanent condition,
     * not a flicker. */
    const bool banner_up = !update_tag_.empty() && !update_dialog_->IsOpen();
    if (banner_up)
        chat = ::ftxui::dbox({std::move(chat), UpdateBannerElement()});
    /* Rows the banner already occupies at the top of the pane -- its own top margin plus the
     * chip. Zero when it is not up, so a lone toast keeps its usual place. */
    const int rows_below_banner = banner_up ? kChipTopMargin + kChipRows : 0;

    if (clipboard_toast_.Visible(toast_now))
    {
        chat = ::ftxui::dbox(
            {std::move(chat), ClipboardToastElement(clipboard_toast_.Fade(toast_now), rows_below_banner)});
        if (screen_)
            screen_->RequestAnimationFrame();
    }

    // The "Loading earlier history…" hint reuses the clipboard chip's look and corner
    // while the startup backfill is still filling the older history in.

    // The "Fetching the pasted block…" / "Pasted block is gone": same chip, same corner.
    if (paste_hint_.Visible(toast_now))
    {
        chat = ::ftxui::dbox({std::move(chat),
                              ToastChipElement(paste_hint_label_, paste_hint_.Fade(toast_now), rows_below_banner)});
        if (screen_)
            screen_->RequestAnimationFrame();
    }

    // History view: the input is not rendered at all (nor its two separators) --
    // the pane is just history + status row. The return hint is a badge in the
    // history pane's top-right corner (same dbox trick as the "Copied" chip).

    // The chat is the flex child, and the completion popup is pushed right after it -- i.e.
    // ABOVE the input's top rule. The popup therefore grows into the chat's bottom, and the
    // input block (rule / input / rule) keeps its exact place and height: the list never
    // looks like part of the input box.
    ::ftxui::Elements children;
    if (!history_view_)
    // The tab band occupies its own top row; like nvim there is no extra rule drawn beneath it.
    if (!history_view_)
        children.push_back(std::move(tab_bar));
    children.push_back(chat | ::ftxui::flex);
    if (!history_view_ && command_palette_.open() && !setup_dialog_->IsOpen())
        children.push_back(ui::CommandPaletteElement(command_palette_));
    children.push_back(InputSeparatorElement());
    if (!history_view_)
    {
        children.push_back(input_row);
        // The box's bottom rule wears the same colour, so the input reads as one framed block.
        children.push_back(::ftxui::separator() | ::ftxui::color(style::input_frame_color(style::palette())));
    }

    // History view: the input is off screen, so the return hint takes the bottom
    // row (the status row's slot); nothing is drawn where the input was.
    if (history_view_)
    {
        children.push_back(
            ::ftxui::hbox({::ftxui::text(" History · Esc to go back ") | ::ftxui::color(style::palette().accent)}));
        children.push_back(::ftxui::text(""));
        return ::ftxui::vbox(std::move(children));
    }

    if (working_)
    {
        // While the foreground group's active task is running the animated bar
        // replaces the footer line (so the bottom row keeps its height); as
        // soon as a snapshot reports it is no longer busy, the footer returns.
        // The view owns the timing (started on the busy transition); repaints
        // are paced by TickAnimations(), not requested here.
        children.push_back(working_indicator_->Render());
    }
    else
    {
        children.push_back(status_bar_->Render());
    }

    // A blank line under the status row so its text does not sit flush against
    // the terminal's bottom edge (which reads as cramped). Kept in both
    // branches, so swapping the footer for the working bar still never changes
    // the layout height.
    children.push_back(::ftxui::text(""));

    return ::ftxui::vbox(std::move(children));
}

::ftxui::Element TUIWindow::UpdateBannerElement()
{
    /* The clipboard chip's look, worn by a notice that does not go away: a translucent
     * surface over the top-left of the chat, so it reports without occupying a layout row.
     *
     * Overlaid rather than stacked on purpose -- a standing "an update is available" line
     * between the chat and the input used to cost one row of conversation for as long as the
     * release went uninstalled. The chip borrows the same corner treatment the transient
     * toasts use, but the opposite corner: they own the top-right and would overdraw a
     * permanent neighbour for the length of every copy and paste.
     *
     * The text keeps the banner's shape (name, version, what to type) because that part was
     * never the problem; only where it sits and how solid it is. */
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
    /* split_ is this window's single child. Detach it before replacing so the
     * old split (and its internal Container::Horizontal) is released and the
     * new one is the only child. main_area_/sidebar_ are held as members, so
     * detaching never destroys the widgets the split borrows. */
    DetachAllChildren();

    if (!sidebar_visible_)
    {
        // No split, no gutter: the chat pane owns the whole surface. main_area_
        // is a Renderer(child=container_), so events still reach the editor.
        split_ = main_area_;
    }
    else if (sidebar_on_left_)
    {
        split_ = ::ftxui::ResizableSplit({
            sidebar_->pane(),                   // main (left pane)
            main_area_,                         // back (right pane)
            ::ftxui::Direction::Left,           // direction
            &sidebar_width_,                    // main_size
            style::split_gutter,                // gutter + hairline, drag grab area
        });
    }
    else
    {
        split_ = ::ftxui::ResizableSplit({
            sidebar_->pane(),                   // main (right pane)
            main_area_,                         // back (left pane)
            ::ftxui::Direction::Right,          // direction
            &sidebar_width_,                    // main_size
            style::split_gutter,                // gutter + hairline, drag grab area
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
        return; // no `/sidebar` change since the last frame
    const bool visible = app_->SidebarVisible();
    const bool on_left = app_->SidebarOnLeft();
    applied_sidebar_rev_ = rev;
    if (visible == sidebar_visible_ && on_left == sidebar_on_left_)
        return; // revision moved (e.g. a same-value write) but layout is unchanged
    sidebar_visible_ = visible;
    sidebar_on_left_ = on_left;
    RebuildSplit();
    /* A rebuilt split brings a brand-new horizontal Container with selector=0.
     * In Direction::Left the sidebar is that container's child 0, so the freshly
     * built tree leaves the sidebar active and the input box (child 1) unfocused --
     * typing then goes nowhere until the user clicks the input. Put focus back on
     * the editor explicitly after every rebuild. TakeFocus walks the whole parent
     * chain, so it also sets the new split's internal selector correctly. */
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
        return; // nothing changed since the last frame
    std::string name;
    app_->ConfigTheme(&name);

    // A failed load leaves the built-in palette in place; remember the revision
    // anyway so we do not retry a broken file on every single frame.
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

    // prompt_ is a coloured Element built once in the constructor from the accent.
    // ftxui bakes the colour into the Element, so rebuild it here or the glyph keeps
    // the built-in hue after a theme switch.
    prompt_ = ::ftxui::text("❯ ") | ::ftxui::color(style::input_prompt_color(style::palette())) | ::ftxui::bold;

    if (screen_)
        screen_->RequestAnimationFrame();
}

::ftxui::Element TUIWindow::OnRender()
{
    SyncTheme();
    SyncSidebar();

    // The drag that just ended copies on this frame, not on the release itself:
    // FTXUI rebuilds its selection *while* a frame is drawn, so the text under
    // the cursor only settles once the frame the release belongs to has been
    // rendered.
    if (copy_pending_)
    {
        copy_pending_ = false;
        CopySelectionToClipboard();
    }

    // The old 500ms poll (a background task emits no message, so it was the only
    // way to catch its state changes) is gone: the scheduler now pushes every
    // task's state change, coalesced once per actor message.

    auto base = split_->Render() | ::ftxui::bgcolor(style::palette().window_bg);

    /* The modal overlay: see edc_modal.hpp. Two things had to be right for a borderless panel
     * to read as a rectangle, and neither is about the panel itself -- the ground behind it has
     * to be one colour (the chat alternates between the message surface and the gap between
     * messages, and `dim` darkens those by different amounts), and no fullwidth character may
     * sit in the cell just left of it (ftxui skips the cell after a wide character, so the
     * panel's first column was never emitted on those rows -- measured, not guessed).
     *
     * The update dialog is checked first: it appears while the app is in use, the wizard only on
     * first run, and if both were somehow open the newer question is the update. */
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
    // Focus-in (CSI I, DECSET 1004). Switching to another application and back
    // leaves the terminal's hardware caret hidden/out of place: ftxui writes
    // its position, shape and visibility ONLY while drawing a frame, and an
    // idle app draws nothing on its own. With focus reporting enabled the
    // terminal sends CSI I on return, which wakes the loop (ftxui requests a
    // frame for every parsed event); the repaint re-emits the caret sequences
    // and it is back on the input. We consume the report so it cannot be
    // mistaken for a key, re-take focus on the editor as a click there would,
    // and ask for the frame ourselves so the restore does not depend on that
    // ftxui detail. Checked before the modals, so the caret returns whichever
    // page is up (a dialog's own field focus is internal to the dialog).
    if (event == kFocusIn)
    {
        // Return focus to the editor exactly as a click there would
        // (EdcInput::HandleMouse calls TakeFocus). Harmless when the input is
        // already active -- and it also recovers from any focus drift while we
        // were away. This does not touch a modal's own internal field focus:
        // the dialogs render as overlays and are not children of this container.
        input_->TakeFocus();
        if (screen_)
            screen_->RequestAnimationFrame();
        return true;
    }

    // A drag is copied when it is let go, not while it is being made: mid-drag
    // the selection is still moving, and a click has to stay a click. This is an
    // observation only -- returning true here would make FTXUI cancel the
    // selection outright (see HandleSelection: a handled mouse event clears it),
    // so the event still has to travel on to the rest of the tree.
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
            // A drag of the scroll indicator isn't a text selection: FTXUI still
            // paints a selection across the indicator glyphs, but copying those
            // is noise. The release event reaches this observation block BEFORE
            // split_->OnEvent clears the widget's dragging flag, so it is still
            // set here. (No copy is lost for a real selection: that widget is
            // never indicator-dragging.)
            const auto &active_chat = history_view_ ? history_widget_ : chat_widget_;
            const bool indicator_drag =
                active_chat && active_chat->IsIndicatorDragging();
            if (!indicator_drag)
            {
                copy_pending_ = true;
                if (screen_)
                    screen_->RequestAnimationFrame();
            }
            // The release must still travel on: it is split_->OnEvent that clears
            // the widget's dragging flag. Skipping the copy here only drops the
            // spurious clipboard write, never the event itself.
        }
    }

    // The update dialog, like the setup wizard, is a modal: while it is open it owns every
    // event. It comes first because it can appear while the wizard's state is irrelevant, and
    // because Esc on it must abandon the upgrade rather than fall through to the input box.
    if (project_config_dialog_ && project_config_dialog_->IsOpen())
        return project_config_dialog_->OnEvent(event);

    if (update_dialog_ && update_dialog_->IsOpen())
        return update_dialog_->OnEvent(event);

    // The /connect setup wizard is a modal: while open it owns every event (Esc exits,
    // Enter advances, arrows move, the rest goes to its current field).
    if (setup_dialog_ && setup_dialog_->IsOpen())
        return setup_dialog_->OnEvent(event);

    // Any other key means the user moved on, so the "press Ctrl+C again" hint goes away.
    if (!interrupt_hint_.empty() &&
        (event.is_character() || event == ::ftxui::Event::Return || event == ::ftxui::Event::Backspace ||
         event == ::ftxui::Event::Delete || event == ::ftxui::Event::Escape))
    {
        ClearInterruptHint();
        if (screen_)
            screen_->RequestAnimationFrame();
    }

    // Bracketed paste markers (ESC[200~ / ESC[201~) toggle the paste mode and are
    // consumed whatever the mode was. FTXUI delivers each marker as a single
    // Event::Special.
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
        // The paste just changed the text without going through the key path, so refresh
        // the completion popup once here (during the paste it stays as it was).
        RecomputeCommandPalette();
        return true;
    }

    // Explicit input modes replace the old implicit if-ordering (see inputMode()).
    switch (inputMode())
    {
    case InputMode::Paste:
        return HandlePasteEvent(event);
    case InputMode::History:
        // Read-only: Esc returns to the live stream; characters and Return are
        // swallowed (the box is off screen). Mouse/wheel still fall through so the
        // history can be scrolled.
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
    // Everything inside a paste is text, and it is collected rather than typed: the
    // whole paste is inserted once, at ESC[201~ (see CommitPasteBuffer). Nothing here
    // submits.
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
    /* A control byte is text inside a paste. The parser reports TAB -- and the rest of the
     * C0 range -- as Event::Special, and ignoring those welded the words on both sides of
     * every tab together: a pasted `git ls-files --eol patches/x.patch` line came out as
     * `--eolpatches/x.patch`, unrecoverable once sent. Escape sequences (arrows, mouse
     * reports, the paste terminator) are not text and stay ignored. */
    const std::string &paste_input = event.input();
    if (paste_input.size() == 1 && paste_input[0] != '\x1b' &&
        static_cast<unsigned char>(paste_input[0]) < 0x20)
    {
        paste_buffer_ += paste_input[0];
        return true;
    }
    return false; // mouse / wheel keep their normal meaning
}

/* The paste just ended: insert it as one thing.
 *
 * Small pastes are typed in as-is, so a paste that would be one line stays one line. A
 * large one (>= kPasteFoldLines lines, or > kPasteFoldChars bytes) becomes ONE block:
 * the draft holds a placeholder (`[Pasted #1 · 42 lines]`) and the bytes go to the
 * payload. Folding is a display decision only -- ExpandedDraft() is what the badge, the
 * bubble and the message use, so the line still says exactly what it would have said if
 * it had been typed (edc_text_passes.h has the why). */
void TUIWindow::CommitPasteBuffer()
{
    std::string text = std::move(paste_buffer_);
    paste_buffer_.clear();
    if (text.empty())
        return;

    // Terminals disagree on line endings inside a bracketed paste (Windows ConPTY sends
    // bare CR); normalise once, here, so nothing downstream has to care.
    std::string normalised;
    normalised.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i)
    {
        if (text[i] == '\r')
        {
            if (i + 1 < text.size() && text[i + 1] == '\n')
                continue; // CRLF -> the LF is kept by the next iteration
            normalised += '\n';
            continue;
        }
        normalised += text[i];
    }

    // Trim, the way the submit path trims: a pasted file usually carries a trailing
    // newline that the user did not mean to send.
    const auto first = normalised.find_first_not_of(" \t\n");
    if (first == std::string::npos)
        return; // whitespace only: nothing to insert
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
        return true; // swallowed: the input box is off screen
    return false;    // mouse / wheel / Alt+Enter -> normal handling
}

bool TUIWindow::HandleNormalEvent(::ftxui::Event event)
{
    // Alt+Enter inserts a newline via a synthetic character event, which reuses the
    // Input's cursor/UTF-8 handling without firing on_enter. Terminals encode the
    // chord differently (ESC+CR/LF, kitty CSI-u, xterm modifyOtherKeys); IsAltEnter
    // recognises them all.
    if (IsAltEnter(event))
    {
        input_->OnEvent(::ftxui::Event::Character("\n"));
        return true;
    }

    // The completion popup owns Up/Down/Tab/Esc while it is open, so ↑/↓ walk the rows
    // instead of the caret and history. Enter stays a submit -- with ONE exception: once
    // the user has walked the list (Up/Down pressed on it), the bar is what they are
    // pointing at, so Enter picks that row instead of sending. Typing again clears the
    // walk, so plain `/help⏎` still submits exactly as before.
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
        /* Enter picks instead of sending -- and "picks" means the highlighted ROW, whole.
         *
         * In the `@` popup there is no "send the half-typed path" reading at all: the line
         * under the caret is a reference that is not finished yet, so Enter always takes the
         * highlighted row (Esc closes the popup first if what you want is to send the text
         * as typed). For `/` commands Enter stays "send" until Up/Down says otherwise -- a
         * whole command line can be typed without ever looking at the list. */
        const bool mention = command_palette_.mode() == model::CommandPalette::Mode::Mention;
        if (event == ::ftxui::Event::Return && (mention || command_palette_.navigated()))
        {
            if (!AcceptCompletion(/*take_selected=*/true))
                Submit();
            return true;
        }
        if (event == ::ftxui::Event::Escape)
        {
            command_palette_.Close();
            // Esc = "keep the text as typed, drop the completion": the mention is no longer
            // being completed, so it becomes a whole token again. Close() does not recompute,
            // so clear the range here or the next Backspace would still walk it glyph by glyph.
            input_->ClearCompletingMention();
            return true;
        }
    }

    // v24: configurable keymap for input-class and window-level keys. Printable characters never
    // reach this code (Normalize returns ""), and the completion popup above owns its keys.
    // Two cases:
    //   * window-level actions (session/help) are executed here;
    //   * input-class actions are honoured by REWRITING a re-bound key to its default event and
    //     then letting the existing logic below handle it. When the binding is still the default,
    //     the rewrite is a no-op, so every mention/history/popup edge case behaves exactly as
    //     before -- only a user rebind changes which physical key reaches a given action.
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
                // Not a window-level action: translate a re-bound input key back to the event
                // the built-in logic expects.
                const std::string def = keymap_.DefaultChordFor(action);
                if (!def.empty() && def != chord)
                {
                    const ::ftxui::Event canonical = edc::keymap::FromChord(def);
                    if (canonical != ::ftxui::Event())
                        event = canonical;
                }
            }
            else if (keymap_.IsStaleDefault(scope, chord))
                // This key used to be an input action's default but that action moved away; the
                // old hard-coded branch below must not fire it any more.
                return true;
        }
    }

    // Esc stops the foreground group's running task. The completion popup owns Esc while
    // it is open (above), and the history view's Esc is handled before this handler is
    // reached; so here it means "stop what is running". When nothing is running there is
    // no task to stop, so it falls through.
    if (event == ::ftxui::Event::Escape)
    {
        if (working_)
        {
            StopForegroundTask();
            return true;
        }
        return false;
    }

    // Plain Enter submits. Intercepting it here means it never reaches the Input,
    // so multiline stays purely for Alt+Enter and typed text.
    if (event == ::ftxui::Event::Return)
    {
        Submit();
        return true;
    }
    const bool handled = split_->OnEvent(event);
    // Any text edit -- or a caret move, which decides which `@` is being typed -- changes
    // the popup's query.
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
        // Replace "@src" with the selected "@src/main.c " -- or, for a directory,
        // with "@src/" and stay open so the next level can be picked.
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
        // A file was accepted: remember the exact `@path` (without the trailing space accept
        // leaves) so it stays one editing unit even after that space is deleted and the path
        // falls back to the end of the text. Completion is done, so drop the in-progress range.
        input_->MarkMentionAccepted(trigger, trigger + static_cast<int>(insert.size()) - 1);
        command_palette_.Close();
        input_->ClearCompletingMention();
        return true;
    }

    // Complete the selected row. When that leaves nothing more to complete, this same
    // press is the "that's it": fold the list now instead of demanding one more press to
    // say so (the extra press carried no new information).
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
    // A recall is a browse, not typing. If the popup opened on a recalled `/command` it
    // would grab the very Up/Down keys that walk the history -- after landing on e.g.
    // `/task new` the next ArrowUp would move the list instead of recalling the entry
    // above, so the history dead-ends there. Keep it folded for as long as the browse
    // lasts: the first edit (or ArrowDown past the newest entry) ends it inside EdcInput,
    // and every such event lands here again, so the popup returns with the typing.
    if (input_->IsBrowsingHistory())
    {
        command_palette_.Close();
        input_->ClearCompletingMention();
        return;
    }

    // Load the command table once (static data; the facade projects it from the shell).
    if (!palette_loaded_ && app_)
    {
        command_palette_.SetSource(app_->CommandFamilies(), app_->Commands());
        palette_loaded_ = true;
    }
    // The shell line's option vocabulary follows the switch (the facade returns none while
    // it is off), so a stale one can never offer syntax that is not in force.
    if (app_)
        command_palette_.SetShellOptionSource(app_->ShellOptions());
    // `@`: the caret is inside a file reference. The kernel owns the tree, so ask it for
    // the candidates that match what has been typed -- the popup only shows them.
    const int cursor = input_->CursorPosition();
    const model::CommandPalette::MentionHit mention = model::CommandPalette::ParseMention(input_text_, cursor);
    if (app_ && mention.active)
    {
        // A reference just accepted from the popup stays finished even after its trailing
        // space is deleted and it falls back to the end of the text -- ParseMention reports it
        // "active" there, but reopening the popup would be wrong (the user is deleting, not
        // typing). The record is keyed by exact text, so genuine re-typing still reopens it.
        if (input_->IsAcceptedMention(mention.begin, cursor))
        {
            command_palette_.Close();
            input_->UpdateCompletionRange(mention.begin, cursor); // keeps it a whole atom
            return;
        }
        command_palette_.SetFileSource(app_->FileCandidates(session_model_->workdir(), mention.query));
        command_palette_.Update(input_text_, cursor);
        // Arm per-glyph editing ONLY while the reference is still being TYPED. ParseMention
        // reports "active" on a FINISHED reference's right edge too (caret just before its
        // separating space) -- exactly where the user wants to delete / step over the whole
        // thing. UpdateCompletionRange makes that distinction from the token state.
        input_->UpdateCompletionRange(mention.begin, cursor);
        return;
    }
    // Not an `@` reference under the caret: any completing range from a previous frame is
    // stale (the caret moved off it, or it was replaced), so editing goes back to whole-token.
    input_->ClearCompletingMention();

    // A command whose first argument names a resource (`/prompt <name>`, `/skill <name>`)
    // gets that vocabulary while it is in play, so a file added on disk is offered without a
    // restart. The DISPLAYED session's bound directory goes with it -- the project roots are
    // found by walking up from there (and the frontend already holds it, so no store read on
    // this thread). Any other input clears the vocabulary so a stale one cannot linger.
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
    // app_ (a member) frees the edc_app: "destroy = persist" lives inside
    // AppFacade's destructor, which runs right after this body.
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

    // The write is invisible, so acknowledge it on screen.
    clipboard_toast_.Raise(std::chrono::steady_clock::now());
    screen_->RequestAnimationFrame();
}

/* One message from the history payload -> one bubble. kind/header map the same as
 * the live stream (user | tool | reply | sys); the render field decides Markdown. */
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
            header = role; // reasoning/other: draw as a sys row, naming it
        }

        std::string text = body ? body : "";
        if (kind == "user")
        {
            /* The message holds the expanded text; the history view shows the line the
             * user typed, so the bytes go back to their placeholders. */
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
            /* Empty assistant message (only tool calls): draw "called what". */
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
    /* m376: history is a separate read-only view. The live chat model was never
     * touched while it was up (live messages kept arriving in chat_widget_), so
     * leaving the view is just a swap back -- no snapshot restore and no DB
     * replay. Drop the history view's own bubbles so the next entry starts clean. */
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
            /* Every member's transcript is on screen now, so every member has been read. */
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
        /* The whole transcript -- the task's output included -- is on screen now. This is
         * the structural place to say so: it holds for ANY way the view was opened (and the
         * payload is parsed here anyway, so there is no line to re-parse). */
        task_widget_->model()->MarkRead(sid);
    }
    cJSON_Delete(root);

    /* m376: fill the SEPARATE history view. The live chat_widget_/chat_model_
     * keep receiving live output while this view is up, so Esc is just a swap
     * back and nothing the reader was looking at is lost. Re-entering history
     * always starts from a clean history view (no stale snapshot to restore). */
    history_widget_->Clear();
    for (const auto &bubble : bubbles)
        history_widget_->AddMessage(bubble);
    history_view_ = true;
    screen_ ? screen_->RequestAnimationFrame() : void();
}

// IUiDispatcher + IChannelHost implementation.
//
// Events are handled by control::ChannelDispatcher; this window only does two
// things: marshal tasks onto the UI thread (IUiDispatcher), and perform the
// dispatcher's out-of-model view actions (IChannelHost) -- chat bubble pages,
// sidebar refresh, animation, repaint, tree pull. Everything runs on the UI
// thread: production marshals through Post(); with no screen Post() runs the
// task synchronously.

void TUIWindow::Post(std::function<void()> task)
{
    if (screen_)
        screen_->Post(std::move(task));
    else
        task(); // no screen (construction / harness): run synchronously
}

/* `/task output|status|fg <id>`, `/task|group history <id>`: the user asked about that task,
 * so it has been read. Parsed from what was typed -- the frontend owns the input box, and the
 * reply text is not something to re-parse.
 *
 * The command list is for the replies that arrive as PLAIN TEXT: `/task output` prints the
 * output, and `--json` prints the raw history payload. The normal history view does not need
 * an entry here -- it marks itself read where the transcript is rendered (RenderTaskHistory),
 * which also covers the group's members. */
void TUIWindow::MarkReadFromInput(const std::string &line)
{
    static const char *const kCommands[] = {"/task output ", "/task status ", "/task fg ",
                                            "/task history ", "/group history "};
    for (const char *cmd : kCommands)
    {
        const size_t len = std::strlen(cmd);
        if (line.compare(0, len, cmd) != 0)
            continue;
        /* Every non-option word, not just the first: `/task history --json 42` puts the
         * option before the id (`--json` may stand anywhere among the words), and an id
         * that is not in the tree makes MarkRead a no-op -- so marking each candidate is
         * both simpler and correct regardless of order. */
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
    // Structured history payload: split into bubbles appended to the chat pane.
    RenderTaskHistory(payload);
}

void TUIWindow::LoadSessionTranscript(const std::string &session_id)
{
    LoadChatTranscript(session_id.c_str());
}

void TUIWindow::SetTaskTree(const TaskSnapshot &snap)
{
    task_widget_->SetSnapshot(&snap);

    /* A task that ended between the last two snapshots, while the user was not looking
     * at it: say so once, in the chat pane. Like every on-screen bubble it is now
     * persisted through the channel actor, so it survives a restart as part of the
     * chat_bubbles log. */
    /* "Seen" wins over "finished": a task whose output was on screen since the last
     * snapshot is read -- no marker, and nothing announced. */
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

    /* The startup "N tasks were interrupted" hint is no longer generated here: the
     * scheduler writes it into chat_bubbles at shutdown, and LoadFromPage reads it back
     * on the next start. Generating it here too would duplicate it after a restart. */
    // The footer's context gauge: the foreground group's current context, the same
    // number the sidebar shows for that group.
    long long ctx = 0;
    bool estimated = false;
    for (const TaskGroup &g : snap.groups)
    {
        if (!g.fg)
            continue;
        ctx = g.ctx_tokens;
        estimated = g.ctx_estimated;
        break;
    }
    status_bar_->SetContextUsage(ctx, estimated);
}

void TUIWindow::SyncWorking(const TaskSnapshot &snap)
{
    // The snapshot is the single source of truth for the status animation.
    SyncWorkingFromSnapshot(&snap);
}

void TUIWindow::SetTodos(const TaskSnapshot &snap)
{
    // The todo section shows the foreground group's active task's own todos (part
    // of the task state): the task id names whose list it is, and the task's state
    // decides the failure colour — read from the very same snapshot so the two
    // cannot disagree.
    const ActiveTaskTodos todos = ActiveTaskTodosOf(&snap);
    todo_widget_->SetItems(todos.items, todos.task_id);
    todo_widget_->SetOwnerState(ForegroundActiveTaskState(&snap));
}

bool TUIWindow::PresentChat(const port::ChatMessageEvent &event, const std::string &kind_str)
{
    // A background session's output must not appear in the tab that is currently
    // displayed — but it is still part of *that* session's screen history, so it
    // goes into that session's own transcript and shows up when the user switches
    // back. The current tab (and its sidebar) is left untouched.
    /* The channel actor persists every bubble exactly once in chat_bubbles,
     * including background-session output; the UI only decides what to show. */
    if (!event.session_id.empty() && event.session_id != session_model_->displayed_id())
        return false;

    if (std::shared_ptr<Message> widget =
            MakeChatWidget(kind_str, event.header, event.content, event.task_id, event.render_pref, event.ts,
                           event.highlight_lang))
        chat_widget_->AddMessage(widget);

    /* Its output is on screen, so this task has been read -- whatever the scheduler's
     * active pointer says by the time the next snapshot arrives (that pointer moves on
     * to the next task in the same batch, which used to make a `!cmd` look unread). */
    if (!event.task_id.empty())
    {
        presented_tasks_.insert(event.task_id);
        task_widget_->model()->MarkRead(event.task_id);
    }

    // No explicit ScrollToBottom() here: if the reader is already at the tail the
    // view follows it automatically; if they scrolled up to read history, arriving
    // messages must not yank them back down. The caller (the dispatcher) then
    // refreshes the sidebar and asks for a frame.
    return true;
}
} // namespace edc
