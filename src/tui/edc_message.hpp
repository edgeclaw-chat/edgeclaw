#pragma once

#include "ftxui/component/component_base.hpp"
#include "ftxui/screen/box.hpp"
#include <algorithm>
#include <cstddef>
#include <ctime>
#include <memory>
#include <string>
#include <string_view>

namespace edc
{

class Message : public ::ftxui::ComponentBase
{
  public:
    Message(const std::string_view content, time_t ts, const std::string_view task_id = "");
    virtual ~Message() = default;

    const std::string &TaskId() const
    {
        return task_id_;
    }

    const std::string &Content() const
    {
        return content_;
    }
    virtual const std::string &Header() const
    {
        static const std::string kEmpty;
        return kEmpty;
    }
    virtual const char *KindName() const
    {
        return "sys";
    }
    virtual int RenderPref() const
    {
        return 0;
    }
    virtual const std::string &HighlightLang() const
    {
        static const std::string kEmpty;
        return kEmpty;
    }

    virtual int CachedHeight(int /*width*/) const
    {
        return -1;
    }
    virtual void CacheHeight(int /*height*/, int /*width*/)
    {
    }

    bool HasCachedTree() const
    {
        return body_ != nullptr;
    }

    void ClearCachedTree()
    {
        body_ = nullptr;
    }

    virtual bool Expanded() const
    {
        return false;
    }
    virtual void SetExpanded(bool value)
    {
        (void)value;
    }

    ::ftxui::Box &HitBox()
    {
        return *hit_box_ptr_;
    }
    void UseHitBox(::ftxui::Box &box)
    {
        if (hit_box_ptr_ == &box)
            return;
        hit_box_ptr_ = &box;
        body_ = nullptr;
    }

    virtual void SetRenderWidth(int cols);

    Message(const Message &rhs) = delete;
    Message &operator=(const Message &rhs) = delete;

    bool OnEvent(ftxui::Event) override;
    ftxui::Element OnRender() override;

    static constexpr int kSpacingRows = 1;

  protected:
    const std::string content_;
    time_t ts_;
    const std::string task_id_;
    int render_width_ = 0;

    ::ftxui::Element body_;
    ::ftxui::Box hit_box_;
    ::ftxui::Box *hit_box_ptr_ = &hit_box_;

    static constexpr int kChromeCols = 2;

    int BodyWidth(int chrome = kChromeCols) const
    {
        return render_width_ > 0 ? std::max(1, render_width_ - chrome) : 0;
    }

    virtual void OnWidthChanged();
};

class ThoughtMessage : public Message
{
  public:
    ThoughtMessage(const std::string_view content, time_t ts, const std::string_view task_id = "");

    bool OnEvent(ftxui::Event) override;
    ftxui::Element OnRender() override;

  private:
    bool Expanded() const override
    {
        return thought_expanded_;
    }
    void SetExpanded(bool value) override
    {
        thought_expanded_ = value;
        body_ = nullptr;
    }
    const char *KindName() const override
    {
        return "thought";
    }

  private:
    bool thought_expanded_ = false;
};

class UserMessage : public Message
{
  public:
    UserMessage(const std::string_view content, time_t ts, const std::string_view task_id = "");

    bool OnEvent(ftxui::Event) override;
    ftxui::Element OnRender() override;
    const char *KindName() const override
    {
        return "user";
    }
};

class ToolMessage : public Message
{
  public:
    ToolMessage(const std::string_view header, const std::string_view content, time_t ts, bool markdown = false,
                const std::string_view task_id = "", const std::string_view highlight_lang = "");
    bool OnEvent(ftxui::Event) override;
    ftxui::Element OnRender() override;

  protected:
    void OnWidthChanged() override;
    const std::string &Header() const override
    {
        return header_;
    }
    const char *KindName() const override
    {
        return "tool";
    }
    int RenderPref() const override
    {
        return markdown_ ? 1 : 0;
    }
    const std::string &HighlightLang() const override
    {
        return highlight_lang_;
    }
    bool Expanded() const override
    {
        return expanded_;
    }
    void SetExpanded(bool value) override
    {
        expanded_ = value;
        body_ = nullptr;
    }

  private:
    static constexpr size_t kPreviewLines = 14;

    std::string header_;
    std::string highlight_lang_;
    bool expanded_ = false;
    bool markdown_ = false;
    size_t line_count_ = 0;
    std::string preview_;
    bool preview_ready_ = false;
    ::ftxui::Element md_body_;
};

std::shared_ptr<Message> MakeChatBubble(const std::string &kind, const std::string &header,
                                        const std::string &content, const std::string &task_id, int render_pref,
                                        time_t ts, const std::string &highlight_lang = "");

}
