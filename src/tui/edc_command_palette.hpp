#pragma once

#include <ftxui/dom/elements.hpp>

#include <string>
#include <vector>

namespace edc::model
{

struct CommandFact
{
    std::string text;
    std::string brief;
    bool mention_completes = false;
};

class CommandPalette
{
  public:
    enum class Mode
    {
        Command,
        Mention,
        ShellOption,
    };

    struct MentionHit
    {
        bool active = false;
        int begin = 0;
        std::string query;
        bool quoted = false;
        char quote = 0;
        std::string range;
    };
    static MentionHit ParseMention(const std::string &content, int cursor);

    void SetSource(std::vector<CommandFact> families, std::vector<CommandFact> commands);

    void SetArgSource(std::string head, std::vector<CommandFact> rows);

    void SetShellOptionSource(std::vector<CommandFact> rows);

    void SetFileSource(std::vector<CommandFact> rows);

    bool Update(const std::string &content, int cursor);

    Mode mode() const
    {
        return mode_;
    }
    int trigger_begin() const
    {
        return trigger_;
    }
    std::string MentionInsert() const;

    bool open() const
    {
        return open_;
    }
    bool navigated() const
    {
        return navigated_;
    }
    const std::vector<CommandFact> &items() const
    {
        return items_;
    }
    int selected() const
    {
        return selected_;
    }

    void MoveUp();
    void MoveDown();
    void Close();

    std::string Accept() const;

    std::string AcceptSelected() const;

    bool HasMore() const;

  private:
    std::string WordCompletion() const;

    std::vector<CommandFact> families_;
    std::vector<CommandFact> commands_;
    std::string arg_head_;
    std::vector<CommandFact> arg_rows_;
    std::vector<CommandFact> items_;
    std::vector<CommandFact> file_rows_;
    std::vector<CommandFact> shell_option_rows_;
    Mode mode_ = Mode::Command;
    int trigger_ = 0;
    bool mention_quoted_ = false;
    char mention_quote_ = '"';
    std::string mention_range_;
    int cursor_ = 0;
    int selected_ = 0;
    bool open_ = false;
    bool navigated_ = false;
    bool closed_by_user_ = false;
    std::string closed_content_;
    std::string content_;
};

}

namespace edc::ui
{

::ftxui::Element CommandPaletteElement(const ::edc::model::CommandPalette &palette, int max_rows = 8);

}
