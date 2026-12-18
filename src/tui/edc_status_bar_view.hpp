#pragma once

// View: the status row / footer (StatusBarView).
//
// It used to be a RenderFooter() method in TUIWindow: read the session workdir,
// take the terminal width, get the sandbox state, then decide which right-end
// fields to drop for the available width. Now a component:
//   * dependencies injected (session model / terminal width / sandbox state /
//     sidebar width) -- it no longer reaches into the window;
//   * the "drop fields by width" policy is a pure function RightText(),
//     unit-testable without a terminal (a narrow pane drops the model first, then
//     ctx, and keeps the sandbox state -- the one field that is a safety report);
//   * Draw() just joins the two parts into one row.

#include "edc_ports.hpp"         /* port::ITerminalInfo */
#include "edc_session_model.hpp" /* model::SessionModel */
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
    // |sandbox_enabled| / |sidebar_width| / |context_window| are read per frame (the
    // first two change at runtime: /sandbox and the draggable split; the window is the
    // configured model's context size). |session| supplies the bound working directory;
    // |terminal| the pane width.
    //
    // There is deliberately no shell-syntax field: the switch is not a state worth a
    // permanent cell (it changes once in a blue moon, and its effect is visible where it
    // matters -- a line that will be parsed says so above the input). `/shell` with no
    // argument still reports it.
    StatusBarView(std::shared_ptr<const model::SessionModel> session,
                  std::shared_ptr<const port::ITerminalInfo> terminal, std::function<bool()> sandbox_enabled,
                  std::function<int()> sidebar_width, std::function<int()> context_window);

    // The model name shown at the right end ("·" separated); "" hides it.
    void SetModel(std::string model);

    // The foreground group's current context size (from the task snapshot); the window
    // is read from the injected |context_window|. Together they render as
    // "ctx 45k/128k" (ctx 45k when the window is unknown).
    void SetContextUsage(long long tokens, bool estimated);

    // The foreground group's cumulative prompt/cached tokens; the cache hit rate
    // is derived from the two (cached / prompt), the same number the sidebar's
    // group footer shows. Both must be > 0 for the field to appear.
    void SetCacheUsage(long long prompt_tokens, long long cached_tokens);

    // A transient hint shown at the LEFT end, after the working directory (e.g.
    // "Ctrl+C again to quit"). Empty hides it.
    void SetHint(std::string hint);

    // The footer's left text: " <dir>" normally, or " <hint>" while a hint is up (the
    // hint REPLACES the directory). Pure, so the composition is unit-testable.
    static std::string LeftText(const std::string &dir, const std::string &hint);

    // Prefix the left text with the RECOVERY marker when the app-private
    // EDGECLAW_RECOVERY env var is set (recovery mode). Pure w.r.t. its argument; the
    // only external input is the env var. Kept separate so the marker is unit-testable.
    static std::string WithRecovery(const std::string &left);

    // The right-hand text for |pane_width| columns with |left| already drawn:
    // "model · cache · ctx · sandbox:on|off", dropping fields from the front outward as the pane
    // narrows (the model first, then cache, then ctx), leaving the sandbox state alone. Pure, so the
    // drop policy is unit-testable.
    static std::string RightText(int pane_width, const std::string &left, const std::string &model,
                                 const std::string &cache, const std::string &ctx, bool sandbox_on);

    // "ctx 45k/128k" (with "~" when the size is an estimate); "" when |used| is 0. Pure.
    static std::string ContextText(long long used, bool estimated, int window);

    // "cache 75%" (the cache-hit glyph + the hit rate); "" when |prompt| or |cached| is 0.
    // |cached| is clamped to |prompt| so a provider over-reporting cache cannot show >100%. Pure.
    static std::string CacheText(long long prompt, long long cached);

    // One footer field: its nerd icon (semantically coloured) and its text (always normal ink).
    struct Field
    {
        std::string icon;
        std::string text;
        bool warn = false; // ctx near fold water line
        bool good = false; // sandbox on
        bool bad = false;  // sandbox off
    };

    // The visible right-end fields after the width-based drop policy (model first, then cache,
    // then ctx, sandbox kept). Pure, so both the string form and the coloured elements come from
    // one list.
    static std::vector<Field> RightFields(int pane_width, const std::string &left, const std::string &model,
                                          const std::string &cache, const std::string &ctx, bool sandbox_on);

    // The right-end nerd-icon fields as elements (same colouring as the footer). The working
    // indicator row uses this to keep the status icons visible while a task runs, instead of
    // showing a stop hint. |left_width| is the width already used on that row's left side.
    ::ftxui::Element RightElements(int left_width);

  protected:
    ::ftxui::Element Draw(const Frame &frame) override;

  private:
    // The working directory to show: the bound one, else the launch directory,
    // with $HOME shortened to "~".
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

} // namespace edc::ui
