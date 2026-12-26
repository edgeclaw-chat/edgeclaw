-- 读取 session / group / task 的状态以及 group memory（只读快照，运行在 actor runner 线程）。
-- 部署：复制到 <edc_home>/plugins/02_task_inspect.lua，重启生效。

function get_tool_name()
    return "lua_task_inspect"
end

function get_tool_desc()
    return "Inspect session/group/task state and group memory via edc.task. Read-only."
end

function get_tool_params()
    return [[{
        "type": "object",
        "properties": {
            "scope": {
                "type": "string",
                "description": "'current' for current task/group, 'all' for every session/group/task, 'group' for a specific group (requires group_id)",
                "enum": ["current", "all", "group"]
            },
            "group_id": {
                "type": "integer",
                "description": "Group id to inspect when scope='group'",
                "minimum": 1
            },
            "include_memory": {
                "type": "boolean",
                "description": "Include group memory body (default true for 'current'/'group', false for 'all')"
            },
            "exclude_archived": {
                "type": "boolean",
                "description": "Only include non-archived groups (default true)"
            }
        },
        "required": []
    }]]
end

local function format_task(t)
    return string.format("    task %s state=%s step=%s desc=%s",
        t.task_id, t.state, t.step, t.description or "")
end

local function format_group(g, include_memory, gid)
    local lines = {}
    table.insert(lines, string.format("  group %s [%s] title=%s status=%s members=%d",
        g.group_id, g.kind, g.title or "", g.status or "", g.member_count or 0))
    for _, t in ipairs(g.tasks or {}) do
        table.insert(lines, format_task(t))
    end
    if include_memory then
        local mem = edc.task.group_memory(gid or tonumber(g.group_id))
        if mem and mem.body and mem.body ~= "" then
            table.insert(lines, string.format("  group memory (updated_at=%s covers_to=%s tokens=%s):",
                tostring(mem.updated_at or 0), tostring(mem.covers_to or 0), tostring(mem.memory_tokens or 0)))
            table.insert(lines, mem.body)
        else
            table.insert(lines, "  group memory: (empty)")
        end
    end
    return lines
end

function tool_exec_fn(args)
    local scope = args.scope or "current"
    local exclude_archived = args.exclude_archived ~= false  -- 默认只看非 archive

    if scope == "group" then
        local gid = args.group_id
        if not gid then
            return "Error: group_id is required when scope='group'."
        end
        local mem_header = edc.task.group_memory(gid)
        if exclude_archived and mem_header and mem_header.is_archived then
            return string.format("group %s is archived (excluded).", gid)
        end
        local tasks = edc.task.group_tasks(gid) or {}
        local lines = { string.format("group %s tasks=%d", gid, #tasks) }
        for _, t in ipairs(tasks) do
            table.insert(lines, format_task(t))
        end
        if args.include_memory ~= false then
            local mem = mem_header
            if mem and mem.body and mem.body ~= "" then
                table.insert(lines, string.format("group memory (title=%s updated_at=%s covers_to=%s tokens=%s):",
                    mem.title or "", tostring(mem.updated_at or 0), tostring(mem.covers_to or 0),
                    tostring(mem.memory_tokens or 0)))
                table.insert(lines, mem.body)
            else
                table.insert(lines, "group memory: (empty)")
            end
        end
        return table.concat(lines, "\n")
    end

    if scope == "all" then
        local snap = edc.task.snapshot()
        local lines = {}
        local include_mem = args.include_memory == true
        for _, s in ipairs(snap.sessions or {}) do
            table.insert(lines, string.format("session %s (%s) workdir=%s", s.session_id, s.name, s.workdir))
            for _, g in ipairs(s.groups or {}) do
                if not (exclude_archived and g.is_archived) then
                    for _, l in ipairs(format_group(g, include_mem)) do
                        table.insert(lines, l)
                    end
                end
            end
        end
        return table.concat(lines, "\n")
    end

    -- scope == "current"
    local cur = edc.task.current()
    if not cur or not cur.task then
        return "No current task context."
    end
    local t = cur.task
    local g = cur.group
    local s = cur.session
    local lines = {
        string.format("task %s state=%s step=%s | group %s title=%s status=%s | session %s name=%s",
            t.task_id, t.state, t.step,
            g and g.group_id or "(none)", g and g.title or "(none)", g and g.status or "(none)",
            s and s.session_id or "(none)", s and s.name or "(none)")
    }
    if g and not (exclude_archived and g.is_archived) and args.include_memory ~= false then
        for _, l in ipairs(format_group(g, true, tonumber(g.group_id))) do
            table.insert(lines, l)
        end
    end
    return table.concat(lines, "\n")
end
