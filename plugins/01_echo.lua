-- Lua tool 插件示例：加载后注册为同名 tool，模型可直接调用。
-- 部署：复制到 <edc_home>/plugins/01_echo.lua（默认 ~/.edgeclaw/plugins/），重启生效。

function get_tool_name()
    return "lua_echo"
end

function get_tool_desc()
    return "Echo text back from Lua. A minimal example of a Lua tool plugin."
end

function get_tool_params()
    return [[{
        "type": "object",
        "properties": {
            "text": { "type": "string", "description": "Text to echo back" },
            "upper": { "type": "boolean", "description": "Convert to uppercase (default false)" }
        },
        "required": ["text"]
    }]]
end

function tool_exec_fn(args)
    local text = args.text
    if args.upper then
        text = string.upper(text)
    end
    return "Lua says: " .. text
end
