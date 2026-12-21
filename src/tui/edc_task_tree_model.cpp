#include "edc_task_tree_model.hpp"
#include "edc_style.hpp"
#include "edc_text_util.hpp"
#include "edc_token_style.hpp"

#include <algorithm>
#include <utility>

namespace edc::model
{

namespace
{

constexpr size_t kMaxDescCodepoints = 200;

constexpr size_t kMaxFallbackTitleCodepoints = 48;

std::string DeriveTitleFromInput(const std::string &input, const std::string &payload)
{
    std::string text = edc::FoldPastedText(input, payload);
    size_t begin = std::string::npos;
    size_t i = 0;
    while (i < text.size())
    {
        const size_t end = text.find('\n', i);
        const std::string line = text.substr(i, end == std::string::npos ? std::string::npos : end - i);
        size_t a = 0;
        while (a < line.size() && (line[a] == ' ' || line[a] == '\t' || line[a] == '\r'))
            a++;
        if (a < line.size())
        {
            begin = i + a;
            break;
        }
        if (end == std::string::npos)
            break;
        i = end + 1;
    }
    if (begin == std::string::npos)
        return "";
    size_t stop = text.find('\n', begin);
    if (stop == std::string::npos)
        stop = text.size();
    while (begin < stop && (text[begin] == '+' || text[begin] == '!' || text[begin] == '>' ||
                            text[begin] == '@'))
    {
        begin++;
        while (begin < stop && (text[begin] == ' ' || text[begin] == '\t'))
            begin++;
    }
    return edc::TruncateUtf8(text.substr(begin, stop - begin), kMaxFallbackTitleCodepoints);
}

bool StateIsProcessing(const std::string &state)
{
    return style::TaskStateProcessing(state);
}

bool IsTerminalState(const std::string &state)
{
    return state == "COMPLETED" || state == "CANCELLED" || state == "ERROR" || state == "INTERRUPTED";
}

bool AnnouncesFinish(const std::string &state)
{
    return state == "COMPLETED" || state == "CANCELLED" || state == "ERROR";
}

}

void TaskTreeModel::Apply(const TaskSnapshot *snap)
{
    std::map<std::string, TaskInfo> before;
    for (const auto &g : groups_)
        for (const auto &t : g.tasks)
            before[t.task_id] = t;

    finished_.clear();

    session_id_.clear();
    session_name_.clear();
    created_at_.clear();
    groups_.clear();

    if (!snap)
    {
        group_expanded_.clear();
        return;
    }

    session_id_ = snap->session_id;
    session_name_ = snap->session_name;
    created_at_ = snap->created_at;

    std::string active_group_id;
    for (const edc::TaskGroup &g : snap->groups)
    {
        if (g.archived)
            continue;
        GroupInfo group;
        group.group_id = g.group_id;
        group.kind = g.kind;
        group.title = g.title;
        group.msg_count = g.msg_count;
        group.orphaned = g.orphaned;
        group.fg = g.fg;
        group.tokens_total = g.tokens_total;
        group.tokens_prompt = g.tokens_prompt;
        group.tokens_completion = g.tokens_completion;
        group.tokens_cached = g.tokens_cached;
        group.ctx_tokens = g.ctx_tokens;
        group.ctx_estimated = g.ctx_estimated;
        group.display_title = group.title;

        for (const edc::TaskInfo &t : g.tasks)
        {
            TaskInfo task;
            task.task_id = t.task_id;
            task.state = t.state;
            task.end = t.end;
            task.has_output = t.has_output;
            task.is_leader = t.is_leader;
            task.is_active = t.is_active;
            task.description = TruncateUtf8(t.description, kMaxDescCodepoints);
            task.tokens_prompt = t.tokens_prompt;
            task.tokens_completion = t.tokens_completion;
            task.tokens_total = t.tokens_total;
            task.tokens_cached = t.tokens_cached;
            const auto prev = before.find(task.task_id);
            if (prev != before.end())
            {
                task.prev_state = prev->second.state;
                task.unread = prev->second.unread;
                /* Unread means "this task produced output the user has not seen yet". A task
                 * cancelled while still waiting on a dependency never ran and has no output --
                 * so has_output gates it out, even though its state flips into CANCELLED. */
                if (!IsTerminalState(prev->second.state) && AnnouncesFinish(task.state) && task.has_output &&
                    group.kind != GroupKind::System && !task.is_active)
                {
                    task.unread = true;
                    finished_.push_back(task.task_id);
                }
            }
            if (task.is_active)
                task.unread = false;
            if (group.display_title.empty() && t.is_leader && !t.input.empty())
                group.display_title = DeriveTitleFromInput(t.input, t.payload);

            if (task.is_active)
                active_group_id = group.group_id;
            group.tasks.push_back(std::move(task));
        }

        groups_.push_back(std::move(group));
    }

    std::map<std::string, bool> next;
    for (const auto &g : groups_)
    {
        const auto it = group_expanded_.find(g.group_id);
        next[g.group_id] = (it != group_expanded_.end()) ? it->second : (g.group_id == active_group_id);
    }
    group_expanded_ = std::move(next);
}

std::vector<std::string> TaskTreeModel::TakeFinished()
{
    std::vector<std::string> out;
    out.swap(finished_);
    return out;
}

bool TaskTreeModel::IsUnread(const std::string &task_id) const
{
    for (const auto &g : groups_)
        for (const auto &t : g.tasks)
            if (t.task_id == task_id)
                return t.unread;
    return false;
}

void TaskTreeModel::DropSeen(const std::set<std::string> &seen)
{
    if (seen.empty())
        return;
    finished_.erase(std::remove_if(finished_.begin(), finished_.end(),
                                   [&seen](const std::string &id) { return seen.count(id) > 0; }),
                    finished_.end());
    for (const std::string &id : seen)
        MarkRead(id);
}

void TaskTreeModel::MarkRead(const std::string &task_id)
{
    for (auto &g : groups_)
        for (auto &t : g.tasks)
            if (t.task_id == task_id)
                t.unread = false;
}

bool TaskTreeModel::HasProcessingTask() const
{
    for (const auto &g : groups_)
        for (const auto &t : g.tasks)
            if (StateIsProcessing(t.state))
                return true;
    return false;
}

}
