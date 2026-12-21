#pragma once

#include "edc_api.h"
#include "edc_command_palette.hpp"

#include <cstddef>
#include <ctime>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace edc::port
{

class IUiDispatcher
{
  public:
    virtual ~IUiDispatcher() = default;
    virtual void Post(std::function<void()> task) = 0;
    virtual void RequestFrame() = 0;
};

enum class ChatKind
{
    User,
    Tool,
    Thought,
    Reply,
    System,
};

struct ChatMessageEvent
{
    ChatKind kind = ChatKind::System;
    std::string content;
    std::string header;
    std::string task_id;
    std::string session_id;
    int render_pref = 0;
    std::string highlight_lang;
    bool from_active_task = false;
    bool interface_feedback = false;
    time_t ts = 0;
};

class IChannelSink
{
  public:
    virtual ~IChannelSink() = default;
    virtual void OnChatMessage(const ChatMessageEvent &event) = 0;
    virtual void OnTaskSnapshot(const std::string &json) = 0;
    virtual void OnTreeChanged(const std::string &session_id, const std::string &reason) = 0;
    virtual void OnTaskHistory(const std::string &payload) = 0;
    virtual void OnMessagePayload(const std::string &mid, const std::string &payload_json) = 0;

    virtual void OnChatBubblePage(const std::string &session_id, const std::string &payload_json)
    {
        (void)session_id;
        (void)payload_json;
    }
    virtual void OnSessionTabs(const std::string &payload_json)
    {
        (void)payload_json;
    }
};

struct SetupConfig
{
    std::string api_url;
    std::string model;
    std::string api_key;
    bool has_stored_key = false;
    int context_window = 0;
};

struct ModelFacts
{
    std::string name;
    int context = 0;
    int output = 0;
    bool chat = false;
};

class IAppFacade
{
  public:
    virtual ~IAppFacade() = default;

    virtual bool Ready() const = 0;

    virtual bool ConfigModel(std::string *out) const = 0;
    virtual bool ConfigApiUrl(std::string *out) const = 0;
    virtual bool ConfigApiKey(std::string *out) const = 0;
    virtual bool ConfigTheme(std::string *out) const
    {
        if (out)
            out->clear();
        return false;
    }
    virtual bool ConfigHome(std::string *out) const
    {
        if (out)
            out->clear();
        return false;
    }
    virtual int ConfigThemeRev() const
    {
        return -1;
    }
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
    virtual bool HasApiKey() const = 0;
    virtual bool SandboxEnabled() const = 0;
    virtual bool ShellSyntax() const = 0;
    virtual edc_input_mode InputMode(const std::string &text) const = 0;
    virtual int ContextWindow() const = 0;

    virtual bool Onboarded() const = 0;
    virtual bool SetSetup(const SetupConfig &config) = 0;
    virtual bool MarkOnboarded() = 0;
    virtual std::string TestEndpoint(const std::string &api_url, const std::string &api_key) const = 0;
    virtual size_t Providers(std::vector<std::string> *ids) const = 0;
    virtual std::string ProviderName(const std::string &provider_id) const = 0;
    virtual std::string ProviderApi(const std::string &provider_id) const = 0;
    virtual std::string ProviderEnvName(const std::string &provider_id, size_t index) const = 0;
    virtual size_t Models(const std::string &provider_id, std::vector<std::string> *ids) const = 0;
    virtual bool ModelInfo(const std::string &model_id, ModelFacts *out) const = 0;

    virtual std::vector<model::CommandFact> Commands() const = 0;
    virtual std::vector<model::CommandFact> CommandFamilies() const = 0;
    virtual std::vector<model::CommandFact> ShellOptions() const = 0;
    virtual std::vector<model::CommandFact> PromptNames(const std::string &workdir) const = 0;
    virtual std::vector<model::CommandFact> SkillNames(const std::string &workdir) const = 0;
    virtual std::vector<model::CommandFact> FileCandidates(const std::string &workdir,
                                                           const std::string &query) const = 0;
    virtual bool MentionExists(const std::string &workdir, const std::string &path) const = 0;
    virtual void ResetFileCandidates() const = 0;

    virtual void SendUserMessage(const std::string &session_id, const std::string &content,
                                 const std::string &payload_json, const std::string &mid) = 0;
    virtual void PublishBubble(const std::string &session_id, const std::string &kind, const std::string &content)
    {
        (void)session_id;
        (void)kind;
        (void)content;
    }
    virtual void RequestTaskSnapshot(const std::string &session_id) = 0;
    virtual void RequestMessagePayload(const std::string &mid) = 0;

    virtual void RequestChatBubblePage(const std::string &session_id, int64_t before_seq, int limit)
    {
        (void)session_id;
        (void)before_seq;
        (void)limit;
    }
    virtual void RequestSessionTabs()
    {
    }

    virtual bool HistoryPath(std::string *out) const = 0;
    virtual bool WriteFile(const std::string &path, const char *data, size_t len, bool append,
                           bool under_workspace) = 0;
    virtual bool EnsureParentDir(const std::string &path) = 0;

    virtual void HandleChannelMessage(struct edc_channel_message *message) = 0;

    virtual void SetUpdateObserver(std::function<void(std::string tag)> observer) = 0;

    virtual void SetProjectConfigPromptObserver(
        std::function<void(int64_t session_id, std::string workdir, std::string findings)> observer)
    {
        (void)observer;
    }

    virtual void ApplyProjectMcpDecision(int64_t session_id, const std::string &workdir, const std::string &keys)
    {
        (void)session_id;
        (void)workdir;
        (void)keys;
    }

    virtual void EmitUpdateFoundForTest(const std::string &tag)
    {
        (void)tag;
    }

    virtual void SetSidebarForTest(bool visible, bool on_left)
    {
        (void)visible;
        (void)on_left;
    }

    virtual bool UpdateCanSelfUpgrade() const = 0;

    virtual bool UpdateStart(const std::string &tag, std::function<void(bool ok, std::string detail)> on_done) = 0;

    virtual void UpdateCancel() = 0;

    virtual std::string UpdateManualHint() const = 0;
};

class AppFacade : public IAppFacade
{
  public:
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
    void EmitUpdateFoundForTest(const std::string &tag) override;
    void SetSidebarForTest(bool visible, bool on_left) override;
    bool UpdateCanSelfUpgrade() const override;
    bool UpdateStart(const std::string &tag, std::function<void(bool ok, std::string detail)> on_done) override;
    void UpdateCancel() override;
    std::string UpdateManualHint() const override;

  private:
    static void ChannelTrampoline(void *instance, struct edc_channel_message *message);
    static void UpdateFoundTrampoline(const char *tag, void *ud);
    static void ProjectConfigPromptTrampoline(int64_t session_id, const char *workdir, const char *findings, void *ud);
    static void UpgradeDoneTrampoline(bool ok, const char *detail, void *ud);
    void TranslateAndDispatch(struct edc_channel_message *message);

    struct edc_app *app_ = nullptr;
    IUiDispatcher *dispatcher_ = nullptr;
    IChannelSink *sink_ = nullptr;

    std::function<void(std::string)> update_observer_;
    std::function<void(int64_t, std::string, std::string)> project_config_prompt_observer_;
    std::function<void(bool, std::string)> upgrade_done_;

};

}
