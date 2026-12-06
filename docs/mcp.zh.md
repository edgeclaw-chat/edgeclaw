# EdgeClaw 的 MCP 接入

EdgeClaw 可以作为 MCP（Model Context Protocol）客户端，把远端或本机 MCP server 的工具变成自己的工具。两种传输都支持：Streamable HTTP 和 stdio。本文是配置与使用参考；功能边界见 `docs/limitations.md` 的 "MCP servers" 小节。

## 1. 配置文件

服务器只从用户级文件 `~/.edgeclaw/mcp.json` 读取（权限 0600）。**项目目录里的配置永远不会被读取**——clone 一个仓库不会让 EdgeClaw 执行仓库里写的命令。文件不存在或为空不是错误，只是没有 MCP 工具。

```jsonc
{
  "mcpServers": {
    "obsidian": {
      "url": "https://mcp.example.com/mcp",
      "headers": { "Authorization": "Bearer $OBSIDIAN_TOKEN" },
      "timeout_ms": 15000,
      "exposure": "deferred",
      "enabled": true
    },
    "local-ts": {
      "command": "node",
      "args": ["/home/you/mcp-servers/index.js"],
      "env": { "LOG_LEVEL": "info" },
      "exposure": "direct"
    }
  }
}
```

字段说明：

| 字段 | 适用 | 含义 |
|---|---|---|
| `url` | HTTP | MCP 端点 URL。`http://` 与 `https://` 均可；远端 `http://` 走明文，凭据会裸传（见第 8 节） |
| `command` | stdio | 要执行的程序。与 `url` 二选一，不能都写或都不写 |
| `args` | stdio | 字符串数组，追加到 command 之后 |
| `env` | stdio | 传给子进程的环境变量（在最小白名单之外追加） |
| `headers` | HTTP | 请求头，常用于 `Authorization` |
| `timeout_ms` | 两者 | 单次 `tools/call` 超时，默认 15000；`<= 0` 视同未设置。HTTP 下是空闲超时（每个数据块重新计时），stdio 下是整次调用的硬超时 |
| `exposure` | 两者 | `deferred`（默认）或 `direct`，见第 4 节 |
| `enabled` | 两者 | 默认 true；false 的 server 不连接 |

`$VAR` 和 `${VAR}` 在**所有字符串字段**（url、command、args、headers、env）里从进程环境变量展开。变量未设置时该 server 加载失败并在日志里点名变量——不会用空字符串悄悄带上。

## 2. 传输方式

### Streamable HTTP

- 每个 `tools/call` 是一次独立的 POST；响应可以是 JSON 或 SSE（`Content-Type: text/event-stream`），客户端自动适配。
- EdgeClaw 另外开一条**长连接 GET SSE**接收服务器主动通知。收到 `notifications/tools/list_changed` 会立即重新 `tools/list`，不用等轮询。
- 60 秒的 `tools/list` 轮询作为兜底（服务器不推通知时用）。
- 服务器返回的 `Mcp-Session-Id` 会被记住，后续 POST 和 SSE 重连时带上。
- GET SSE 的 session id 在 initialize 拿到后立刻生效：首连（早于 initialize，不带 session）会被主动打断并马上重连，用新 id 重新建立流，不必等它自然结束或退避。
- 如果 POST 收到 HTTP 404（session 过期），EdgeClaw 会清掉旧 session id 并重新走一遍 `initialize`→`initialized`→`tools/list`，用新会话恢复调用；SSE 流同步换成不带旧 id 的重连。
- GET SSE 断线自己退避重连（1s→2s→…→60s）；它断了不影响 POST 调用，只是暂时没有推送通知。

### stdio

- EdgeClaw 用 `command` + `args` 启动子进程，通过 stdin/stdout 交换换行分隔的 JSON-RPC。
- **工作目录是当前 session 的 working directory**（跟你在会话里跑 `exec_shell` 一样）；相对路径据此解析。
- 子进程在独立进程组里启动，关闭时整组 kill——`npx` 包裹层不会留下孤儿进程。
- 子进程只拿到最小环境白名单 + 配置里的 `env`；不会继承整个父进程环境里的密钥。
- 子进程崩溃或退出后，EdgeClaw 退避重连（1s→…→60s），工具重新注册。
- 若开启了沙箱（默认），stdio server **必须跑在沙箱内**：可执行文件和脚本所在目录必须在沙箱白名单里（见第 6 节）。

## 3. 全局开关与命令

- 启动参数 `--no-mcp` 禁用本次运行的 MCP；`--mcp` 强制开启。
- `config.json` 顶层 `"mcp": { "enabled": false }` 持久禁用。
- `/mcp` 列出服务器及状态；`/mcp reconnect <name>` 重连；`/mcp disable <name>` / `/mcp enable <name>` 启停一个服务器（只改本次运行状态，不写 mcp.json）。

## 4. 工具如何呈现

每个远程工具注册为 `mcp__<server>__<tool>`（非法字符变 `_`，过长加短哈希后缀）。两种暴露方式：

- **`deferred`（默认）**：完整 schema 不进请求的 `tools` 字段，只在系统提示的词法段列一行名字 + 从 `inputSchema` 自动生成的精简参数签名（如 `search(query:string*, limit:int)`）。省 token、不破坏提示缓存；模型按名字调用，参数不对时由 server 报错回填。
- **`direct`**：完整 schema 进 `tools` 字段。适合工具少（≤8 个）或参数复杂的 server。

MCP 工具与内建工具一样受 scope 控制（记忆整理和折叠任务不能调用）。工具描述会被清洗（去控制字符、压空白、截断），因为它是数据、不是指令。

## 5. 安全模型

- 配置一个 stdio 命令 = 你明确信任并执行了它。EdgeClaw 不捆绑、不安装 Node/Python/Docker；运行时由你自己备齐。
- 只读用户级配置，项目目录无法注入 MCP server。
- MCP server 的工具描述和返回值会进入模型上下文并发给 API provider——给 server 的可见性等同于给它读你对话的能力。
- HTTP 的 `headers` 可能含密钥：mcp.json 权限 0600，日志和 `/mcp` 面板不显示密钥值。

## 6. 沙箱与 stdio 的路径要求

Landlock 只授予白名单路径 `EXECUTE` 权限。白名单 = 系统目录 + **当前 HOME**（配置加载时解析）。因此：

- 装在 HOME 下的 `node`/`npx`/`python`（最常见）开箱即用；
- 装在 HOME 之外（如 `/opt/node`、`/srv/tools`），或为了隔离测试把 `HOME` 换成了别的目录，原来的运行时路径就不在白名单里了——stdio server 起不来，日志里出现 `sh: 1: node: Permission denied`。

修法：把可执行文件和依赖库目录加入 `sandbox.ro_paths`，脚本目录加入 `sandbox.rw_paths`（用 `/sandbox add-ro` / `add-rw` 或 config.json 的 `sandbox` 段）。这是白名单在正常工作，不是 bug。

## 7. 故障排查

| 现象 | 原因与处理 |
|---|---|
| `/mcp` 显示 FAILED，日志 `Permission denied` | 第 6 节的路径白名单问题 |
| 日志 `environment variable 'X' is not set` | mcp.json 里的 `$X` 没定义；设置环境变量或删掉该引用 |
| 日志 `Invalid passphrase` / 启动失败 | config.json 用了别的 master key；用 `EDGECLAW_MASTER_KEY` 匹配原来的 key，或重新初始化 |
| HTTP server 连不上内网 `http://` 地址 | 已支持远端明文；确认地址端口对（不写端口默认 80），并注意凭据会明文传输 |
| 工具变化后模型迟迟看不到 | 检查 GET SSE 是否连上（日志/`mcp` 面板）；最多等一个 60s 轮询周期 |
| stdio server 起不来但没报错 | 看日志里 `mcp stdio stderr:` 行； server 自己的 stderr 会被记录 |
| 想临时完全关闭 MCP | `--no-mcp` 或 config.json 的 `mcp.enabled: false` |

## 8. 已知限制

- stdio 的取消是 best-effort：不能打断已经开始的执行步骤，取消后忽略迟到结果。
- 项目级 mcp.json 不支持；要等 EdgeClaw 引入 project trust (`/trust`) 后再作为其消费方接入。
- 60s 周期性 `tools/list` 只用来兜底没有 push 通道的 server：返回的工具集**与上次完全一致时不做任何事**（不重新注册、不往会话里追加变更通知）。工具集变了才重新注册并给每个已加载的 group 追加一条通知（同一 group 的多个 task 只通知一次）。
- 远端 `http://` 是明文：`headers` 里的 `Authorization` 等字段会在网络上裸传，EdgeClaw 只对非 loopback 主机打一条 warning，不做阻止——写 `http://` 就是明确要明文（内网服务常常没有证书）。这条 warning 按**主机**去重（每次进程启动后每个 host 一条），MCP 每次工具调用一个 POST，不会把日志刷满。https→http 的重定向降级仍会被拒绝。
