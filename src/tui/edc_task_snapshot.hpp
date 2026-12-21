#pragma once

#include <string>
#include <vector>

namespace edc
{

enum class GroupKind
{
    User = 0,
    System = 1,
};

struct TodoItem
{
    std::string content;
    std::string status;
    std::string priority;
};

struct TaskInfo
{
    std::string task_id;
    std::string state;
    std::string end;
    bool has_output = false;
    bool is_leader = false;
    bool is_active = false;
    std::string description;
    std::string input;
    std::string payload;
    std::vector<TodoItem> todos;
    long long tokens_prompt = 0;
    long long tokens_completion = 0;
    long long tokens_total = 0;
    long long tokens_cached = 0;
};

struct TaskGroup
{
    std::string group_id;
    GroupKind kind = GroupKind::User;
    std::string title;
    int member_count = 0;
    int msg_count = 0;
    bool orphaned = false;
    bool archived = false;
    bool fg = false;
    long long tokens_total = 0;
    long long tokens_prompt = 0;
    long long tokens_completion = 0;
    long long tokens_cached = 0;
    long long ctx_tokens = 0;
    bool ctx_estimated = false;
    std::vector<TaskInfo> tasks;
};

struct TaskSnapshot
{
    std::string session_id;
    std::string session_name;
    std::string workdir;
    int message_count = 0;
    std::string created_at;
    std::vector<TaskGroup> groups;
};

bool ParseTaskSnapshot(const std::string &json, TaskSnapshot *out);

}
