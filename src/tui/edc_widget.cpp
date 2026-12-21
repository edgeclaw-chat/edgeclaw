#include "edc_widget.hpp"

namespace edc::ui
{

::ftxui::Element Widget::OnRender()
{
    on_render_begin();
    ::ftxui::Element content = Draw(frame_);
    on_render_end();
    frame_.measured = true;
    return std::move(content) | ::ftxui::reflect(frame_.box);
}

bool Widget::OnEvent(::ftxui::Event)
{
    return false;
}

}
