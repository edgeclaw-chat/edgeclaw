# Session Tab 与统一 Keymap 设计稿

> 状态：**已实施并推送**（对应 m496 两条 TODO；分支 feat/session-tabs-keymap，未开 PR）
> 目标读者：改 `src/tui`（tab 条 / 按键分派）、`src/kernel/session`（schema / session 生命周期）、`src/shell`（命令）的人
> 约定：先出设计再实施（m88-I 做全不做 MVP）；确认后才动代码。

---

## 0. 已定决策（用户拍板）

| # | 决策 | 取值 |
|---|---|---|
| 1 | tab 位置 | 主区**顶部**（chat 之上、input 之前） |
| 2 | keymap | **可配置，落 DB 表** |
| 3 | tab 操作 | 鼠标 + 快捷键都走**现有命令**（switch / open / close / new） |
| 4 | keymap 范围 | **都统一到 keymap**（含 EdcInput 内部的输入类按键，统一登记/分发） |
| 5 | tab 集合 | **只显示已打开的 session**；close 掉的关闭 tab（数据保留，可重新 open） |
| 6 | switch 语义（B 方案） | 仅在 open 集合里切；**找不到则查 DB，若存在但未打开则自动 open 再切**；DB 里也没有才报 `Session not found` |

### 三个推荐值（用户已拍板）

- **R1 `is_open` 默认值（已定）**：迁移时**只把当前 active 的 session 设为打开**，其余老 session `is_open=0`（数据保留、不显示为 tab，可用 `/session open` 或 B 方案 switch 重新打开）。新建 session 默认打开。
- **R2 恢复默认 keymap（已定）**：提供 `/keymap reset`，恢复代码默认表（完整方案，符合做全不做 MVP）。
- **R3 chord 编码（已定：vim 风格）**：采用 vim 的尖括号记法 `<C-PageDown>`、`<A-1>`、`<Esc>`、`<CR>`、`<Tab>`（对齐 vim 的 termcap 归一化 + mode 分表 + noremap 思想，`<Leader>` 命名空间留作用户自定义前缀）；`Normalize(event)` 负责把终端原始字节（CSI-u / modifyOtherKeys / 普通 ESC，m419）翻译成规范键名。可打印字符不查表。

---

## 1. 现状核实（决定设计走向的硬约束）

1. **`switch` 只在内存数组里找**：`edc_session_manager_find/switch/index_of` 全部遍历 `sm->sessions[]`，按 name/id 匹配。这个数组就是当前加载的 session 集合。
2. **`sessions.is_active` 已被占用**：唯一索引 `sessions_one_active` 表示「当前显示的 session」= tab 焦点，不是 tab 存在性。tab 集合需要独立维度。
3. **没有「关 tab 留数据」**：`edc_session_manager_load()` 启动时把 DB 里**所有** session 加载成 tab；`/session remove` 直接 `DELETE FROM sessions` + FK CASCADE 连消息一起删。
4. **DB schema v22**，迁移是 registry 式（`edc_state_migrate.h`：先备份+quick_check、一步一事务、step 内执行、verify 兜底、失败回滚）。加表/加列要写 `step_vN_to_N+1`、更新 `EDC_SCHEMA_SQL` 与 `EDC_EXPECTED_TABLES`。
5. **前端拿不到 session 列表**：`IAppFacade`/`edc_api.h` 有 model catalog、命令表、prompts 的投影，唯独没有 session；`SessionModel` 只存 displayed id/workdir。kernel 的 int64 session id 在前端显示为 `edc_id_str()` = `"s<id>"`。
6. **切换链路已完整存在**：`/session switch` → kernel 改 `active_index` → `cmd_notify_if_active_session_changed` → `edc_channel_notify_active_session` 发 reason=`active` 的 tree-changed → `ChannelDispatcher::OnTreeChanged` → `host.LoadSessionTranscript(id)` → `SessionModel::Reset(id)`。**tab 切换复用这条链路，不另起状态。**
7. **按键争抢密集**：`EdcInput` 独占方向键/Home/End/Backspace/Delete/Insert（含左右键跳过已接受 mention）；窗口层独占 Alt+Enter、补全 popup 的 Tab/↑↓/Enter/Esc、Esc=停任务、Enter=提交、历史视图 Esc、Ctrl+C 双击退出；裸 Tab 已被补全绑定，Alt+数字/Alt+Tab 可能被终端/WM 吞。
8. **布局接缝**：`main_area_ = Renderer(container_, …)`，`container_ = Vertical({chat_router_, input_})`，`status_bar_` 在 `RenderMain()` 里。tab 条作为 container 之上新增一行，**不进焦点链**（保住 m232 caret 恢复）。
9. **m155**：Widget 基类迁移已叫停；tab 条是新组件，不牵扯该迁移。

---

## 2. Part A — 统一 Keymap

### 2.1 DB schema（v23 → v24）

两个独立迁移步骤，各自 step+verify，便于独立回滚：

- **v23：session tab** — `ALTER TABLE sessions ADD COLUMN is_open INTEGER NOT NULL DEFAULT 0`（R1：老行默认关闭）；加列后执行 `UPDATE sessions SET is_open=1 WHERE is_active=1`，**只把当前 active 的 session 设为打开**。`verify_v23` 断言：该列存在，且打开的 session 恰好是 active 的那一个（恰好 1 行 `is_open=1`）。
- **v24：keymap** — 建表并 seed 默认值：

```sql
CREATE TABLE keybindings (
  action_id   TEXT PRIMARY KEY,               -- 稳定 action 标识，如 "session.next"
  chord       TEXT NOT NULL,                  -- 规范化按键串
  scope       TEXT NOT NULL DEFAULT 'normal', -- normal | palette | history | modal
  enabled     INTEGER NOT NULL DEFAULT 1,
  is_default  INTEGER NOT NULL DEFAULT 1      -- /keymap reset 用
);
CREATE UNIQUE INDEX keybindings_scope_chord ON keybindings(scope, chord);
```

- `UNIQUE(scope, chord)` 在 DB 层兜底「同作用域一键 Only 一个 action」。同一 chord 在**不同** scope 绑不同 action 是设计意图（例：Esc 在 palette=关闭补全、normal=停任务、history=退出），不算冲突。
- `EDC_DB_VERSION` 22 → 24；`EDC_EXPECTED_TABLES` 增加 `"keybindings"`；`EDC_SCHEMA_SQL` 同步加 `sessions.is_open` 与 `keybindings` 定义（全新库用）。
- store CRUD（照 `edc_state_store_job_*` 风格）：`edc_state_store_keybinding_list/add/update/delete/reset_defaults`。

### 2.2 Action 抽象与默认表（C++）

- 稳定 action id（`enum class`/字符串常量），**覆盖全部窗口级动作 + 输入类动作**：
  - 窗口级：`submit`、`stop_task`、`help`、`session.next`、`session.prev`、`session.jump_1..9`、`session.new`、`session.close`、`shell_toggle`
  - 输入类（转发给 EdcInput 语义方法）：`input.backspace`、`input.delete`、`input.left/right`、`input.up/down`（history recall）、`input.home/end`、`input.newline`（Alt+Enter）、`input.token_skip`（命中已接受 mention 时整块跳）
  - scope 内：`palette.up/down/accept/pick/close`、`history.exit`
  - `modal` scope 仅登记展示，实际按键由 dialog 自己处理。
- 默认表在**代码里**定义（id + 默认 chord + scope + help 文本）；DB 只覆盖 chord/enabled。`scope=modal` 与「未改动的默认项」不落行或落 `is_default=1`，`reset` 时据此恢复。
- `class Keymap`：读 DB 覆盖 → 构建 `scope → (chord → action)` 映射；`Resolve(event, scope) → ActionId | 未绑定`；`Normalize(event) → chord`（R3）；`Describe()` 生成帮助文本（单一来源，避免再手写一份快捷说明）。

### 2.3 分派收口（`TUIWindow::OnEvent`）

新的处理顺序（关键：**可打印字符不查表**）：

1. `kFocusIn`（CSI I）、paste marker(`ESC[200~`/`201~`) → 现有逻辑，系统事件不走 keymap。
2. modal 打开 → dialog 自己 `OnEvent`（keymap 只登记展示）。
3. `event.is_character()` → 直接给 `input_->OnEvent`（每个字母查表是浪费且无意义）。
4. 其余按键 → 由 `inputMode()` + `command_palette_.open()` 判定 scope → `keymap.Resolve`：
   - 命中窗口级 action → 就地执行（切 tab、停任务、帮助…）；
   - 命中输入类 action → 转发到 `EdcInput` 对应语义方法（`HandleHome()` 等），**不改变 EdcInput 内部逻辑**，只换触发源；
   - 未命中 → 走原有 `split_->OnEvent` fallback。
5. 冲突自检：注册时 `scope+chord` 重复则启动期断言/日志（DB UNIQUE 是第二道防线）。

### 2.4 配置命令

- `/keymap list [scope]`：列出 action / 当前 chord / 默认值 / enabled。
- `/keymap set <action> <chord> [scope]`：校验 chord 合法且该 scope 内未被占用 → 写 DB → 立即生效（keymap 热重载）。
- `/keymap unset <action>`：恢复该 action 到默认 chord。
- `/keymap reset`（R2）：`reset_defaults`，回到代码默认表。

---

## 3. Part B — Session Tab

### 3.1 is_open 与加载

- `sessions.is_open`（v23）：0 = 关闭 tab 但**保留数据**；1 = 打开。
- `edc_session_manager_load()` 只把 `is_open=1` 的行 `edc_session_new` 成 tab；`is_active` 仍决定当前 tab。
- 全部 tab 被关闭时兜底保留至少一个 open（与「最后一个 session 不可 remove」一致）。

### 3.2 命令语义（含 B 方案）

| 命令 | 行为 | tab 影响 | 数据 |
|---|---|---|---|
| `/session switch <name>` | 在 open 集合切；**找不到 → 查 DB → 存在但未打开则自动 open 再切**；仍找不到报 `Session not found` | 可能 +1（自动 open） | 保留 |
| `/session open <name>` | 打开一个已存在但未打开的 session | +1 | 保留 |
| `/session close [name]` | 关闭 tab（默认当前），保留数据；关当前则切到另一个 open 的 | −1 | **保留** |
| `/session remove <name>` | 物理删除（现有行为） | −1 | 删除（CASCADE） |
| `/session new [name] <dir>` | 新建并打开（现有行为） | +1 | 新建 |

实现要点：`switch` 的 B 方案 = 在 `edc_commands_handle_session_switch` 里，`edc_session_manager_find` 失败后调用新增的 `edc_session_manager_open(name_or_id)`（查 DB → 加回内存数组 → `is_open=1`），再走原切换逻辑。open/close/remove/rename 后都要触发前端 tab 列表刷新（见 3.3）。

### 3.3 前端投影与刷新通知

- `IAppFacade`/`edc_api.h` 增加只读投影 `SessionTab{id, name, active}` + `SessionTabs(out)`；底层走新增 `edc_state_store_list_open_sessions()`（只读 `is_open=1`）。id 用 `edc_id_str()` 的 `"s<id>"` 形态，与现有 displayed id 对齐。
- **新增通知 reason**：`tree-changed` 增加 `reason="sessions"`（open/close/remove/rename/new 后发），`ChannelDispatcher` 收到后让 host 刷新 tab 列表；`reason="active"` 仍是切换显示用。这样关/开非当前 tab 时前端也能更新。
- `SessionModel` 从「只有 displayed id/workdir」扩为持有 tab 列表 + displayed id；`Reset(id)` 语义不变。

### 3.4 UI 与快捷键

- 顶部 tab 条：`Vertical({tab_bar_, chat_router_, input_})`；`tab_bar_` 是轻量 `Component`/Renderer，用 `reflect(box)` 记录每个 tab 的命中区域以支持鼠标点击（m153），**不进 container 焦点链**（m232 caret 安全）。
- 每 tab 显示 name（为空回退短 id），active 用调色板高亮；窄屏横向截断/省略；每个 tab 带关闭标记。
- 鼠标点击 tab → 发 `/session switch <name>`；点关闭标记 → `/session close <name>`（都走现有命令，符合决策 3）。
- 快捷键（全部经 keymap）：`session.next/prev` 在 open 集合内循环、`session.jump_1..9`、`session.new`、`session.close`。

---

## 4. 数据流：切换链路复用（不新造状态）

```
快捷键/点击/命令  →  /session switch <name>  (B 方案含自动 open)
   → kernel 改 active_index (+ is_open 行更新)
   → cmd_notify_if_active_session_changed
   → edc_channel_notify_active_session (reason="active")
   → ChannelDispatcher::OnTreeChanged → host.LoadSessionTranscript(id)
   → SessionModel::Reset(id) + ChatModel 换页 + 拉新树
```

open/close/remove/rename 另发 `reason="sessions"` → 前端只刷新 tab 条，不动 chat。

---

## 5. 测试计划（m88 约定 B：每处配能红的回归测试）

- **迁移**：v22→v23→v24（backup/quick_check/事务回滚/verify/幂等）、老库升级不丢数据、`is_open` 只开 active 那一个（R1）、keybindings seed 完整。
- **session 语义**：`load()` 只加载 open 的；close 保留数据且重新 open 可恢复；B 方案 switch 自动 open；最后一个 tab 不可关；open/close 发 `reason="sessions"`。
- **keymap**：DB 覆盖优先级、scope 解析、UNIQUE 冲突、`Normalize` 对各终端编码（CSI-u/modifyOtherKeys/普通 ESC）、`Describe` 帮助文本、每个默认 action 可触发、`/keymap set/unset/reset`。
- **tab UI**：帧断言（渲染/高亮/窄屏截断/点击命中）、快捷键切换走现有通知、focus-in 后 caret 仍在（m232 回归）。
- 验证：迁移用 `edc_migrate_run_with` 注入合成 registry；帧断言照 m91/m153 方法（DisplayWidth、CellAt 读色、渲两遍取第三帧）；真二进制端到端看一帧（约定 C）。

---

## 6. 落地步骤与约定

1. **建分支**（约定 D：不在 master 直接提交）：`feat/session-tabs-keymap`。
2. schema + 迁移（v23/v24）+ store CRUD + 测试，先绿。
3. kernel session 生命周期（is_open / open / close / B-scheme switch）+ 通知 reason + 测试。
4. keymap 层（action 表 / Normalize / Resolve / 分派收口）+ 配置命令 + 测试。
5. 前端投影 + SessionModel + tab 条 UI + 快捷键 + 帧断言 + 真二进制看帧。
6. 全量测试 + ASan/覆盖率（约定 H：追平 Codecov 才停）。
7. **commit + push 后停下**（约定 A：不自动开 PR；约定 F：feature 分支用完即删，须先确认已合并）。

---

## 7. 风险与不做的事

- **caret/焦点**：tab 条不进焦点链；窗口级按键处理位于 modal 判断之后，不能抢走输入框焦点（m232 已有回归测试守着）。
- **按键兼容**：CSI-u / modifyOtherKeys 归一化是重点风险，需在多种终端编码下测；拿不准的 chord 宁可不绑，不猜测。
- **DB 线程**：store 走既有 actor/EXCLUSIVE 单线程真相（m196），keymap 热重载与 session 投影都经 actor，不在 UI 线程直接读 sqlite。
- **不做**：不改 kernel 的 active/switch 核心语义（只加 open 维度）；不迁 Widget 基类（m155 已叫停）；不做独立右键菜单；不把 tab 做成可拖拽排序。

---

## 8. 状态

- 决策 1–6 与 R1 / R2 / R3 均已拍板确认（见第 0 节）。
- R3 采用 vim 风格尖括号记法；R1 迁移只打开当前 active session。
- **Phase 4 架构补充（用户拍板 A 方案）**：tab 列表跨线程走 actor 请求-响应（同 task snapshot），
  **不用**设计稿 §3.3 的同步投影 `SessionTabs(out)`——那违反 `edc_state_store.h` 的
  「only the scheduler actor thread touches the store」硬约束。新增 channel 消息类型
  `SESSION_TABS`：AppFacade 请求 → scheduler 在 actor 线程读 `list_open_sessions()` 并序列化 →
  回传 → dispatcher 更新 SessionModel 的 tab 列表。
- Phase 3 的「分派收口」并入 Phase 4，与 tab UI / 快捷键一起接线验证。

### 实施结果（已推送 commits）

| 提交 | 内容 |
|---|---|
| `8e46fbb` | v23 is_open + open/close/B-scheme switch + 迁移/测试 |
| `35a1be9` | v24 keybindings 表 + CRUD + seed + 测试 |
| `0716872` | keymap 核心（chord 归一化 / Resolve / Describe）+ 测试 |
| `bdb287e` | SESSION_TABS actor 请求-响应全链路 + 测试 |
| `a79da1e` | /keymap list\|set\|unset\|reset 命令 + 测试 |
| `06c3c6d` | 顶部 tab 条 + keymap 分派收口 + 帧断言 |

验证：全量 202/203（唯一失败 test_chat_bubbles 是 virtiofs TMPDIR 环境问题，TMPDIR=/tmp 单跑通过）；
改动相关 7 个目标 ASan 7/7；portability/notices 检查通过。

**覆盖边界（诚实记录）**：快捷键 → 命令**发送**那条路径由 keymap 的 Resolve 单测 + tab 帧断言 +
全量 TUI 回归间接覆盖，**没有** actor 级直接捕获发出的 `/session switch` 命令；鼠标点击 tab 切换
尚未实现（当前只有快捷键切换），与设计稿 §3.4 的鼠标入口有差距——作为后续项。
