#include "edc_status_bar_view.hpp"

#include "edc_icons.hpp"
#include "edc_style.hpp"

#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/string.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <utility>
#include <vector>

namespace edc::ui
{

namespace
{

// Footer glyphs now come from edc_icons.hpp (nerd by default, ASCII fallback on
// terminals without a Nerd Font). Short local aliases keep the render code terse;
// they are resolved per call so EDGECLAW_ICONS is honoured.
const char *FolderIcon()
{
    return icons::Icon(icons::Id::Folder); // nf-fa-folder: present in MesloLGS NF
}
const char *SandboxOnIcon()
{
    return icons::Icon(icons::Id::SandboxOn);
}
const char *SandboxOffIcon()
{
    return icons::Icon(icons::Id::SandboxOff);
}
const char *CtxIcon()
{
    return icons::Icon(icons::Id::Context);
}
const char *CtxHighIcon()
{
    return icons::Icon(icons::Id::ContextHigh);
}
const char *ModelIcon()
{
    return icons::Icon(icons::Id::Model);
}
const char *CacheIcon()
{
    return icons::Icon(icons::Id::Cache);
}

// A group folds when its context exceeds context_window - reserve. Mirror the kernel's
// EDC_FOLD_RESERVE_TOKENS here (the TUI must not include kernel headers) so the ctx field can
// warn when the context is near that water line.
constexpr long long kFoldReserveTokens = 16384;

// Replace a leading $HOME with "~" so a deep directory stays readable in the
// one-line footer. Falls back to the raw path when HOME is unset or the path is
// not under it.
std::string ShortenHome(const char *path)
{
    if (!path || !*path)
        return "";
    const char *home = std::getenv("HOME");
    if (home && *home)
    {
        const size_t n = std::strlen(home);
        if (std::strncmp(path, home, n) == 0 && (path[n] == '/' || path[n] == '\0'))
            return std::string("~") + (path + n);
    }
    return path;
}

// Compact token count, matching the sidebar's own formatter (edc_task_widget.cpp):
// 942 -> "942", 12345 -> "12.3k", 1250000 -> "1.2M", 2000 -> "2k" (the ".0" is trimmed).
std::string CompactTokens(long long n)
{
    if (n <= 0)
        return "";
    if (n < 1000)
        return std::to_string(n);

    const double v = n < 1000000 ? static_cast<double>(n) / 1000.0 : static_cast<double>(n) / 1000000.0;
    const char *suffix = n < 1000000 ? "k" : "M";

    char buf[32];
    if (v < 100.0)
        std::snprintf(buf, sizeof(buf), "%.1f%s", v, suffix);
    else
        std::snprintf(buf, sizeof(buf), "%.0f%s", v, suffix);

    std::string s(buf);
    const std::string trailing = std::string(".0") + suffix;
    if (s.size() > trailing.size() && s.compare(s.size() - trailing.size(), trailing.size(), trailing) == 0)
        s.erase(s.size() - trailing.size(), 2); // drop the ".0", keep the suffix
    return s;
}

} // namespace

StatusBarView::StatusBarView(std::shared_ptr<const model::SessionModel> session,
                             std::shared_ptr<const port::ITerminalInfo> terminal,
                             std::function<bool()> sandbox_enabled, std::function<int()> sidebar_width,
                             std::function<int()> context_window)
    : session_(std::move(session)), terminal_(std::move(terminal)), sandbox_enabled_(std::move(sandbox_enabled)),
      sidebar_width_(std::move(sidebar_width)), context_window_(std::move(context_window))
{
}

void StatusBarView::SetModel(std::string model)
{
    model_ = std::move(model);
}

void StatusBarView::SetContextUsage(long long tokens, bool estimated)
{
    ctx_tokens_ = tokens;
    ctx_estimated_ = estimated;
}

void StatusBarView::SetCacheUsage(long long prompt_tokens, long long cached_tokens)
{
    cache_prompt_ = prompt_tokens;
    cache_hit_ = cached_tokens;
}

void StatusBarView::SetHint(std::string hint)
{
    hint_ = std::move(hint);
}

std::string StatusBarView::LeftText(const std::string &dir, const std::string &hint)
{
    // While a hint is up it REPLACES the working directory (same left corner, no extra
    // run), so the footer keeps exactly the same shape.
    if (!hint.empty())
        return " " + hint;
    return std::string(" ") + FolderIcon() + " " + dir;
}

std::string StatusBarView::WithRecovery(const std::string &left)
{
    if (const char *recovery = std::getenv("EDGECLAW_RECOVERY"))
        if (recovery[0])
            return " RECOVERY ·" + left;
    return left;
}

std::string StatusBarView::ContextText(long long used, bool estimated, int window)
{
    if (used <= 0)
        return "";
    // Near the fold water line (context_window - reserve), use the warning glyph; otherwise the
    // normal context glyph. A non-positive/unknown window never warns.
    const bool near_fold = window > 0 && used >= static_cast<long long>(window) - kFoldReserveTokens;
    std::string s = std::string(near_fold ? CtxHighIcon() : CtxIcon()) + " " + (estimated ? "~" : "") +
                    CompactTokens(used);
    if (window > 0)
        s += "/" + CompactTokens(window);
    return s;
}

std::string StatusBarView::CacheText(long long prompt, long long cached)
{
    if (prompt <= 0 || cached <= 0)
        return "";
    // A provider may over-report cached tokens; clamp so the rate never exceeds 100%.
    if (cached > prompt)
        cached = prompt;
    const double rate = 100.0 * static_cast<double>(cached) / static_cast<double>(prompt);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f%%", rate);
    return std::string(CacheIcon()) + " " + buf;
}

std::vector<StatusBarView::Field> StatusBarView::RightFields(int pane_width, const std::string &left,
                                                             const std::string &model, const std::string &cache,
                                                             const std::string &ctx, bool sandbox_on)
{
    // Right end: model, cache, context, sandbox. Each field has an icon (semantically coloured)
    // and text (normal ink). As the pane narrows, drop fields from the front -- model first, then
    // cache, then ctx -- and never drop the sandbox (the one safety report).
    std::vector<Field> fields;
    if (!model.empty())
        fields.push_back({ModelIcon(), model});
    if (!cache.empty())
    {
        std::string text = cache.substr(std::string(CacheIcon()).size()); // drop the glyph
        if (!text.empty() && text[0] == ' ')
            text.erase(text.begin());
        fields.push_back({CacheIcon(), text});
    }
    if (!ctx.empty())
    {
        const bool warn = ctx.find(CtxHighIcon()) != std::string::npos;
        std::string text = ctx.substr(warn ? std::string(CtxHighIcon()).size() : std::string(CtxIcon()).size());
        if (!text.empty() && text[0] == ' ')
            text.erase(text.begin()); // the single space ContextText puts after the glyph
        fields.push_back({warn ? CtxHighIcon() : CtxIcon(), text, warn});
    }
    fields.push_back({sandbox_on ? SandboxOnIcon() : SandboxOffIcon(), "", false, sandbox_on, !sandbox_on});

    const int budget = pane_width - ::ftxui::string_width(left) - 1;
    while (fields.size() > 1)
    {
        int width = 0;
        for (size_t i = 0; i < fields.size(); i++)
        {
            width += ::ftxui::string_width(fields[i].icon);
            if (!fields[i].text.empty())
                width += 1 + ::ftxui::string_width(fields[i].text); // the space after the icon
            if (i > 0)
                width += 2; // two-space separator
        }
        if (width <= budget)
            break;
        fields.erase(fields.begin()); // drop the front field (model, then cache, then ctx)
    }
    return fields;
}

std::string StatusBarView::RightText(int pane_width, const std::string &left, const std::string &model,
                                     const std::string &cache, const std::string &ctx, bool sandbox_on)
{
    const auto fields = RightFields(pane_width, left, model, cache, ctx, sandbox_on);
    std::string out;
    for (size_t i = 0; i < fields.size(); i++)
    {
        if (i > 0)
            out += "  ";
        out += fields[i].icon;
        if (!fields[i].text.empty())
            out += " " + fields[i].text;
    }
    return out;
}

std::string StatusBarView::CurrentDir() const
{
    /* The active session's bound working directory (what the model is told via
     * {{cwd}} and where tools run), cached from the last applied snapshot so the
     * footer never reads the store; fall back to the process launch directory
     * when the session is unbound, or before the first snapshot lands. */
    const std::string &bound = session_->workdir();
    if (!bound.empty())
        return ShortenHome(bound.c_str());
    char cwd_buf[4096];
    return ::getcwd(cwd_buf, sizeof(cwd_buf)) ? ShortenHome(cwd_buf) : std::string();
}

::ftxui::Element StatusBarView::RightElements(int left_width)
{
    const auto &pal = style::palette();
    const int pane_w = terminal_->width() - sidebar_width_() - 2;
    const bool sandbox_on = sandbox_enabled_();
    const std::string cache = CacheText(cache_prompt_, cache_hit_);
    const std::string ctx = ContextText(ctx_tokens_, ctx_estimated_, context_window_ ? context_window_() : 0);
    // Fake a short left text of |left_width| so the same drop policy applies to the caller's row.
    const std::string left(left_width, 'x');
    const auto fields = RightFields(pane_w, left, model_, cache, ctx, sandbox_on);

    const ::ftxui::Color &chrome_icon = pal.accent;
    ::ftxui::Elements out;
    for (const auto &f : fields)
    {
        const ::ftxui::Color icon_col = f.bad ? pal.error : f.warn ? pal.warn : f.good ? pal.ok : chrome_icon;
        out.push_back(::ftxui::text("  " + f.icon) | ::ftxui::color(icon_col));
        if (!f.text.empty())
            out.push_back(::ftxui::text(" " + f.text) | ::ftxui::color(pal.text));
    }
    out.push_back(::ftxui::text(" ") | ::ftxui::color(pal.text));
    return ::ftxui::hbox(std::move(out));
}

::ftxui::Element StatusBarView::Draw(const Frame &)
{
    const auto &pal = style::palette();

    const std::string dir = CurrentDir();
    // The recovery marker (from the launcher's env var) leads the footer when set.
    const bool recovery = std::getenv("EDGECLAW_RECOVERY") && std::getenv("EDGECLAW_RECOVERY")[0];

    // Width budget for the right end: the chat pane minus the left text and the split gutter.
    const std::string left_text = recovery ? " RECOVERY ·" + LeftText(dir, hint_) : LeftText(dir, hint_);
    const int pane_w = terminal_->width() - sidebar_width_() - 2;
    const bool sandbox_on = sandbox_enabled_();
    const std::string cache = CacheText(cache_prompt_, cache_hit_);
    const std::string ctx = ContextText(ctx_tokens_, ctx_estimated_, context_window_ ? context_window_() : 0);
    const auto fields = RightFields(pane_w, left_text, model_, cache, ctx, sandbox_on);

    // Regular footer icons use the theme accent; only real state changes (sandbox on/off, ctx
    // near fold) use their semantic colours. Text stays normal foreground ink.
    const ::ftxui::Color &chrome_icon = pal.accent;
    ::ftxui::Elements out;
    if (recovery)
        out.push_back(::ftxui::text(" RECOVERY") | ::ftxui::color(pal.warn));
    if (!hint_.empty())
        out.push_back(::ftxui::text(" " + hint_) | ::ftxui::color(pal.text));
    else
    {
        out.push_back(::ftxui::text(std::string(" ") + FolderIcon()) | ::ftxui::color(chrome_icon));
        out.push_back(::ftxui::text(" " + dir) | ::ftxui::color(pal.text));
    }
    out.push_back(::ftxui::filler());

    for (const auto &f : fields)
    {
        const ::ftxui::Color icon_col = f.bad ? pal.error : f.warn ? pal.warn : f.good ? pal.ok : chrome_icon;
        out.push_back(::ftxui::text("  " + f.icon) | ::ftxui::color(icon_col));
        if (!f.text.empty())
            out.push_back(::ftxui::text(" " + f.text) | ::ftxui::color(pal.text));
    }
    out.push_back(::ftxui::text(" ") | ::ftxui::color(pal.text));
    return ::ftxui::hbox(std::move(out));
}

} // namespace edc::ui
