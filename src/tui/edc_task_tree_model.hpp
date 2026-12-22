#pragma once

#include "edc_task_snapshot.hpp"

#include <map>
#include <set>
#include <string>
#include <vector>

namespace edc::model
{

class TaskTreeModel
{
  public:
    struct TaskInfo
    {
        std::string task_id;
        std::string state;
        std::string end;
        bool has_output = false;
        std::string prev_state;
        bool unread = false;
        bool is_leader = false;
        bool is_active = false;
        std::string description;
        long long tokens_prompt = 0;
        long long tokens_completion = 0;
        long long tokens_total = 0;
        long long tokens_cached = 0;
    };

    struct GroupInfo
    {
        std::string group_id;
        GroupKind kind = GroupKind::User;
        std::string title;
        std::string display_title;
        int msg_count = 0;
        bool orphaned = false;
        bool fg = false;
        long long tokens_total = 0;
        long long tokens_prompt = 0;
        long long tokens_completion = 0;
        long long tokens_cached = 0;
        long long ctx_tokens = 0;
        bool ctx_estimated = false;
        std::vector<TaskInfo> tasks;
    };

    void Apply(const TaskSnapshot *snap);

    const std::string &session_id() const
    {
        return session_id_;
    }
    const std::string &session_name() const
    {
        return session_name_;
    }
    const std::string &created_at() const
    {
        return created_at_;
    }
    const std::vector<GroupInfo> &groups() const
    {
        return groups_;
    }

    bool section_collapsed() const
    {
        return section_collapsed_;
    }
    void toggle_section()
    {
        section_collapsed_ = !section_collapsed_;
    }

    bool group_expanded(const std::string &group_id) const
    {
        const auto it = group_expanded_.find(group_id);
        return it != group_expanded_.end() && it->second;
    }
    void toggle_group(const std::string &group_id)
    {
        bool &v = group_expanded_[group_id];
        v = !v;
    }

    bool HasProcessingTask() const;

    std::vector<std::string> TakeFinished();
    bool IsUnread(const std::string &task_id) const;
    void MarkRead(const std::string &task_id);
    void DropSeen(const std::set<std::string> &seen);

  private:
    std::string session_id_;
    std::string session_name_;
    std::string created_at_;
    std::vector<GroupInfo> groups_;

    std::vector<std::string> finished_;

    bool section_collapsed_ = false;
    std::map<std::string, bool> group_expanded_;
};

}
