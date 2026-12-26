# Lua 插件运行时设计稿

> 状态：**设计中（骨架已落 `plugin` 分支 @ `1609887`）**
> 目标读者：改 `src/lua`、`MODULE.bazel`、`src/actor`、`src/tui` 的人
> 约定：先出设计再实施（m88-I 做全不做 MVP）；确认后才动代码。
> **范围说明**：第 0~5 节是总体架构与边界；第 6 节是 **v1.0**（kernel/runner 侧，每个插件一个独立 Lua state，只做动态注册 tool）；第 7 节是 **v1.1**（新增 TUI 侧独立 Lua state，可注册新 command、写 TUI 插件，例如文件 explorer）。两版都不做沙箱；v1.0 不触碰 TUI。

---

## 0. 已定决策（用户拍板）

| # | 决策 | 取值 |
|---|---|---|
| 1 | 解释器 | PUC Lua 5.4（BCR `lua` 5.4.6），**纯 C 静态链进单二进制**；不用 LuaJIT（无 RISC-V、不需要 FFI） |
| 2 | `lua_State` 数量 | **v1.0 每个插件一个**（kernel/runner 侧，只做动态注册 tool，互不污染 `_G`）；**v1.1 起另有 TUI 侧独立 state**（注册新 command / 写 TUI 插件），各绑各自线程，互不共享 |
| 3 | Lua ↔ C 互调 | **同侧直接互调**：标准 `lua_pushcfunction` / `lua_getglobal` + `lua_pcall`，不包消息层 |
| 4 | 跨线程/跨侧通信 | **复用 kernel 既有机制**（`PostEvent` / `uv_async_send` + 既有事件链），这是 kernel 自己的职责 |
| 5 | Lua 专属消息结构 | **不要** `struct edc_lua_bridge_msg` 之类的信封；Lua 层不新增通信协议 |
| 6 | `src/lua` 内分工 | v1.0 由 `edc_lua_runtime.c` / `edc_lua_plugin.c` / `edc_lua_tool.c` 封装全部 Lua 细节（含后续沙箱）；v1.1 的 `edc_lua_ui_*.c` 只是 TUI 侧向本侧 state 注册 C 函数的绑定层 |
| 7 | v1.0 插件契约（2026-12-25 修订） | **不要 Lua 侧 `edc.register_tool`**。插件提供四个固定全局 Lua 函数 `get_tool_name` / `get_tool_desc` / `get_tool_params` / `tool_exec_fn`，由 `src/lua` 内的 C 侧主动调用并注册 tool；`get_tool_params()` 返回 **JSON Schema 字符串**，C 侧解析成 `struct edc_tool_param` 链表，复用 toolbox 既有 schema 生成/参数校验 |
| 8 | Lua 逻辑封装边界（2026-12-25 修订） | 所有 Lua 相关细节封在 `src/lua` 内；`src/app` 只传 `edc_toolbox *` 和插件目录，调用 `edc_lua_plugins_load` / `edc_lua_plugins_free` 两个入口，不出现任何 `lua_*`、`edc_tool_new`、`edc_toolbox_register` 或插件文件遍历 |

### 决策 3/4/5 的边界一句话

> **两个 `lua_State` 各自内嵌在 TUI 和 kernel 里，只直接互调本侧 C 函数；跨线程通信完全复用 kernel 既有机制，Lua 层不新增任何消息结构。**

---

## 1. 现状核实（决定设计走向的硬约束）

1. **只有一个 actor runner OS 线程**：`src/actor/edc_actor.c:78` 只调用一次 `uv_thread_create`，scheduler / channel / llm / toolbox 四个 actor 共用这条 runner 线程，靠 mailbox + `uv_async_send(&actor->wakeup)`（同文件 `:95`、`:227`）编组。不存在独立的 "kernel 线程"。
2. **kernel ↔ TUI 通信已存在**：TUI 侧的请求经 `PostEvent` 投递到 actor runner，kernel 的变化经既有事件/通知链回到 TUI。任何 Lua 触发的跨侧动作只复用这条路径，不另起协议。
3. **TUI 是 C++/FTXUI**：`ComponentBase::Render()` 非 virtual、只有 `OnRender()` virtual（m153）；measure/draw 必须同 Node 树（m116）；`Reflect` 写 `Box&` 防 UAF（m142）；模态框不是 container 的子节点（m96）；异步回包须 `PostEvent`/`RequestFrame`（m99/m232）。因此 TUI 给 Lua 的 API 必须是**句柄式**，不能把 `ftxui::Element`（`shared_ptr<Node>`）裸暴露给脚本。
4. **单二进制发布矩阵含 musl 静态**（RISC-V 仅 musl 静态，README:258-270）：`dlopen` 基本不可用；PUC Lua 5.4 纯 C 静态链接，全平台一致，无 ABI 边界。
5. **BCR `lua` 5.4.6 的 Linux linkopts 是 `-ldl`**，但 Lua 5.4 不使用 `dlopen`，实际缺 `-lm`（`pow`/`floor`/`fmod`/`sin` 等）。用 `single_version_override` + `patches/lua-link-m.patch` 把 `-ldl` 改为 `-lm`，`@lua//:lua`、`@lua//:luac` 及 musl 静态链接均正常。
6. **`docs/limitations.md:23` 的非目标原文**：`TypeScript / embedded-JS extension runtime | Incompatible with a self-contained binary`。静态嵌入 Lua 不违背其技术理由（无外部 runtime），但属于新产品决策，落地时需同步更新该文件。
7. **tree-sitter-lua 只是语法解析器**，不是运行时；实际解释器依赖是 `@lua//:liblua`。

---

## 2. 架构分层

```
TUI 线程                              唯一 actor runner 线程
┌──────────────────────────┐          ┌────────────────────────────────┐
│ lua_State (TUI, v1.1)    │          │ lua_State × N (v1.0 每插件一个) │
│   ↕ 直接互调              │          │   ↕ 直接互调（src/lua 封装）    │
│ TUI 侧 C 函数绑定         │          │ src/lua → struct edc_toolbox    │
│ (edc_lua_ui_*.c)         │          │ (edc_lua_runtime/plugin/tool)  │
└────────────┬─────────────┘          └────────────┬───────────────────┘
             │                                     │
             │  TUI ↔ kernel 既有通信路径            │
             └──────────── PostEvent / 事件链 ───────┘
                    （kernel 自己的职责，非 Lua 层）
```

### 2.1 同侧互调（零中间层）

- **Lua → C**：`lua_pushcfunction(L, c_fn); lua_setglobal(L, "name")`（或注册进 `edc` 表），脚本里直接调用。
- **C → Lua**：`lua_getglobal(L, "fn")` → `lua_push*` 参数 → `lua_pcall(L, nargs, nresults, 0)` → 读栈上返回值 → `lua_pop` 保持栈平衡。
- 参考可运行示例：`tests/test_c_lua_interp.c`（`bazel build //tests:test_c_lua_interp && ./bazel-bin/tests/test_c_lua_interp`）。它内嵌脚本经 `luaL_dostring` 执行，注册 `c_add` 为 `add()`，调脚本里的 `compute(10, 3)`，读全局变量 `greeting`；单二进制即可验证 C API 双向互调。

### 2.2 跨侧通信（不经过 Lua 层）

- TUI Lua 需要触发 kernel 动作时：调 TUI 侧注册的 C 函数 → 该 C 函数按既有方式 `PostEvent` 到 actor runner；结果沿既有事件链回到 TUI。
- kernel Lua 需要影响 UI 时：调 kernel 侧注册的 C 函数 → kernel 按既有事件链通知 TUI。
- kernel Lua **只跟 kernel 打交道**，不持有 TUI 指针、不直接向 TUI 投递 Lua 专属消息。
- 两个 state 不共享 `_G`/栈/闭包，跨 state 函数调用没有意义；需要跨侧协作时按上面的既有路径传数据。

### 2.3 栈平衡约定

Lua C API 的栈是 C ↔ Lua 数据交换通道，遵循手册 `[-o, +p, x]` 标记：
- `lua_push*` / `lua_getglobal`：`+1`，除非后面有消费型 API（`lua_setglobal` 的 `-1`、`lua_pcall` 的 `-(nargs+1)`），否则由调用方 `lua_pop`。
- `lua_to*` / `lua_is*` / `luaL_check*`：`0`，只读不弹。
- 一段独立操作前后用 `lua_gettop` / `lua_settop(L, top)` 兜底还原。

---

## 3. 文件职责与当前骨架

`src/lua/` 目标文件布局（v1.0 先做前三项，v1.1 加后两项）：

| 文件 | 职责 |
|---|---|
| `edc_lua_runtime.h/.c` | v1.0 对外仅暴露 `edc_lua_plugins_load` / `edc_lua_plugins_free` 两个入口；内部管理插件 state 容器（含目录扫描、排序、生命周期） |
| `edc_lua_plugin.c` | 单插件加载：建 state、`luaL_openlibs`、执行脚本、调用四个契约函数、翻译参数声明、构造 `struct edc_tool` 并 `edc_toolbox_register` |
| `edc_lua_tool.c` | `lua_tool_exec` 执行桥（`cJSON *args` → Lua table、调 `tool_exec_fn`、返回值转字符串）+ `lua_tool_priv_free` |
| `edc_lua_ui_state.c` / `edc_lua_ui_cmd.c` / `edc_lua_ui_view.c` | v1.1 TUI 侧 state、命令注册、句柄式 UI API（当前尚未创建） |

`src/lua/BUILD` 的 `cc_library(name = "lua_runtime")` 依赖 `@lua//:liblua`、`//src/common:common`、`//src/toolbox:toolbox`、`@cjson`、`@libuv`、`@log.c`、`@sds`，`linkstatic = True`。`src/lua` **不依赖 `//src/app`**（避免与 `src/app → src/lua` 形成依赖环）。

> 注意：当前工作区有拼写错误的骨架 `src/lua/edc_lua_runmtime.c/.h`（`luaL_newstate` 判空后未 `return`、未返回值、缺 `return`），且 `src/lua/BUILD` 仍指向已删除的 `edc_lua_runtime.c/.h`；实施 v1.0 时需一并修正。`struct edc_lua_bridge_msg` 按决策 5 判定多余，不应引入；旧的 `edc_lua_logic.c`/`edc_lua_ui.c` 空壳在 v1.0 不编入 BUILD。

---

## 4. 安全与资源边界（后续实施阶段）

1. **沙箱**：禁 `io`、`os.execute`、裸 `require`、`ffi`、`debug`；用受控 `package.preload` 提供白名单模块。
2. **资源上限**：`lua_sethook` 指令计数 + 内存上限，防止死循环/内存耗尽。
3. **API 面草案**：v1.0 走固定全局函数契约 `get_tool_name` / `get_tool_desc` / `get_tool_params` / `tool_exec_fn`（见第 6 节），**不在 Lua 侧设 `edc.register_tool` 绑定**；v1.1 起 TUI 侧可加 `edc.register_command` / `on(event)` / `state` / `log`，以及句柄式 `edc.ui`（`set_status` / `widget` / `bubble` / `dialog`），不暴露 FTXUI 原生对象。
4. **插件目录**：`~/.edgeclaw/plugins/*.lua`（全局受信任）；项目级须等 `/trust`（m410）。

---

## 5. 明确不做

- **不为 Lua 单造跨线程/跨 state 的消息结构或事件系统**（`edc_lua_bridge_msg` 之类）：kernel ↔ TUI 通信是 kernel 既有职责。
- **不把 Lua state 暴露给多线程共享**：每个 `lua_State` 只由其绑定的那条线程访问。
- **不把 FTXUI `Element`/`Component` 裸对象交给 Lua**。
- **不用 LuaJIT / dlopen 插件**：破坏单二进制与 musl 静态矩阵。

---

## 6. 实施步骤 — v1.0：动态注册 tool

v1.0 只做一件事：**启动时按约定加载 Lua 插件，把插件提供的 tool 注册进 `edc_toolbox`，让模型可以调用**。不碰 TUI、不改 config、不改外观、不做沙箱、不做热重载。

核心边界（2026-12-25 修订）：

- **注册方向反过来**：不是 Lua 调 `edc.register_tool(...)`，而是 C 侧规定插件契约（固定的全局 Lua 函数），由 `src/lua` 主动调用这些函数并注册 tool。
- **所有 Lua 逻辑包在 `src/lua` 内**：目录扫描、state 创建/销毁、`luaL_openlibs`、脚本加载、契约函数调用、参数声明翻译、构造 `struct edc_tool`、执行桥全在 `src/lua`；`src/app` 只调用两个入口并传 `toolbox` 与插件目录，**不出现任何 `lua_*`、`edc_tool_new`、`edc_toolbox_register` 或插件文件遍历**。
- **参数声明复用 toolbox 既有机制**：`get_tool_params()` 返回标准 JSON Schema 字符串（即 `edc_param_type_to_json()` 的输出格式），`src/lua` 用 `cJSON` 解析成 `struct edc_tool_param` 链表填入 `tool->params`，从而统一复用 `edc_tool_to_schema()` 生成模型可见 schema，以及 `edc_tool_validate_params()` 在调用前做运行时校验；不用 `raw_schema`。
- **异步执行（2026-12-25 修订）**：所有 Lua 插件**共用一个全局 Lua 执行线程**（每个插件仍各自持有一个 `lua_State`，`_G` 隔离）；runner 只把 job 投递到共享输入队列，`lua_tool_exec()` 立即返回不阻塞 toolbox actor；全局 Lua 线程依次执行 `lua_pcall`，结果经 `uv_async` 回到 runner 线程调用 `callback`。`edc_lua_runtime_init(runner_loop)` 在加载插件前启动该线程，`edc_lua_runtime_shutdown()` 在 runner join 后停止线程，随后逐个 `edc_lua_plugin_free()`。

```
唯一 actor runner 线程
┌──────────────────────────────────────────────────────┐
│ src/app：edc_lua_plugins_load(app->toolbox, dir)      │
│          edc_lua_plugins_free()                       │
└───────────────────────┬──────────────────────────────┘
                        │ 仅此两个入口
                        ▼
┌──────────────────────────────────────────────────────┐
│ src/lua（全部 Lua 细节在此模块内）                      │
│   每个插件一个 lua_State（互不污染 _G）                 │
│   lua_getglobal + lua_pcall 调四个契约函数：            │
│     get_tool_name / get_tool_desc /                   │
│     get_tool_params / tool_exec_fn                    │
│   JSON Schema 字符串 → struct edc_tool_param 链表       │
└───────────────────────┬──────────────────────────────┘
                        │ edc_toolbox_register（同线程）
                        ▼
     struct edc_toolbox（params + schema 生成 + 参数校验）
                        │ 既有 BC_ACTOR_MSG_TOOL_REQUEST → edc_toolbox_exec
                        ▼
        lua_tool_exec 调 tool_exec_fn，返回值作为工具输出
```

为什么不需要跨线程同步：v1.0 没有任何 TUI API 绑定，所有插件 state 只由 actor runner 线程访问，tool 注册和执行都在该线程（`BC_ACTOR_MSG_TOOL_REQUEST` → `edc_toolbox_actor.c:241` → `edc_toolbox_exec`），`src/lua` 只依赖 `struct edc_toolbox *`。

### 6.1 文件清单与职责（v1.0）

| 文件 | 职责 |
|---|---|
| `src/lua/edc_lua_runtime.h/.c` | 对外仅暴露两个入口；内部持有插件 state 列表，扫描并排序 `<plugins_dir>/*.lua`，统一释放 |
| `src/lua/edc_lua_plugin.c` | 单插件加载：建 state、`luaL_openlibs`（`lua_pcall` 保护）、执行脚本、调四个契约函数、把 `get_tool_params()` 返回的 JSON Schema 字符串解析成 `struct edc_tool_param` 链表、构造 `struct edc_tool` 并 `edc_toolbox_register` |
| `src/lua/edc_lua_tool.c` | `lua_tool_exec` 执行桥（`cJSON *args` → Lua table、调 `tool_exec_fn`、返回值转字符串）与 `lua_tool_priv_free` |
| `src/lua/edc_lua_ui.c`、`edc_lua_logic.c` | 当前空文件：v1.0 不编入 BUILD（v1.1 再用）；也可直接删除 |
| `src/lua/edc_lua_theme.c` | v1.0 **不创建**（外观改动不在 v1.0 范围） |

`src/lua/BUILD`：`srcs = ["edc_lua_runtime.c", "edc_lua_plugin.c", "edc_lua_tool.c"]`，`deps` 包含 `"//src/toolbox:toolbox"`。`src/lua` **不依赖 `//src/app`**（避免与 `src/app → src/lua` 形成依赖环）。

### 6.2 对外 API 与插件契约

**`src/lua/edc_lua_runtime.h`（v1.0 的全部对外面）**：

```c
struct edc_toolbox;

/* 扫描 plugins_dir 下 *.lua（按文件名排序），按契约加载并注册到 tb；
 * 单个插件失败只 log_warn 并跳过，不阻断启动。在 actor runner 线程调用。 */
int  edc_lua_plugins_load(struct edc_toolbox *tb, const char *plugins_dir);

/* 释放所有插件 state 与关联资源；必须在 runner 线程 join 之后调用。 */
void edc_lua_plugins_free(void);
```

返回注册成功的插件数（或 0/-1 风格，实现时定），不给 `src/app` 暴露任何 `lua_State` 或不透明句柄。

**插件契约**：一个 `.lua` 文件对应一个 tool（各自独立 `lua_State`，互不污染 `_G`），需定义四个固定全局函数：

```lua
-- ~/.edgeclaw/plugins/01_demo.lua（文件名不决定 tool 名）
function get_tool_name()
    return "lua_echo"
end

function get_tool_desc()
    return "Echo text back"
end

function get_tool_params()
    return [[{
        "type": "object",
        "properties": {
            "text":  { "type": "string", "description": "Text to echo" },
            "count": { "type": "integer", "description": "Repeat count", "minimum": 1, "maximum": 10 },
            "mode":  { "type": "string", "description": "Output mode", "enum": ["short", "long"] }
        },
        "required": ["text"]
    }]]
end

function tool_exec_fn(args)
    return "Lua says: " .. args.text
end
```

> 也可以把 JSON 放在全局变量（如 `TOOL_PARAMS = [[{...}]]`）再 `return TOOL_PARAMS`：C 侧只读取 `get_tool_params()` 返回的字符串，不关心是全局还是局部。

| 契约函数 | 返回值 | 用途 |
|---|---|---|
| `get_tool_name()` | string | `edc_tool_new()` 的 `name`；自报名字，不用文件名 stem |
| `get_tool_desc()` | string | `edc_tool_new()` 的 `desc` |
| `get_tool_params()` | JSON Schema 字符串 | `cJSON_Parse` → 递归翻译成 `struct edc_tool_param` 链表填入 `tool->params`，供 `edc_tool_to_schema()` 与 `edc_tool_validate_params()` 复用 |
| `tool_exec_fn(args)` | string（或 nil→空串） | `lua_tool_exec` 保护调用；`args` 是已通过 C 侧校验的 `cJSON *args` 转成的 Lua table |

**`get_tool_params()` 的 JSON 格式**（与 `edc_param_type_to_json()` / `src/toolbox/edc_param_types.h` 一一对应）：

- 顶层必须是 `{"type":"object", "properties": {...}, "required": [...]}`，`properties` 的每个键是参数名。
- 类型 `type` 支持 `"integer"`、`"string"`、`"boolean"`、`"array"`、`"object"`；公共字段 `description`。
- `"integer"`：`minimum` / `maximum`（缺省按 `INT64_MIN`/`INT64_MAX`）。
- `"string"`：`enum` 为字符串数组（缺省不限枚举）。
- `"array"`：`items` 为元素类型描述对象。
- `"object"`：`properties` 为「属性名 → 类型描述对象」，`required` 为该对象的必填属性名数组。
- 顶层 `required` 映射 `edc_tool_param_new(name, type, required)` 的 `required`。

**为什么解析成 `tool->params` 而不是直接用 `raw_schema`**：`edc_tool_validate_params()`（`src/toolbox/edc_toolbox.c:250`）只在 `tool->params` 非空时生效；`raw_schema` 工具（如 MCP）不经过这层运行时校验。把 JSON Schema 反解析成 `tool->params`，插件只需写标准 JSON Schema 字符串，就能与内置工具完全共用 schema 生成 + 参数校验。

**验收**：`get_tool_params()` 翻译出的 `tool->params` 能被 `edc_tool_to_schema()` 生成正确 OpenAI function schema；错误参数在 `edc_toolbox_exec()` 中被 `edc_tool_validate_params()` 拦下且不进入 `tool_exec_fn`；加载和调用后 `lua_gettop(L) == 0`。

### 6.3 `edc_lua_plugin.c`：单插件加载流程

1. **建 state**：`luaL_newstate()` 判空后直接失败返回（无错误信息可取，仅记录 OOM）；`luaL_openlibs` 用 `lua_pcall` 包裹，避免内部非保护 `lua_call` 失败导致 panic → abort：
   ```c
   static int edc_openlibs(lua_State *L) { luaL_openlibs(L); return 0; }
   lua_pushcfunction(L, edc_openlibs);
   if (lua_pcall(L, 0, 0, 0) != LUA_OK) { /* luaL_tolstring(L, -1, NULL) 记日志，lua_close(L)，跳过插件 */ }
   ```
2. **执行脚本**：`luaL_loadfilex(L, path, NULL)` + `lua_pcall(L, 0, 0, 0)`；错误用 `luaL_tolstring(L, -1, NULL)` 记录后 `lua_close(L)` 并跳过该插件。成功后 `lua_settop(L, 0)`。
3. **调用三个 getter**：对每个函数做 `lua_getglobal(L, fn)` → `lua_pcall(L, 0, 1, 0)`：
   - `get_tool_name` → `luaL_tolstring` 得 `name`（非空校验）
   - `get_tool_desc` → `luaL_tolstring` 得 `desc`
   - `get_tool_params` → 栈顶是 JSON Schema 字符串，`cJSON_Parse` 后按下节翻译成 `struct edc_tool_param` 链表（校验类型与字段名，失败跳过插件）
   - 每次调用后弹栈，保持栈平衡（用 `luaL_tolstring` 时记得多弹一个转换结果）。
4. **保存回调**：`lua_getglobal(L, "tool_exec_fn")` + `luaL_checktype(L, -1, LUA_TFUNCTION)`（用 `lua_isfunction` 预检避免 panic），`p->callback_ref = luaL_ref(L, LUA_REGISTRYINDEX)` 防 GC，引用从栈弹出。
5. **构造并注册**：
   ```c
   struct edc_tool *tool = edc_tool_new(name, desc, params, lua_tool_exec);
   tool->priv = p;                       /* p->L = L, p->callback_ref = ... */
   tool->priv_free_fn = lua_tool_priv_free;  /* 只做 luaL_unref + free，不 lua_close */
   edc_toolbox_register(tb, tool);
   ```
   同名冲突由 `edc_toolbox_register()`（`src/toolbox/edc_toolbox.c:171`）按既有逻辑替换旧 tool、更新 `tb->schemas` 并 `edc_tool_free(old)` → 触发旧 `priv_free_fn`。按文件名排序加载决定同名时的覆盖顺序。
6. **失败路径**：任一步校验失败都 `log_warn` + `lua_close(L)` + 跳过，不影响其它插件与启动；已构造但未注册的 `params` 要 `edc_tool_param_free` 释放。

**`get_tool_params()` → `struct edc_tool_param` 翻译**：`cJSON_Parse` 后用 `edc_lua_parse_params()` / `edc_lua_parse_type()` 递归读取 `type` / `description` / `minimum` / `maximum` / `enum` / `items` / `properties` / `required` 字段，分别调 `edc_param_int_type` / `edc_param_str_type` / `edc_param_bool_type` / `edc_param_array_type` / `edc_param_object_type` 与 `edc_tool_param_new`；遇到未知 `type`、非法 JSON 或字段类型不对就返回失败。递归深度限 16，schema 字符串上限 256KB。

**可见性说明**：新 turn 的 `task group` 会从 `tb->schemas` 见到新 tool；已存在的 group 需要照 MCP `edc_mcp_backfill_groups`（`src/toolbox/edc_mcp_registry.c:329`）调 `edc_toolset_note_change()` 才能立刻见到。v1.0 先接受"仅新 turn 生效"，代码里留 TODO。

### 6.4 `edc_lua_tool.c`：执行桥与生命周期

#### 6.4.1 数据结构

```c
struct lua_tool_priv {
    lua_State *L;        /* 所属 lua_State，生命周期由 src/lua 的插件容器管理 */
    int callback_ref;    /* tool_exec_fn 在 LUA_REGISTRYINDEX 中的引用 */
};
```

- `callback_ref` 用 `luaL_ref` 保存 Lua 函数防 GC；`edc_tool_free` 调 `priv_free_fn` 时 `luaL_unref` 释放。
- **`lua_State` 的所有权在 `src/lua` 的插件容器**，不在 `tool->priv`；`priv_free_fn` 不 `lua_close`，避免同名替换或工具卸载时关掉仍可能被引用的 state。

#### 6.4.2 执行桥 `lua_tool_exec()`

签名见 `src/toolbox/edc_tools.h`：
`void (*)(struct edc_toolbox_call_ctx *ctx, struct edc_tool *tool, cJSON *args, void (*callback)(ctx, sds, EdcError *))`

因为 `edc_toolbox_exec()` 已先做 `edc_tool_validate_params()`（见 6.2 与 `src/toolbox/edc_toolbox.c:250`），进入 `lua_tool_exec` 的 `args` 已通过校验。实现步骤（照 `edc_tools_todo_exec_async` 的写法）：

1. `int top = lua_gettop(L); struct lua_tool_priv *p = tool->priv;`
2. 把 `cJSON *args` 递归转成 Lua table 压栈（object→table、array→1-based table、string/number/bool、null→`nil`，递归限深 16）。
3. `lua_rawgeti(L, LUA_REGISTRYINDEX, p->callback_ref)` 压入 `tool_exec_fn`，`lua_insert(L, -2)` 把函数挪到参数下面。
4. `lua_pcall(L, 1, 1, 0)`（1 个参数 table，1 个返回值；nil 当空串）。
5. 成功：把 Lua 返回值转字符串（字符串/数字直接 `lua_tolstring`，table 做简单 JSON 序列化），`callback(ctx, sdsnew(result), NULL)`。
6. 失败：`const char *msg = luaL_tolstring(L, -1, NULL); EdcError *err = edc_error_new(EDC_ERR_FAILED, "%s", msg ? msg : "unknown error"); callback(ctx, NULL, err); lua_pop(L, 2);`（比 `lua_tostring` 更稳，兼容非字符串错误对象）。
7. `lua_settop(L, top)` 恢复栈平衡。

#### 6.4.3 卸载与安全底线

- `edc_toolbox_unregister(tb, name)` 已支持卸载；v1.0 不额外暴露 `edc.unregister_tool`。
- v1.0 插件视为受信任，不做沙箱；工具保持短小的同步纯计算，不在 Lua 里阻塞（唯一 actor runner 线程被全部 actor 共用）。

### 6.5 加载时机与生命周期（`src/app/edc_app.c`）

`src/app` 不持有 `lua_State`，不增加 `edc_lua_state_t *lua` 成员，也不做任何插件文件遍历或 tool 构造；只加两行调用：

1. `edc_app_new()`（`src/app/edc_app.c:461`）中，在 `app->toolbox` 创建之后、`edc_actor_runner_start(app->runner)`（`:582`）之前：
   ```c
   edc_lua_plugins_load(app->toolbox, plugins_dir);  /* plugins_dir 由 app 已有 edc_home 拼出 */
   ```
2. `edc_app_shutdown()`（`src/app/edc_app.c:660`）：必须在 `edc_actor_runner_free(app->runner)`（`:672`，会 join runner 线程）**之后**：
   ```c
   edc_lua_plugins_free();
   ```
   这样 tool exec 回调期间 runner 线程不会访问已销毁的 `lua_State`。

v1.0 不做运行时热重载；改插件重启生效。加载在 runner start 之前完成，之后只有 runner 线程通过 tool exec 调用 Lua，无并发访问 state。

### 6.6 BUILD 与依赖接线

- `src/lua/BUILD`：`srcs = ["edc_lua_runtime.c", "edc_lua_plugin.c", "edc_lua_tool.c"]`；`deps` 包含 `"//src/toolbox:toolbox"`。
- `src/app/BUILD`：`app` target 的 `deps` 加 `"//src/lua:lua_runtime"`。
- 依赖方向：`src/app → src/lua → src/toolbox`，`src/lua` 不依赖 `src/app`，无环。

### 6.7 v1.0 测试矩阵

| 测试 | 断言 |
|---|---|
| `tests/test_c_lua_interp.c`（已有） | C↔Lua 双向互调、`lua_gettop(L)==0` |
| `tests/test_lua_tool.c`（新增） | `edc_toolbox_find(tb, "lua_echo") != NULL`；`tb->schemas` 含 `lua_echo` 且 parameters 由 `tool->params` 生成；错误参数被 `edc_tool_validate_params` 拦下不进 `tool_exec_fn`；`edc_toolbox_exec` 输出 `Lua says: ...`；`lua_gettop(L)==0`；`edc_lua_plugins_free()` 后无泄漏 |
| 集成 | 放 `~/.edgeclaw/plugins/01_demo.lua` 启动 edgeclaw，让模型调用 `lua_echo`，检查输出 |

示例插件 `~/.edgeclaw/plugins/01_demo.lua` 见 6.2（四函数契约）。

---

## 7. 实施步骤 — v1.1：TUI 侧 Lua state（注册新 command + 写 TUI 插件）

v1.1 新增**第二个 `lua_State`**，只跑在 **TUI 线程**，拥有独立的全局 `edc` 表，用来：
1. 注册新的 `/command`（含补全提示）
2. 编写 TUI 插件（如文件 explorer：显示目录树、点开看 diff、从 sidebar task 链接跳 diff，即 m410/m496 的 UI TODO）

它与 v1.0 的 kernel 侧插件 Lua states **互不共享内存、互不调用对方函数**；需要触发 kernel 动作时，走 TUI 既有 `PostEvent` / `edc_app_send_user_message` / `edc_app_publish_bubble` 等路径（kernel 自己的职责，不新增 `bridge_msg`）。

### 7.1 接线点（已核实）

- **命令分派**：`edc_commands_handler()`（`src/shell/edc_commands.c:5122`）处理 `/` 输入，先 `edc_shell_handle_builtin`，再 `edc_commands_dispatch()`（`src/shell/edc_commands.c:5065`）遍历静态表 `k_commands[]`；找不到就回 `**Unknown command**`。
- **命令补全表**：`edc_commands_doc_count/doc_cmd/doc_brief`（`src/shell/edc_commands.c:485`）→ `edc_app_cmd_count/text/brief`（`src/app/edc_api.c:307`）→ `AppFacade::Commands()`（`src/tui/edc_app_facade.cpp:240`）→ `CommandPalette::SetSource()`（`src/tui/edc_command_palette.cpp:99`）。
- **TUI 入口**：`TUIWindow`（`src/tui/edc_tui_window.hpp:56`）继承 `ftxui::ComponentBase`、`control::IChannelHost`、`port::IUiDispatcher`（`Post`、`RequestFrame`）；`OnRender()`（`src/tui/edc_tui_window.cpp:1062`）每帧渲染；`app_` 是 `std::unique_ptr<port::AppFacade>`，在构造函数中创建（`src/tui/edc_tui_window.cpp:255`）。
- **文件/diff 地基**：`edc_fs_unified_diff`（`src/toolbox/edc_tools_fs.c`）、diff 语法高亮（`EDC_SYNTAX_DIFF_PLUS/MINUS`）、chat bubble 页面系统、`src/tui` sidebar；文件 explorer 的数据和 diff 视图都复用这些，不从 Lua 暴露 FTXUI 对象。

### 7.2 v1.1 文件与职责

| 文件 | 职责 |
|---|---|
| `src/lua/edc_lua_ui_state.c` / `.h` | TUI 侧 state 创建/销毁/加载插件；由 `TUIWindow` 持有（`std::unique_ptr<edc_lua_ui_state_t, Deleter>` 或简单封装） |
| `src/lua/edc_lua_ui_cmd.c` | `edc.register_command(name, brief, fn)`，把命令登记进 TUI 侧命令注册表 |
| `src/lua/edc_lua_ui_view.c` | 句柄式 TUI API（见 7.4），不暴露 `ftxui::Element`/`Component` 指针 |
| `src/tui/edc_lua_ui_bridge.cpp` / `.hpp`（C++ 适配层） | 把 `TUIWindow*` 包装成 C ABI 的 `edc_lua_ui_host`（`Post`、`RequestFrame`、当前 session/workdir、打开 diff 视图回调） |

> 注意 `src/lua` 是 C 库；C++ 的 TUI 侧只通过 C ABI `edc_lua_ui_host` 与它交互，C++ 适配层在 `src/tui` 里，不把 `<ftxui/...>` 头带进 `src/lua`。

### 7.3 注册新 command（最小闭环）

要支持 `/explorer` 这类插件命令，两处要改：

1. **命令注册表**（`src/shell/edc_commands.c`）：
   - 新增动态命令数组 `static struct { sds name, brief; } g_dynamic_cmds[]` + 注册/查询 API：
     `void edc_commands_register_dynamic(const char *name, const char *brief);`
     `bool edc_commands_find_dynamic(const char *name);`
   - `edc_commands_dispatch()` 在遍历 `k_commands[]` 后，如果没匹配，查动态表：命中则返回 `true` 并由 channel 回一句"已交给 UI 处理"或把请求转发到 UI。
   - **关键**：`edc_commands_doc_count/doc_cmd/doc_brief` 末尾追加 `g_dynamic_cmds[]`，这样 `CommandPalette` 自动出现新命令（无需改 `AppFacade::Commands()`）。
2. **TUI 侧拦截**：
   - 更干净的做法：TUI 在 `TUIWindow::OnEvent`（或 `edc_commands_handler` 入口前）查"TUI 侧 Lua 命令表"，命中就**不发给 kernel**，直接在 TUI 线程调 Lua 回调 `fn(args)`，并用 `app_->PublishBubble(...)` 或 `edc_app_send_user_message(...)` 回显/转交 kernel。
   - 因此 `edc.register_command` 应登记在 **TUI 侧 Lua state 自己的表**里；`g_dynamic_cmds[]` 只负责补全展示和一个"unknown/占位"兜底，真正执行在 TUI 侧。
   - 具体顺序：输入 `/explorer` → `TUIWindow::OnEvent` 先问 `edc_lua_ui_has_command("explorer")` → 命中则调 `edc_lua_ui_invoke_command("explorer", argv)` → Lua 回调返回后 `RequestFrame()`；未命中则走原有 `edc_commands_handler`。

### 7.4 TUI 插件 API（句柄式，面向文件 explorer）

Lua 侧可用 API（全部在 TUI 线程、由 `edc_lua_ui_host` 回调实现）：

```lua
edc.command("/explorer", "toggle file explorer", function(args)
    edc.ui.toggle_panel("explorer")
end)

-- 文件 explorer 插件大概这样：
edc.command("/explorer", "browse files and diffs", function(args)
    local files = edc.fs.list(edc.session.workdir())   -- host 提供受控只读目录枚举
    edc.ui.set_panel("explorer", {
        title = "Files",
        items = files,
        on_select = function(path)
            local diff = edc.fs.unified_diff(path)      -- 复用 edc_fs_unified_diff
            edc.ui.show_diff(path, diff)                -- host 打开现有 diff 视图
        end
    })
end)
```

C/C++ 适配层仅传文本和整数句柄，不传 FTXUI `Element`/`Component`：
- `set_panel(name, spec_json)` / `toggle_panel(name)`：TUI 侧维护一个插件面板注册表，在 `RenderMain()` 里按布局槽渲染（复用 `sidebar_` / `main_area_` 接缝，先不做焦点链改动）。
- `show_diff(path, diff_text)`：打开现有 diff 高亮视图（复用 diff 语法高亮）。
- `notify(text)`：`status_bar_` 提示 + `RequestFrame()`。
- `send_to_kernel(text)`：`app_->SendUserMessage(...)`（走既有 PostEvent）。

### 7.5 生命周期与加载

- `TUIWindow` 构造：`app_ = ...` 之后创建 `ui_lua_`：`edc_lua_ui_state_new(&host)`；加载 `<edc_home>/ui_plugins/*.lua`。
- `TUIWindow` 析构：`edc_lua_ui_state_free(ui_lua_)`（TUI 线程，无跨线程）。
- BUILD：`src/tui/BUILD` 的 `tui` target 加 `"//src/lua:lua_runtime"`；`src/lua/BUILD` 仍不依赖 `src/tui`，无环。

### 7.6 v1.1 验收

| 测试 | 断言 |
|---|---|
| `tests/test_lua_ui_cmd.c` | `edc_lua_ui_state` 注册 `/explorer` 后 `has_command("explorer")` 为真；`invoke_command` 命中 Lua 回调；回调里 `notify` 调到假 host 的 callback |
| `tests/test_lua_ui_panel.c` | `set_panel` 产生正确 `spec_json`；`toggle_panel` 改变面板可见性；`edc.ui` 不暴露原生指针 |
| 集成 | 放 `~/.edgeclaw/ui_plugins/explorer.lua`，启动后 `/explorer` 出现在命令补全列表；执行 `/explorer` 弹出目录树；点文件显示 unified diff；从 sidebar task 可跳到 diff |


---

## 8. 验证与状态

- `bazel build //tests:test_c_lua_interp` 通过；`./bazel-bin/tests/test_c_lua_interp` 输出：
  ```
  [Lua] add(10, 3) = 13
  compute(10, 3) = 109.00
  greeting = Hello from Lua!
  ```
- `bazel build //src/lua:lua_runtime` 在基准提交 `1609887` 上通过；当前工作区正在按第 6 节修订 `src/lua` 文件布局，`BUILD` 尚未同步，实施时需一并修正后再验证。
- 本稿对应 `plugin` 分支 @ `1609887`；`origin/dev` 与 `origin/master` 尚未包含 Lua 改动，未开 PR。
