#pragma once

#include "edc_widget.hpp"

#include "ftxui/component/component.hpp"
#include "ftxui/component/component_base.hpp"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace edc::ui
{

class ProjectConfigDialog : public Widget
{
  public:
    using DecideFn = std::function<void(const std::string &keys)>;

    explicit ProjectConfigDialog(DecideFn on_decide);

    void Open(const std::string &workdir, const std::string &findings);
    void Close();
    bool IsOpen() const
    {
        return open_;
    }

    static constexpr int kContentWidth = 64;
    static constexpr int PanelWidth()
    {
        return kContentWidth + 2;
    }

    bool OnEvent(::ftxui::Event event) override;

  protected:
    ::ftxui::Element Draw(const Frame &frame) override;

  private:
    struct Finding
    {
        std::string key;
        std::string display;
    };

    void RebuildControls();

    DecideFn on_decide_;
    std::string workdir_;
    std::vector<Finding> findings_;
    std::vector<std::shared_ptr<bool>> checked_;
    bool select_all_ = false;
    ::ftxui::Component container_;
    std::vector<::ftxui::Component> checkboxes_;
    ::ftxui::Component select_all_box_;
    ::ftxui::Component load_button_;
    ::ftxui::Component cancel_button_;
    int button_selector_ = 0;
    bool open_ = false;
};

}
