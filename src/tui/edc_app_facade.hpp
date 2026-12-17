#pragma once

// Port layer: the application boundary (IAppFacade) + the strongly-typed channel
// event sink (IChannelSink).
//
// Before: TUIWindow included edc_api.h directly, classified messages by reading
// edc_app_message_* in a static callback `on_channel_adapter_send`, and then
// dispatched inside a `screen_->Post` closure -- the C boundary, message-type
// strings and thread marshalling all welded into one god class.
//
// Now split into two roles:
//   * IAppFacade / AppFacade -- the only C boundary. It owns the edc_app lifetime,
//     reads edc_app_message_* and translates channel messages into the strongly
//     typed events below, marshals them onto the UI thread through IUiDispatcher,
//     and hands them to IChannelSink. Views never see edc_app_* again.
//   * IChannelSink -- the downstream of strongly typed events (implemented by
//     TUIWindow today; later by ChannelDispatcher + models, see P3).
//
// IUiDispatcher is the "post to the UI thread" port: production posts to the ftxui
// screen, with no screen it runs inline -- which is what lets tests feed messages
// synchronously.

#include "edc_api.h" /* struct edc_channel_message + message_* read-only views + EDC_APP_RENDER_* */
#include "edc_command_palette.hpp" /* model::CommandFact (the completion popup's rows) */

#include <cstddef>
#include <ctime>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace edc::port
{

// UI-thread dispatch port.
class IUiDispatcher
{
  public:
    virtual ~IUiDispatcher() = default;
    // Post |task| to the UI thread; with no screen, run synchronously (test path).
    virtual void Post(std::function<void()> task) = 0;
    // Request one repaint.
    virtual void RequestFrame() = 0;
};

// The kind of a channel message (the old `enum class Kind`). None is absent:
// unrecognized messages are dropped in the adapter and never reach the sink.
enum class ChatKind
{
    User,
    Tool,
    Thought,
    Reply,
    System,
};

// A strongly typed snapshot of one chat message: the adapter copies all fields
// while the C message is alive.
struct ChatMessageEvent
{
    ChatKind kind = ChatKind::System;
    std::string content;
    std::string header;
    std::string task_id;
    std::string session_id;
    int render_pref = 0; /* EDC_APP_RENDER_PLAIN / _MARKDOWN */
    std::string highlight_lang; /* language tag for tool/code output; '' when none */
    bool from_active_task = false;
    bool interface_feedback = false;
    time_t ts = 0;
};

// Strongly typed channel sink. The adapter calls these on the UI thread.
class IChannelSink
{
  public:
    virtual ~IChannelSink() = default;
    virtual void OnChatMessage(const ChatMessageEvent &event) = 0;
    // Task-tree snapshot (raw JSON: parsing + claiming belong to the frontend).
    virtual void OnTaskSnapshot(const std::string &json) = 0;
    // "session X's tree changed, reason" control event (no tree).
    virtual void OnTreeChanged(const std::string &session_id, const std::string &reason) = 0;
    // Structured payload for `/task history` / `/group history`.
    virtual void OnTaskHistory(const std::string &payload) = 0;
    // The folded-paste payload of the user message named by |mid| ("" = gone for good).
    virtual void OnMessagePayload(const std::string &mid, const std::string &payload_json) = 0;

    /* One page of the durable chat log, read on the scheduler actor thread.
     * Default no-op so test fakes that do not care about paging stay concrete
     * (adding a pure virtual here would break every FakeFacade). */
    virtual void OnChatBubblePage(const std::string &session_id, const std::string &payload_json)
    {
        (void)session_id;
        (void)payload_json;
    }
    /* The open-session tab list as a JSON array ({session_id,name,is_active}), read on the
     * scheduler thread. Default no-op so test sinks that do not drive tabs stay concrete. */
    virtual void OnSessionTabs(const std::string &payload_json)
    {
        (void)payload_json;
    }
};

// The config submitted by the first-run setup page (the wizard): the LLM settings plus
// the chosen model's context window.
struct SetupConfig
{
    std::string api_url;
    std::string model;
    /* The key the user just typed. Deliberately NOT seeded with the stored one: the wizard
     * never needs to know it, and putting it in a field renders it on screen. Empty means
     * "leave the stored key alone" -- both writers skip an empty key (see
     * edc_config_update_llm / edc_app_set_llm_config). */
    std::string api_key;
    /* Whether a key is already stored, so the wizard can say how an empty field is read
     * without ever learning the key itself. */
    bool has_stored_key = false;
    int context_window = 0; /* the catalog limit; 0 = leave the configured window alone */
};

// Facts about one catalog model (the setup page / model picker read these).
struct ModelFacts
{
    std::string name;
    int context = 0;
    int output = 0;
    bool chat = false;
};

// Projection of the app operations the frontend needs. Views/controllers depend on
// this, not on the edc_app_* C API.
class IAppFacade
{
  public:
    virtual ~IAppFacade() = default;

    // False when the app failed to start (bad config / key / no tty).
    virtual bool Ready() const = 0;

    // ── config reads ─────────────────────────────────────────────
    virtual bool ConfigModel(std::string *out) const = 0;
    virtual bool ConfigApiUrl(std::string *out) const = 0;
    /* The stored API key. NOT for showing anywhere: the setup wizard only asks whether a key
     * exists (HasApiKey) so that it can leave the field empty and say so. */
    virtual bool ConfigApiKey(std::string *out) const = 0;
    // The active colorscheme name ("" for the built-in palette). Read per frame so
    // `/theme use` hot-applies. Default empty so test fakes stay concrete.
    virtual bool ConfigTheme(std::string *out) const
    {
        if (out)
            out->clear();
        return false;
    }
    // The app home directory (colors/ lives here). Default empty for test fakes.
    virtual bool ConfigHome(std::string *out) const
    {
        if (out)
            out->clear();
        return false;
    }
    // Monotonic theme revision; default -1 so fakes never trigger a theme load.
    virtual int ConfigThemeRev() const
    {
        return -1;
    }
    // Task sidebar layout. Read per frame so `/sidebar` hot-applies. Defaults match
    // config.json: visible on the right; rev default -1 so fakes never re-layout.
    virtual bool SidebarVisible() const
    {
        return true;
    }
    virtual bool SidebarOnLeft() const
    {
        return false;
    }
    virtual int SidebarRev() const
    {
        return -1;
    }
    // Whether a usable API key is stored (false when there is none / the app is not ready).
    virtual bool HasApiKey() const = 0;
    virtual bool SandboxEnabled() const = 0;
    // Whether the shell-like input syntax is on (see /shell). Read per frame so the input
    // line can say how the current line will be read -- /shell flips it while the TUI runs.
    // (Deliberately not a footer field: the switch is not worth a permanent cell.)
    virtual bool ShellSyntax() const = 0;
    // How the command layer would read |text| right now: the input line's mode tag
    // reads this per frame, so the tag and Enter can never disagree.
    virtual edc_input_mode InputMode(const std::string &text) const = 0;
    // The configured model's context window in tokens (0 = unknown). The status bar
    // reads it to show "ctx used/window".
    virtual int ContextWindow() const = 0;

    // ── first-run wizard + model catalog ─────────────────────────
    // False until the user finished/skipped the setup page (config.json "onboarded").
    virtual bool Onboarded() const = 0;
    // Persist the setup (LLM settings + the chosen model's context window) and mark the
    // wizard done. False leaves the running app untouched.
    virtual bool SetSetup(const SetupConfig &config) = 0;
    // "Skip": mark the wizard done without touching the LLM settings.
    virtual bool MarkOnboarded() = 0;
    // Test an endpoint (the setup page's Test button). BLOCKING (a few seconds); the
    // caller should run it off the UI thread. Returns a short human message.
    virtual std::string TestEndpoint(const std::string &api_url, const std::string &api_key) const = 0;
    // Catalog reads (the embedded models.dev catalog). Sizes are counts; the strings are
    // empty when unknown.
    virtual size_t Providers(std::vector<std::string> *ids) const = 0;
    virtual std::string ProviderName(const std::string &provider_id) const = 0;
    virtual std::string ProviderApi(const std::string &provider_id) const = 0;
    virtual std::string ProviderEnvName(const std::string &provider_id, size_t index) const = 0;
    virtual size_t Models(const std::string &provider_id, std::vector<std::string> *ids) const = 0;
    virtual bool ModelInfo(const std::string &model_id, ModelFacts *out) const = 0;

    // ── command surface (the input's completion popup) ───────────
    // Static data from the shell's command table: every row, and the families (first
    // tokens) a bare "/" lists.
    virtual std::vector<model::CommandFact> Commands() const = 0;
    virtual std::vector<model::CommandFact> CommandFamilies() const = 0;
    // The option vocabulary of a shell line (what may follow its quoted description):
    // completion rows for the palette, empty when the shell switch is off.
    virtual std::vector<model::CommandFact> ShellOptions() const = 0;
    // The prompt templates, as palette rows ("/prompt <name>", brief = its description):
    // the vocabulary of the `/prompt <name>` argument.
    virtual std::vector<model::CommandFact> PromptNames(const std::string &workdir) const = 0;
    virtual std::vector<model::CommandFact> SkillNames(const std::string &workdir) const = 0;
    // `@` completion: the files under |workdir| matching |query| (the kernel walks and
    // filters; a directory's row ends with '/'). Empty when it cannot be listed.
    virtual std::vector<model::CommandFact> FileCandidates(const std::string &workdir,
                                                           const std::string &query) const = 0;
    // Whether an `@path` names something the mention pass would read (the sandbox's own
    // resolution, plus existence). The input line marks a reference only when this is true.
    virtual bool MentionExists(const std::string &workdir, const std::string &path) const = 0;
    // The tree may have changed (a message was submitted): walk again next time.
    virtual void ResetFileCandidates() const = 0;

    // ── a few things the frontend does ───────────────────────────
    // |payload_json| = folded paste blocks (placeholder -> real bytes); the app expands
    // them through the text-layer passes before classifying the line. "" = none.
    virtual void SendUserMessage(const std::string &session_id, const std::string &content,
                                 const std::string &payload_json, const std::string &mid) = 0;
    /* Publish a self-authored bubble ("user" echo / "sys" interface feedback) through
     * the channel actor, which persists it to chat_bubbles before showing it. Default
     * no-op so test facades that do not drive storage stay abstract-free. */
    virtual void PublishBubble(const std::string &session_id, const std::string &kind, const std::string &content)
    {
        (void)session_id;
        (void)kind;
        (void)content;
    }
    virtual void RequestTaskSnapshot(const std::string &session_id) = 0;
    // Ask the scheduler thread for that payload (the store is not ours to read).
    virtual void RequestMessagePayload(const std::string &mid) = 0;

    /* Ask the scheduler actor for a page of durable chat bubbles. Default no-op
     * for the same reason as OnChatBubblePage above. */
    virtual void RequestChatBubblePage(const std::string &session_id, int64_t before_seq, int limit)
    {
        (void)session_id;
        (void)before_seq;
        (void)limit;
    }
    /* Ask the scheduler actor for the open-session tab list; answered as OnSessionTabs. */
    virtual void RequestSessionTabs()
    {
    }

    // ── paths / files the frontend owns ──────────────────────────
    virtual bool HistoryPath(std::string *out) const = 0;
    virtual bool WriteFile(const std::string &path, const char *data, size_t len, bool append,
                           bool under_workspace) = 0;
    virtual bool EnsureParentDir(const std::string &path) = 0;

    // Adapter entry: the C callback registered by production lands here. Public for
    // tests -- they can feed a real `struct edc_channel_message`; with no
    // SetScreen() the event runs synchronously, so the assertion follows at once.
    virtual void HandleChannelMessage(struct edc_channel_message *message) = 0;

    /* ── the release check and the upgrade ──────────────────────────────────
     *
     * The UI owns the dialog; the app owns the check and the installer process. These are the
     * four things the two need to say to each other. Every one of them is a no-op on an app
     * that failed to start, so the dialog can be built unconditionally. */

    /* Register where "a newer release was found" is delivered. Called on the actor-loop
     * thread, so the implementation must marshal onto the UI thread before touching state
     * (the facade's trampoline pops through the dispatcher and requests a frame). */
    virtual void SetUpdateObserver(std::function<void(std::string tag)> observer) = 0;

    /* Register where "a session was created in a workdir with project config" is delivered.
     * Called on the actor-loop thread; the implementation marshals to the UI thread. Default
     * no-op so FakeFacade implementations stay concrete. */
    virtual void SetProjectConfigPromptObserver(
        std::function<void(int64_t session_id, std::string workdir, std::string findings)> observer)
    {
        (void)observer;
    }

    /* The user decided which project MCP servers to load for the just-created session.
     * |keys| is a comma-separated "tool/name" list (empty = load none). Default no-op. */
    virtual void ApplyProjectMcpDecision(int64_t session_id, const std::string &workdir, const std::string &keys)
    {
        (void)session_id;
        (void)workdir;
        (void)keys;
    }

    /* Deterministic harness seam: fire the update-found trampoline right now.
     * Default no-op so FakeFacade implementations stay concrete; only AppFacade
     * (which owns the real trampoline) implements it. */
    virtual void EmitUpdateFoundForTest(const std::string &tag)
    {
        (void)tag;
    }

    /* Deterministic harness seam: apply a sidebar layout change through the real
     * config setter (same write the `/sidebar` command makes), so a test can drive
     * the rev -> SyncSidebar -> RebuildSplit hot-apply path without a scheduler
     * session. Default no-op so FakeFacade implementations stay concrete. */
    virtual void SetSidebarForTest(bool visible, bool on_left)
    {
        (void)visible;
        (void)on_left;
    }

    /* Whether this copy can replace itself: the installer put it there and the platform has
     * one. False means the dialog shows the manual command instead of a button that would
     * fail. */
    virtual bool UpdateCanSelfUpgrade() const = 0;

    /* Start the upgrade. |on_done| runs on the UI thread with the outcome. False means
     * nothing started (already running, not upgradable). */
    virtual bool UpdateStart(const std::string &tag, std::function<void(bool ok, std::string detail)> on_done) = 0;

    /* Abandon an upgrade in flight. */
    virtual void UpdateCancel() = 0;

    /* The command a user would type to upgrade by hand. */
    virtual std::string UpdateManualHint() const = 0;
};

// Production edc_app_* implementation: owns the app lifetime and translates C
// callbacks into strongly typed events marshalled via IUiDispatcher.
class AppFacade : public IAppFacade
{
  public:
    // |dispatcher| / |sink| are not owned and must outlive this object (both point
    // at TUIWindow today). The *_override args mirror edc_app_new's tri-state.
    AppFacade(int sandbox_override, int memo_extract_override, int mcp_override,
              IUiDispatcher *dispatcher, IChannelSink *sink);
    ~AppFacade() override;

    AppFacade(const AppFacade &) = delete;
    AppFacade &operator=(const AppFacade &) = delete;

    bool Ready() const override;

    bool ConfigModel(std::string *out) const override;
    bool ConfigApiUrl(std::string *out) const override;
    bool ConfigApiKey(std::string *out) const override;
    bool ConfigTheme(std::string *out) const override;
    bool ConfigHome(std::string *out) const override;
    int ConfigThemeRev() const override;
    bool SidebarVisible() const override;
    bool SidebarOnLeft() const override;
    int SidebarRev() const override;
    bool HasApiKey() const override;
    bool SandboxEnabled() const override;
    bool ShellSyntax() const override;
    edc_input_mode InputMode(const std::string &text) const override;
    int ContextWindow() const override;

    bool Onboarded() const override;
    bool SetSetup(const SetupConfig &config) override;
    bool MarkOnboarded() override;
    std::string TestEndpoint(const std::string &api_url, const std::string &api_key) const override;
    size_t Providers(std::vector<std::string> *ids) const override;
    std::string ProviderName(const std::string &provider_id) const override;
    std::string ProviderApi(const std::string &provider_id) const override;
    std::string ProviderEnvName(const std::string &provider_id, size_t index) const override;
    size_t Models(const std::string &provider_id, std::vector<std::string> *ids) const override;
    bool ModelInfo(const std::string &model_id, ModelFacts *out) const override;

    std::vector<model::CommandFact> Commands() const override;
    std::vector<model::CommandFact> CommandFamilies() const override;
    std::vector<model::CommandFact> ShellOptions() const override;
    std::vector<model::CommandFact> PromptNames(const std::string &workdir) const override;
    std::vector<model::CommandFact> SkillNames(const std::string &workdir) const override;
    std::vector<model::CommandFact> FileCandidates(const std::string &workdir,
                                                   const std::string &query) const override;
    bool MentionExists(const std::string &workdir, const std::string &path) const override;
    void ResetFileCandidates() const override;

    void SendUserMessage(const std::string &session_id, const std::string &content,
                         const std::string &payload_json, const std::string &mid) override;
    void PublishBubble(const std::string &session_id, const std::string &kind, const std::string &content) override;
    void RequestTaskSnapshot(const std::string &session_id) override;
    void RequestMessagePayload(const std::string &mid) override;
    void RequestChatBubblePage(const std::string &session_id, int64_t before_seq, int limit) override;
    void RequestSessionTabs() override;

    bool HistoryPath(std::string *out) const override;
    bool WriteFile(const std::string &path, const char *data, size_t len, bool append, bool under_workspace) override;
    bool EnsureParentDir(const std::string &path) override;

    void HandleChannelMessage(struct edc_channel_message *message) override;

    void SetUpdateObserver(std::function<void(std::string tag)> observer) override;
    void SetProjectConfigPromptObserver(
        std::function<void(int64_t, std::string, std::string)> observer) override;
    void ApplyProjectMcpDecision(int64_t session_id, const std::string &workdir, const std::string &keys) override;
    /* Deterministic harness seam: run the update-found trampoline with |tag|
     * right now, on this thread. No worker, no network, no timing. */
    void EmitUpdateFoundForTest(const std::string &tag) override;
    void SetSidebarForTest(bool visible, bool on_left) override;
    bool UpdateCanSelfUpgrade() const override;
    bool UpdateStart(const std::string &tag, std::function<void(bool ok, std::string detail)> on_done) override;
    void UpdateCancel() override;
    std::string UpdateManualHint() const override;

  private:
    // C callback trampoline: instance is this AppFacade.
    static void ChannelTrampoline(void *instance, struct edc_channel_message *message);
    // The update observer trampoline: the app calls it on the actor-loop thread, so it
    // marshals onto the UI thread before running |update_observer_|.
    static void UpdateFoundTrampoline(const char *tag, void *ud);
    // The project-config prompt trampoline, same marshalling rule as update.
    static void ProjectConfigPromptTrampoline(int64_t session_id, const char *workdir, const char *findings, void *ud);
    // The upgrade completion trampoline, same marshalling rule.
    static void UpgradeDoneTrampoline(bool ok, const char *detail, void *ud);
    // Read the C message -> build the typed event -> Post to the UI thread. Fields
    // must be read while the C message is alive.
    void TranslateAndDispatch(struct edc_channel_message *message);

    struct edc_app *app_ = nullptr;
    IUiDispatcher *dispatcher_ = nullptr;
    IChannelSink *sink_ = nullptr;

    // Held here rather than captured by the C callback: the app stores a plain function
    // pointer plus void*, and this object is that void*.
    std::function<void(std::string)> update_observer_;
    std::function<void(int64_t, std::string, std::string)> project_config_prompt_observer_;
    std::function<void(bool, std::string)> upgrade_done_;

};

} // namespace edc::port
