#pragma once

#include "edc_ports.hpp"
#include "edc_session_model.hpp"
#include "edc_widget.hpp"        /* ui::Widget */

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace edc::ui
{

class StatusBarView : public Widget
{
  public:
    StatusBarView(std::shared_ptr<const model::SessionModel> session,
                  std::shared_ptr<const port::ITerminalInfo> terminal, std::function<bool()> sandbox_enabled,
                  std::function<int()> sidebar_width, std::function<int()> context_window);

    void SetModel(std::string model);

    void SetContextUsage(long long tokens, bool estimated);

    void SetCacheUsage(long long prompt_tokens, long long cached_tokens);

    void SetHint(std::string hint);

    static std::string LeftText(const std::string &dir, const std::string &hint);

    static std::string WithRecovery(const std::string &left);

    static std::string RightText(int pane_width, const std::string &left, const std::string &model,
                                 const std::string &cache, const std::string &ctx, bool sandbox_on);

    static std::string ContextText(long long used, bool estimated, int window);

    static std::string CacheText(long long prompt, long long cached);

    struct Field
    {
        std::string icon;
        std::string text;
        bool warn = false;
        bool good = false;
        bool bad = false;
    };

    static std::vector<Field> RightFields(int pane_width, const std::string &left, const std::string &model,
                                          const std::string &cache, const std::string &ctx, bool sandbox_on);

    ::ftxui::Element RightElements(int left_width);

  protected:
    ::ftxui::Element Draw(const Frame &frame) override;

  private:
    std::string CurrentDir() const;

    std::shared_ptr<const model::SessionModel> session_;
    std::shared_ptr<const port::ITerminalInfo> terminal_;
    std::function<bool()> sandbox_enabled_;
    std::function<int()> sidebar_width_;
    std::function<int()> context_window_;
    std::string model_;
    std::string hint_;
    long long ctx_tokens_ = 0;
    bool ctx_estimated_ = false;
    long long cache_prompt_ = 0;
    long long cache_hit_ = 0;
};

}
