#pragma once

#include "edc_api.h"
#include "edc_payload.h"

#include <ftxui/component/component_base.hpp>
#include <functional>
#include <ftxui/screen/box.hpp>
#include <string>
#include <vector>

namespace edc
{

std::string InputModeLabel(edc_input_mode mode);

std::string InputModeIcon(edc_input_mode mode);

class EdcInput : public ::ftxui::ComponentBase
{
  public:
    EdcInput(std::string *content, std::string placeholder, int max_visible_rows = 8);
    ~EdcInput() override;

    void Reset();

    void AddHistory(const std::string &entry);

    void ReplaceAll(const std::string &text);

    void SetCursor(int offset);

    void ReplaceRange(int begin, int end, const std::string &text);

    void SetCompletingMention(int begin, int end);
    void ClearCompletingMention()
    {
        SetCompletingMention(-1, -1);
    }
    void UpdateCompletionRange(int begin, int cursor);
    void MarkMentionAccepted(int begin, int end);
    bool IsAcceptedMention(int begin, int cursor) const
    {
        return IsAcceptedMentionAt(begin, cursor);
    }

    void InsertPasteBlock(const std::string &label, const std::string &text);

    const struct edc_payload *Blocks() const
    {
        return blocks_;
    }

    const struct edc_payload *DraftPayload() const;

    bool HasBlock(const std::string &label) const;

    void RestoreBlocks(const struct edc_payload *blocks);

    bool HasUnresolvedBlocks() const;

    void SetRecallHook(std::function<void(const std::string &)> hook)
    {
        recall_hook_ = std::move(hook);
    }

    void RemoveHistoryEntry(const std::string &entry);

    struct Token
    {
        int begin = 0;
        int end = 0;
        bool paste = false;
        bool marked = false;
    };
    const std::vector<Token> &Tokens() const;

    const std::string &ExpandedDraft() const;

    void ClearPasteBlocks();

    void ClearHistory();

    const std::vector<std::string> &History() const
    {
        return history_;
    }

    bool IsBrowsingHistory() const
    {
        return browsing_;
    }

    bool Focusable() const override
    {
        return true;
    }

    int CursorPosition() const
    {
        return cursor_;
    }

    ::ftxui::Element OnRender() override;
    bool OnEvent(::ftxui::Event event) override;

  private:
    struct Row
    {
        int begin = 0;
        int end = 0;
    };

    struct Logical
    {
        int begin = 0;
        int end = 0;
        int first_row = 0;
        int row_count = 0;
    };

    struct Layout
    {
        std::vector<Row> rows;
        std::vector<Logical> lines;
    };

    bool HandleCharacter(const std::string &character);
    bool HandleBackspace();
    bool HandleDelete();
    bool HandleInsert();
    bool MoveLeft();
    bool MoveRight();
    bool MoveUp();
    bool MoveDown();
    bool HandleHome();
    bool HandleEnd();
    bool HandleMouse(::ftxui::Event event);

    bool HandleUp();
    bool HandleDown();

    bool HistoryPrev();
    bool HistoryNext();
    void RecallHistory(size_t index);
    bool MatchesPrefix(size_t index) const;
    void StopBrowsing();

    int WrapColumns() const;

    static Layout MakeLayout(const std::string &content, int cols);

    static int FindCaretRow(const Layout &layout, int offset, int *lo);

    static int ColumnAt(const std::string &content, const Layout &layout, int row, int offset);

    static int OffsetAtColumn(const std::string &content, const Layout &layout, int row, int column);

    int CaretColumn();

    const Token *TokenStartingAt(int at) const;
    const Token *TokenEndingAt(int at) const;
    bool IsCompleting(const Token &token) const;
    bool IsAcceptedMentionAt(int begin, int cursor) const;
    void InvalidateExpansion();
    ::ftxui::Element RowElement(const Row &row, int caret_at, bool is_focused,
                                const ::ftxui::Decorator &caret) const;

    std::string *content_;
    std::string placeholder_;
    int max_visible_rows_ = 8;

    int cursor_ = 0;
    int scroll_ = 0;
    int desired_col_ = -1;
    bool insert_mode_ = true;
    bool hovered_ = false;

    int completing_begin_ = -1;
    int completing_end_ = -1;
    std::string accepted_mention_text_;
    int accepted_mention_begin_ = -1;
    int accepted_mention_end_ = -1;

    std::vector<std::string> history_;
    size_t history_pos_ = 0;
    std::string draft_;
    std::string prefix_;
    int draft_cursor_ = 0;
    bool browsing_ = false;

    ::ftxui::Box box_;

    struct edc_payload *blocks_ = nullptr;
    mutable struct edc_payload *draft_payload_ = nullptr;
    mutable long long draft_at_ = -1;
    std::function<void(const std::string &)> recall_hook_;
    mutable std::vector<Token> tokens_cache_;
    mutable long long tokens_at_ = -1;
    mutable std::string expanded_cache_;
    long long expanded_epoch_ = 0;
    mutable long long expanded_at_ = -1;
};

}
