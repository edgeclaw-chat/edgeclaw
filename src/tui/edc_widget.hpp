#pragma once

#include "ftxui/component/component_base.hpp"
#include "ftxui/component/event.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/box.hpp"

namespace edc::ui
{

struct Frame
{
    ::ftxui::Box box;
    bool measured = false;

    bool valid() const
    {
        return measured;
    }
    int width() const
    {
        return measured ? box.x_max - box.x_min + 1 : 0;
    }
    int height() const
    {
        return measured ? box.y_max - box.y_min + 1 : 0;
    }
};

class Widget : public ::ftxui::ComponentBase
{
  public:
    ::ftxui::Element OnRender() final;

    bool OnEvent(::ftxui::Event event) override;

  protected:
    virtual ::ftxui::Element Draw(const Frame &frame) = 0;

    virtual void on_render_begin()
    {
    }
    virtual void on_render_end()
    {
    }

    const Frame &last_frame() const
    {
        return frame_;
    }

  private:
    Frame frame_;
};

class IScrollable
{
  public:
    virtual ~IScrollable() = default;
    virtual bool Scroll(int delta) = 0;
    virtual bool ScrollToTop() = 0;
    virtual bool ScrollToBottom() = 0;
};

class IScrollAnchor
{
  public:
    virtual ~IScrollAnchor() = default;

    virtual void OnFrameBegin() = 0;

    virtual int TakeOffsetAdjustment() = 0;
};

class IScrollTopReached
{
  public:
    virtual ~IScrollTopReached() = default;
    virtual void OnScrollPastTop() = 0;
};

}
