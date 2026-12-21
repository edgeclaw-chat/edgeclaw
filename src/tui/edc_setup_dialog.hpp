#pragma once

#include "edc_app_facade.hpp"
#include "edc_widget.hpp"

#include "ftxui/component/component_base.hpp"

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace edc::ui
{

class SetupDialog : public Widget
{
  public:
    explicit SetupDialog(port::IAppFacade *facade, std::function<void()> on_done = nullptr);

    void Open(const port::SetupConfig &initial);
    void Close();
    bool IsOpen() const
    {
        return open_;
    }

    static constexpr int kContentWidth = 76;
    static constexpr int PanelWidth()
    {
        return kContentWidth + 2;
    }

    bool OnEvent(::ftxui::Event event) override;

  protected:
    ::ftxui::Element Draw(const Frame &frame) override;

  private:
    enum Step
    {
        STEP_PROVIDER = 0,
        STEP_ENDPOINT = 1,
        STEP_KEY = 2,
        STEP_MODEL = 3,
        STEP_CONTEXT = 4,
    };

    static constexpr size_t kCustomRow = static_cast<size_t>(-1);

    static constexpr int kDefaultCustomContextWindow = 128000;

    void ReloadProviders();
    void ApplyProviderFilter();
    void ReloadModels();
    void ApplyModelFilter();

    void CommitProvider();
    void CommitEndpoint();
    void CommitKey();      /* -> 3 */
    void CommitModel();
    void CommitContext();
    void Finish(const std::string &model_id);
    void Exit();

    int StepOrdinal() const;
    int StepTotal() const;

    ::ftxui::Element ListElement(const std::vector<std::string> &rows, int sel, int current_row, int max_rows) const;

    ::ftxui::Element RowElement(const std::string &label, bool selected, bool ticked) const;

    ::ftxui::Element ProviderListElement() const;

    port::IAppFacade *facade_;
    std::function<void()> on_done_;

    bool open_ = false;
    Step step_ = STEP_PROVIDER;

    std::vector<std::string> provider_ids_;
    std::string provider_filter_;
    std::vector<std::string> provider_rows_;
    std::vector<size_t> provider_view_;
    int provider_sel_ = 0;

    std::string model_placeholder_ = "Search models...";

    std::vector<std::string> model_ids_;
    std::string model_filter_;
    std::vector<std::string> model_rows_;
    std::vector<size_t> model_view_;
    int model_sel_ = 0;

    std::string current_api_;
    std::string current_model_;
    int provider_current_row_ = -1;
    int model_current_row_ = -1;
    bool config_is_custom_ = false;

    bool custom_ = false;

    std::string url_;
    std::string endpoint_;
    std::string key_;
    bool has_stored_key_ = false;
    std::string key_placeholder_ = "API key";
    int context_window_ = 0;
    std::string context_text_;

    bool endpoint_bad_ = false;
    bool context_bad_ = false;

    ::ftxui::Component provider_filter_input_;
    ::ftxui::Component endpoint_input_;
    ::ftxui::Component key_input_;
    ::ftxui::Component model_filter_input_;
    ::ftxui::Component context_input_;
    ::ftxui::Component tabs_;
    int tab_index_ = 0;

    int provider_cursor_ = 0;
    int endpoint_cursor_ = 0;
    int key_cursor_ = 0;
    int model_cursor_ = 0;
    int context_cursor_ = 0;
};

}
