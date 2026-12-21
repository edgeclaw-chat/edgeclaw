#include "edc_setup_dialog.hpp"

#include "edc_style.hpp"

#include "ftxui/component/component.hpp"
#include "ftxui/component/component_options.hpp"
#include "ftxui/component/event.hpp"
#include "ftxui/dom/elements.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace edc::ui
{

namespace
{
constexpr int kListRows = 12;
constexpr int kDialogWidth = SetupDialog::kContentWidth;

bool same_url(const std::string &a, const std::string &b)
{
    auto norm = [](std::string s) {
        static const std::string suffix = "/chat/completions";
        if (s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0)
            s.erase(s.size() - suffix.size());
        while (!s.empty() && s.back() == '/')
            s.pop_back();
        return s;
    };
    return !a.empty() && !b.empty() && norm(a) == norm(b);
}

bool looks_like_url(const std::string &s)
{
    auto starts_with = [&s](const char *prefix) {
        const size_t n = strlen(prefix);
        if (s.size() < n)
            return false;
        for (size_t i = 0; i < n; i++)
            if (tolower(static_cast<unsigned char>(s[i])) != prefix[i])
                return false;
        return true;
    };
    return starts_with("http://") || starts_with("https://");
}

std::string trimmed(const std::string &s)
{
    static const char *ws = " \t\r\n";
    const size_t first = s.find_first_not_of(ws);
    if (first == std::string::npos)
        return "";
    const size_t last = s.find_last_not_of(ws);
    return s.substr(first, last - first + 1);
}

int parse_context_window(const std::string &text)
{
    const std::string t = trimmed(text);
    if (t.empty())
        return 0;
    errno = 0;
    char *end = nullptr;
    const long long v = strtoll(t.c_str(), &end, 10);
    if (errno != 0 || !end || *end != '\0' || v <= 0 || v > 1000000000LL)
        return 0;
    return static_cast<int>(v);
}

std::string custom_row_label(const std::string &filter)
{
    if (looks_like_url(filter))
        return "Use this endpoint: " + trimmed(filter);
    return "Custom endpoint (OpenAI-compatible)";
}

::ftxui::InputOption field_option()
{
    ::ftxui::InputOption opt;
    opt.multiline = false;
    opt.transform = [](const ::ftxui::InputState &state) {
        const auto &pal = style::palette();
        ::ftxui::Element element = state.element | ::ftxui::color(pal.text);
        if (state.is_placeholder)
            element |= ::ftxui::dim;
        return element;
    };
    return opt;
}
}

SetupDialog::SetupDialog(port::IAppFacade *facade, std::function<void()> on_done)
    : facade_(facade), on_done_(std::move(on_done))
{
    ::ftxui::InputOption pfilter = field_option();
    pfilter.on_change = [this] { ApplyProviderFilter(); };
    pfilter.cursor_position = &provider_cursor_;
    provider_filter_input_ = ::ftxui::Input(&provider_filter_, "Search providers...", pfilter);

    ::ftxui::InputOption keyopt = field_option();
    keyopt.cursor_position = &key_cursor_;
    key_input_ = ::ftxui::Input(&key_, ::ftxui::StringRef(&key_placeholder_), keyopt);

    ::ftxui::InputOption eopt = field_option();
    eopt.on_change = [this] { endpoint_bad_ = false; };
    eopt.cursor_position = &endpoint_cursor_;
    endpoint_input_ = ::ftxui::Input(&endpoint_, "https://host/v1", eopt);

    ::ftxui::InputOption mfilter = field_option();
    mfilter.on_change = [this] { ApplyModelFilter(); };
    mfilter.cursor_position = &model_cursor_;
    model_filter_input_ = ::ftxui::Input(&model_filter_, ::ftxui::StringRef(&model_placeholder_), mfilter);

    ::ftxui::InputOption copt = field_option();
    copt.on_change = [this] { context_bad_ = false; };
    copt.cursor_position = &context_cursor_;
    context_input_ = ::ftxui::Input(&context_text_, "tokens, e.g. 128000", copt);

    tabs_ = ::ftxui::Container::Tab(
        {provider_filter_input_, endpoint_input_, key_input_, model_filter_input_, context_input_}, &tab_index_);
    Add(tabs_);
}

void SetupDialog::ReloadProviders()
{
    provider_ids_.clear();
    if (facade_)
        facade_->Providers(&provider_ids_);
    ApplyProviderFilter();
    if (provider_current_row_ >= 0)
        provider_sel_ = provider_current_row_;
    else if (!provider_view_.empty())
        provider_sel_ = 0;
}

void SetupDialog::ApplyProviderFilter()
{
    int match = -1;
    if (facade_ && !current_api_.empty())
    {
        for (size_t i = 0; i < provider_ids_.size(); i++)
            if (same_url(facade_->ProviderApi(provider_ids_[i]), current_api_))
            {
                match = static_cast<int>(i);
                break;
            }
    }
    if (match < 0 && facade_ && !current_model_.empty())
    {
        for (size_t i = 0; i < provider_ids_.size() && match < 0; i++)
        {
            std::vector<std::string> ms;
            facade_->Models(provider_ids_[i], &ms);
            for (const std::string &m : ms)
                if (m == current_model_)
                {
                    match = static_cast<int>(i);
                    break;
                }
        }
    }
    config_is_custom_ = (match < 0 && (!current_api_.empty() || !current_model_.empty()));

    provider_rows_.clear();
    provider_view_.clear();
    for (size_t i = 0; i < provider_ids_.size(); i++)
    {
        const std::string &id = provider_ids_[i];
        std::string name = facade_ ? facade_->ProviderName(id) : "";
        if (provider_filter_.empty() || id.find(provider_filter_) != std::string::npos ||
            name.find(provider_filter_) != std::string::npos)
        {
            provider_rows_.push_back(name.empty() ? id : name + "  (" + id + ")");
            provider_view_.push_back(i);
        }
    }
    const size_t catalog_rows = provider_view_.size();
    provider_rows_.push_back(custom_row_label(provider_filter_));
    provider_view_.push_back(kCustomRow);

    if (provider_sel_ >= static_cast<int>(provider_view_.size()))
    {
        provider_sel_ = catalog_rows > 0 ? static_cast<int>(catalog_rows) - 1
                                         : static_cast<int>(provider_view_.size()) - 1;
    }

    provider_current_row_ = -1;
    if (match >= 0)
        for (size_t r = 0; r < provider_view_.size(); r++)
            if (provider_view_[r] != kCustomRow && static_cast<int>(provider_view_[r]) == match)
            {
                provider_current_row_ = static_cast<int>(r);
                break;
            }
    if (config_is_custom_)
        provider_current_row_ = static_cast<int>(provider_view_.size()) - 1;
}

void SetupDialog::ReloadModels()
{
    model_ids_.clear();
    if (facade_ && provider_sel_ >= 0 && static_cast<size_t>(provider_sel_) < provider_view_.size() &&
        provider_view_[provider_sel_] != kCustomRow)
    {
        const std::string &pid = provider_ids_[provider_view_[provider_sel_]];
        std::vector<std::string> all;
        facade_->Models(pid, &all);
        for (const std::string &mid : all)
        {
            port::ModelFacts f;
            if (facade_->ModelInfo(mid, &f) && f.chat)
                model_ids_.push_back(mid);
        }
    }
    ApplyModelFilter();
    if (model_current_row_ >= 0)
        model_sel_ = model_current_row_;
}

void SetupDialog::ApplyModelFilter()
{
    model_rows_.clear();
    model_view_.clear();
    for (size_t i = 0; i < model_ids_.size(); i++)
    {
        port::ModelFacts f;
        std::string name = facade_ && facade_->ModelInfo(model_ids_[i], &f) ? f.name : "";
        if (model_filter_.empty() || model_ids_[i].find(model_filter_) != std::string::npos ||
            name.find(model_filter_) != std::string::npos)
        {
            model_rows_.push_back(name.empty() || name == model_ids_[i]
                                     ? model_ids_[i]
                                     : name + "  (" + model_ids_[i] + ")");
            model_view_.push_back(i);
        }
    }
    if (model_sel_ >= static_cast<int>(model_view_.size()))
        model_sel_ = model_view_.empty() ? 0 : static_cast<int>(model_view_.size()) - 1;

    model_current_row_ = -1;
    for (size_t r = 0; r < model_view_.size(); r++)
        if (model_ids_[model_view_[r]] == current_model_)
        {
            model_current_row_ = static_cast<int>(r);
            break;
        }
}

void SetupDialog::CommitProvider()
{
    if (provider_view_.empty())
        return;
    const size_t row = provider_view_[provider_sel_];
    if (row == kCustomRow)
    {
        custom_ = true;
        if (looks_like_url(provider_filter_))
            endpoint_ = trimmed(provider_filter_);
        else
            endpoint_ = config_is_custom_ ? url_ : "";
        endpoint_bad_ = false;
        endpoint_cursor_ = static_cast<int>(endpoint_.size());
        model_placeholder_ = "Model id";
        step_ = STEP_ENDPOINT;
        return;
    }

    custom_ = false;
    model_placeholder_ = "Search models...";
    const std::string &pid = provider_ids_[row];
    std::string api = facade_ ? facade_->ProviderApi(pid) : "";
    if (!api.empty())
        url_ = api;
    ReloadModels();
    step_ = STEP_KEY;
}

void SetupDialog::CommitEndpoint()
{
    const std::string typed = trimmed(endpoint_);
    if (!looks_like_url(typed))
    {
        endpoint_bad_ = true;
        return;
    }
    endpoint_bad_ = false;
    url_ = typed;
    step_ = STEP_KEY;
}

void SetupDialog::CommitKey()
{
    step_ = STEP_MODEL;
}

void SetupDialog::CommitModel()
{
    if (!facade_)
        return;
    if (custom_)
    {
        if (trimmed(model_filter_).empty())
            return;
        step_ = STEP_CONTEXT;
        return;
    }
    if (model_view_.empty())
        return;
    const std::string &mid = model_ids_[model_view_[model_sel_]];
    port::ModelFacts f;
    context_window_ = facade_->ModelInfo(mid, &f) ? f.context : 0;
    Finish(mid);
}

void SetupDialog::CommitContext()
{
    const int window = parse_context_window(context_text_);
    if (window <= 0)
    {
        context_bad_ = true;
        return;
    }
    context_bad_ = false;
    context_window_ = window;
    Finish(trimmed(model_filter_));
}

void SetupDialog::Finish(const std::string &model_id)
{
    if (!facade_)
        return;
    port::SetupConfig cfg;
    cfg.api_url = url_;
    cfg.model = model_id;
    cfg.api_key = key_;
    cfg.context_window = context_window_;
    if (facade_->SetSetup(cfg))
    {
        if (on_done_)
            on_done_();
        Close();
    }
}

int SetupDialog::StepOrdinal() const
{
    if (custom_)
        return static_cast<int>(step_) + 1;
    return step_ == STEP_PROVIDER ? 1 : step_ == STEP_KEY ? 2 : 3;
}

int SetupDialog::StepTotal() const
{
    return custom_ ? 5 : 3;
}

void SetupDialog::Exit()
{
    if (facade_)
        facade_->MarkOnboarded();
    Close();
}

void SetupDialog::Open(const port::SetupConfig &initial)
{
    url_ = initial.api_url;
    key_.clear();
    has_stored_key_ = initial.has_stored_key;
    key_placeholder_ = has_stored_key_ ? "sk-*****" : "API key";
    current_api_ = initial.api_url;
    current_model_ = initial.model;
    provider_filter_.clear();
    model_filter_.clear();
    provider_sel_ = 0;
    model_sel_ = 0;
    custom_ = false;
    endpoint_bad_ = false;
    context_bad_ = false;
    step_ = STEP_PROVIDER;
    ReloadProviders();
    const int configured_window = facade_ ? facade_->ContextWindow() : 0;
    const int offered_window =
        (config_is_custom_ && configured_window > 0) ? configured_window : kDefaultCustomContextWindow;
    context_text_ = std::to_string(offered_window);
    endpoint_ = "";
    provider_cursor_ = static_cast<int>(provider_filter_.size());
    endpoint_cursor_ = static_cast<int>(endpoint_.size());
    key_cursor_ = static_cast<int>(key_.size());
    model_cursor_ = static_cast<int>(model_filter_.size());
    context_cursor_ = static_cast<int>(context_text_.size());
    open_ = true;
}

void SetupDialog::Close()
{
    open_ = false;
}

bool SetupDialog::OnEvent(::ftxui::Event event)
{
    if (!open_)
        return false;
    if (event == ::ftxui::Event::Escape)
    {
        Exit();
        return true;
    }

    switch (step_)
    {
    case STEP_PROVIDER:
        if (event == ::ftxui::Event::ArrowUp)
            return provider_sel_ > 0 ? (provider_sel_--, true) : true;
        if (event == ::ftxui::Event::ArrowDown)
            return provider_sel_ + 1 < static_cast<int>(provider_view_.size()) ? (provider_sel_++, true) : true;
        if (event == ::ftxui::Event::Return)
        {
            CommitProvider();
            return true;
        }
        return provider_filter_input_->OnEvent(event);

    case STEP_ENDPOINT:
        if (event == ::ftxui::Event::Return)
        {
            CommitEndpoint();
            return true;
        }
        return endpoint_input_->OnEvent(event);

    case STEP_KEY:
        if (event == ::ftxui::Event::Return)
        {
            CommitKey();
            return true;
        }
        return key_input_->OnEvent(event);

    case STEP_MODEL:
        if (event == ::ftxui::Event::ArrowUp && !custom_)
            return model_sel_ > 0 ? (model_sel_--, true) : true;
        if (event == ::ftxui::Event::ArrowDown && !custom_)
            return model_sel_ + 1 < static_cast<int>(model_view_.size()) ? (model_sel_++, true) : true;
        if (event == ::ftxui::Event::Return)
        {
            CommitModel();
            return true;
        }
        return model_filter_input_->OnEvent(event);

    case STEP_CONTEXT:
        if (event == ::ftxui::Event::Return)
        {
            CommitContext();
            return true;
        }
        return context_input_->OnEvent(event);
    }
    return false;
}

::ftxui::Element SetupDialog::RowElement(const std::string &label, bool selected, bool ticked) const
{
    using namespace ::ftxui;
    const auto &pal = style::palette();
    auto row = text((ticked ? "\u2713 " : "  ") + label);
    return selected ? (row | bold | bgcolor(pal.accent) | color(pal.dialog_bg)) : (row | color(pal.text));
}

::ftxui::Element SetupDialog::ListElement(const std::vector<std::string> &rows, int sel, int current_row,
                                          int max_rows) const
{
    using namespace ::ftxui;
    const auto &pal = style::palette();

    int n = static_cast<int>(rows.size());
    if (n == 0)
        return text("(no match)") | color(pal.text_dim);

    int first = 0;
    if (n > max_rows)
    {
        first = sel - max_rows / 2;
        if (first < 0)
            first = 0;
        if (first > n - max_rows)
            first = n - max_rows;
    }

    Elements lines;
    for (int i = first; i < n && i < first + max_rows; i++)
        lines.push_back(RowElement(rows[i], i == sel, i == current_row));
    return vbox(std::move(lines));
}

::ftxui::Element SetupDialog::ProviderListElement() const
{
    using namespace ::ftxui;
    const auto &pal = style::palette();

    const int catalog_n = static_cast<int>(provider_rows_.size()) - 1;
    const int window = kListRows - 1;

    int first = 0;
    if (provider_sel_ == catalog_n)
    {
        first = catalog_n > window ? catalog_n - window : 0;
    }
    else if (catalog_n > window)
    {
        first = provider_sel_ - window / 2;
        if (first < 0)
            first = 0;
        if (first > catalog_n - window)
            first = catalog_n - window;
    }

    Elements lines;
    for (int i = first; i < catalog_n && i < first + window; i++)
        lines.push_back(RowElement(provider_rows_[i], i == provider_sel_, i == provider_current_row_));

    const bool custom_selected = (provider_sel_ == catalog_n);
    const bool custom_ticked = (provider_current_row_ == catalog_n);
    return vbox({
        vbox(std::move(lines)),
        separator() | color(pal.line_dim) | bgcolor(pal.dialog_bg),
        RowElement(provider_rows_[catalog_n], custom_selected, custom_ticked),
    });
}

::ftxui::Element SetupDialog::Draw(const Frame &)
{
    using namespace ::ftxui;
    const auto &pal = style::palette();

    tab_index_ = static_cast<int>(step_);

    auto field = [&](const Component &input) { return hbox({text("  "), input->Render() | flex}); };
    auto body_of = [&](const Component &input, bool bad, const char *why) {
        Elements rows = {field(input)};
        if (bad)
            rows.push_back(text("  " + std::string(why)) | color(pal.text_dim));
        return vbox(std::move(rows));
    };

    Element body;
    if (step_ == STEP_PROVIDER)
    {
        body = vbox({
            field(provider_filter_input_),
            separator() | color(pal.line_dim) | bgcolor(pal.dialog_bg),
            ProviderListElement(),
        });
    }
    else if (step_ == STEP_ENDPOINT)
    {
        body = body_of(endpoint_input_, endpoint_bad_, "the endpoint must start with http:// or https://");
    }
    else if (step_ == STEP_KEY)
    {
        body = field(key_input_);
    }
    else if (step_ == STEP_MODEL && custom_)
    {
        body = field(model_filter_input_);
    }
    else if (step_ == STEP_MODEL)
    {
        body = vbox({
            field(model_filter_input_),
            separator() | color(pal.line_dim) | bgcolor(pal.dialog_bg),
            ListElement(model_rows_, model_sel_, model_current_row_, kListRows),
        });
    }
    else
    {
        body = body_of(context_input_, context_bad_, "the context window must be a positive number of tokens");
    }

    const char *title = step_ == STEP_PROVIDER   ? "Choose a provider"
                        : step_ == STEP_ENDPOINT ? "API endpoint"
                        : step_ == STEP_KEY      ? "API key"
                        : step_ == STEP_CONTEXT  ? "Context window"
                        : custom_                ? "Model id"
                                                 : "Choose a model";
    std::string step_no = "Step " + std::to_string(StepOrdinal()) + "/" + std::to_string(StepTotal());

    const bool list_step = step_ == STEP_PROVIDER || (step_ == STEP_MODEL && !custom_);
    const char *hint = list_step ? "Up/Down move  |  Enter select  |  Esc exit" : "Enter submit  |  Esc exit";

    Elements font_note = {
        hbox({filler(), text("Icons use Nerd Font glyphs — if they show as boxes,") | color(pal.text_dim),
              filler()}),
        hbox({filler(), text("restart with EDGECLAW_ICONS=ascii") | color(pal.text_dim), filler()}),
    };

    Elements rows;
    rows.push_back(hbox({text("  " + std::string(title)) | bold | color(pal.accent), filler(),
                         text(step_no + " ") | color(pal.text_dim)}));
    rows.push_back(separator() | color(pal.line_dim) | bgcolor(pal.dialog_bg));
    rows.push_back(body);
    rows.push_back(separator() | color(pal.line_dim) | bgcolor(pal.dialog_bg));
    for (auto &note_line : font_note)
        rows.push_back(std::move(note_line));
    rows.push_back(hbox({filler(), text(hint) | color(pal.text_dim)}));
    return vbox(std::move(rows)) | size(WIDTH, EQUAL, kDialogWidth) | borderStyled(BorderStyle::EMPTY) |
           bgcolor(pal.dialog_bg);
}

}
