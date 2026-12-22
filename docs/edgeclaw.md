# EdgeClaw — User Manual

## Overview

EdgeClaw is an interactive terminal AI assistant offering shell-like task management.
It supports multi-turn conversations, tool calling, and Unix-inspired process
control for orchestrating multiple parallel agent tasks.

This manual ships inside the binary: on startup EdgeClaw releases the manual chapters it
was built from into `$EDC_HOME/docs` (`~/.edgeclaw/docs` by default), and its system prompt
names `$EDC_HOME/docs/edgeclaw.md`, so the agent can read up on *how EdgeClaw itself is
used* without the source tree -- and without being pointed at a file by hand. What ships is
the manual, not this project's design notes: this chapter, the man page, the input-syntax
and local-shell notes, the tool-output limits and the prompt library. A released file whose
bytes differ from the bundled copy is rewritten on the next start (an upgraded binary never
leaves an old manual behind); files you add to that directory are left alone.

## Quick Start

```bash
$ edgeclaw              # start the interactive TUI
```

On first run EdgeClaw creates `config.json` with defaults and opens the guided
setup wizard once (until it is completed). Reopen it any time with `/connect`: for a
provider in the built-in catalog it walks through three steps — provider, API key,
model — and applies the choice immediately (it writes the base URL, key, model and the
model's context window).

A provider the catalog does not list — a gateway, a self-hosted server, something newer
than this build — is set up the same way: below the provider list, pinned so it never
scrolls out of view, sits a **Custom endpoint** row. Taking it asks for the four values
nothing else can supply: the base
URL (must start with `http://` or `https://`; a base like `https://host/v1` and a full
`…/chat/completions` endpoint are both accepted), the API key, the model id the endpoint
answers to, and that model's context window in tokens. Pasting a URL into the provider
search box skips the first of those: the row then reads `Use this endpoint: <url>` and
Enter carries the URL through. The window is the one value that cannot be inferred and
must be the endpoint's real one: too large a value postpones context folding past the
provider's own limit, and the error then comes from the provider. The wizard never calls
the network, so a wrong endpoint shows up on the first message rather than as a page that
hangs.

Command-line options, all answered before the configuration or the database is touched —
so they work even when the binary cannot start: `--version` (version, schema, build time
and platform), `--help` / `-h` (usage), `--update-check` (ask the release list and report
what it found, plus `--pre` to include pre-releases and `--current <ver>` to compare
against a version other than this build's), the sandbox override — `--no-sandbox` or
`--sandbox=off` to disable it for this run, `--sandbox` or `--sandbox=on` to force it on
where the platform allows — and the session-memo extraction override — `--memo-extract` to
enable the automatic background extraction for this run, `--no-memo-extract` to force it
off. Automatic session-memo extraction is **off by default**: tasks can record durable
knowledge themselves with `memory_write`, so the idle-time extractor is opt-in; set
`"memo_extract": true` in `config.json` to persist it across runs. `--mcp` / `--no-mcp` force the
MCP client on/off for one run (otherwise config.json's `mcp.enabled`, default on). None of the
flags writes `config.json`. With no arguments it starts the interface.

While the input starts with `/`, a completion list hangs just below it: `↑`/`↓` move
the selection, `Tab` completes it, `Esc` dismisses it. `Enter` sends what you typed —
except once you have walked the list with `↑`/`↓`: then `Enter` picks the highlighted row
(what `Tab` does) instead of sending, and the next `Enter` sends.

With no completion list open, `↑`/`↓` recall earlier messages — but only the ones that
start with what you have already typed (an empty line recalls everything). Type `task `
and `↑` walks the `task …` lines; when nothing matches, `↑` keeps moving the caret
instead. `↓` past the newest match restores the draft you were typing.

Two keys interrupt things. **Esc** stops the foreground group's running task (what
`/task stop` does); while the completion list is open, `Esc` dismisses the list instead.
**Ctrl+C** clears the input box and shows "Ctrl+C again to quit" in the footer in place of
the working directory — press it a second time (within ~1.5s) to quit EdgeClaw.

The footer's right end reads `model · ctx used/window · sandbox:on|off` (the context
gauge is the foreground group's current context; a `~` marks an estimate), and while a
task runs the bottom row becomes a progress bar carrying its elapsed time and an "Esc to
stop" hint. That is all it carries: a switch that changes once in a blue moon does not
earn a permanent cell, so the shell-like syntax is reported by `/shell` (and, where it
matters, by the input line itself). The empty input box's placeholder points at `/help`.

Type a message in the input box and press Enter. Conversations are saved per session under `workspace/<session_id>/`.

## MCP Servers

EdgeClaw can use tools from [Model Context Protocol](https://modelcontextprotocol.io/) servers.
Servers are configured only in the user-level file `~/.edgeclaw/mcp.json` (mode 0600); a
project directory never supplies MCP servers, so cloning a repository cannot make EdgeClaw
run a command from it. Start with `--no-mcp` to disable MCP for one run; set
`"mcp": { "enabled": false }` in `config.json` to persist that choice.

```jsonc
{
  "mcpServers": {
    "obsidian": {
      "url": "https://mcp.example.com/mcp",
      "headers": { "Authorization": "Bearer $OBSIDIAN_TOKEN" }
    },
    "local": {
      "command": "node",
      "args": ["/home/you/mcp-server/index.js"],
      "env": { "LOG_LEVEL": "info" }
    }
  }
}
```

A server with `url` uses Streamable HTTP; one with `command` uses stdio (relative paths resolve
against the session's working directory). `$VAR` / `${VAR}` in any string are expanded from the
process environment; an unset variable fails that server with a clear error. Each tool appears
as `mcp__<server>__<tool>` and is **deferred** by default (no schema in the `tools` field unless
you set `"exposure": "direct"`). Deferred tools are listed in the system prompt's `<tools>`
section under a 4KB budget: every name is shown, descriptions are bounded and cut only on a
UTF-8 character boundary, and `tool_search` (BM25 over names and descriptions) discovers the
ones whose description was omitted — call it to get exact names, then invoke them by name.
Use `/mcp` to see connection state and reconnect/disable/enable a server.

Two operational notes: a stdio command's executable and script must sit on sandbox-allowed
paths (add them with `/sandbox add-ro` / `add-rw` if they live outside your HOME and the system
directories), and HTTP servers receive a long-lived GET SSE stream for tool-change
notifications, with a 60s `tools/list` poll as fallback. See `docs/mcp.zh.md` for the full
configuration reference and troubleshooting.

## Shell Architecture

EdgeClaw's input parser is modeled after Unix shells, with a full pipeline:

```
User Input → History Expansion → Tokenizer → Parser → AST → Executor
```

### Tokenizer

A quote-aware tokenizer splits input into tokens, respecting `"` double-quotes
and `'` single-quotes. Recognized token types:

| Token | Type | Description |
|-------|------|-------------|
| `text` | TOK_TEXT | Regular text (may contain whitespace inside quotes) |
| `\|`   | TOK_PIPE | Pipe — chains tasks with output injection |
| `;`   | TOK_SEQ | Sequential — chains tasks without output injection |
| `&`   | TOK_BG | Background — runs task asynchronously |
| `>`   | TOK_REDIR_OUT | Redirect stdout to file (overwrite) |
| `>>`  | TOK_REDIR_APPEND | Redirect stdout to file (append) |
| `2>`  | TOK_REDIR_ERR | Redirect stderr to file |

Quoting is bash's, not Python's, and there are five forms. They differ in exactly three
things: which escapes are processed, whether `{{…}}` expands, and what the body may hold.

| Form | Escapes | `{{…}}` | The body may hold |
|------|---------|---------|-------------------|
| `"…"` | only `\"` and `\\`; any other `\x` keeps its backslash (`\n` is two characters) | expanded | a bare `'`, not a `"` |
| `'…'` | none: raw bytes, a `\` is a `\` | never — this is how you write a literal `{{` | a bare `"`, not a `'` |
| `"""…"""` | as `"…"` | expanded | a bare `"`, at most two in a row (see below) |
| `'''…'''` | ANSI-C: `\n` `\t` `\r` `\\` `\'` `\"` `\xHH` `\uHHHH` | never | a bare `'`, at most two in a row; `"` too |
| `$'…'` | as `'''…'''` | never | anything up to the next `'` |

**`"""…"""` and `'''…'''` are the shapes pasted text wants**, and the reason is the
delimiter: it is a **run of three**, so a run of one or two quotes of the same kind inside
the body is ordinary text — `"""(he said "hi")"""` is one string, not a string cut short by
the bare `"`. Three in a row close the block (a fourth then starts the next token, opening
a new quote), and a real newline inside is just a newline.

`'''…'''` is **not** a raw form: it is `$'…'` spelled as a block, so `'''a\nb'''` holds a
newline where `'a\nb'` holds a backslash and an `n` — and, like `$'…'`, it never expands
`{{…}}`.

A quoted region must open the argument for anything after the closing quote to be read as
options.

**One pair of quotes is one operand.** Adjacent quoted regions are NOT joined the way C
joins adjacent string literals: `"a""b"` and `"a"'b'` are two words, so the second one
lands where only options may go and the line is refused. There is nothing to express by
joining — this layer has no `$VAR` and no globbing — and merging is what used to let a
single word carry one "interpolate `{{…}}`" flag for a region that was written as
literal. Put the whole text inside one pair: `"ab"`, or `"see {{3}} and {{ 4 }}"` when
one part is a reference and the other only looks like one.

### Parser & AST

A bison-generated LALR parser, fed the lexer's token stream, builds an AST (Abstract Syntax
Tree). Node hierarchy:

```
AST_ROOT   — top-level wrapper
  AST_SEQ  — ; / && / || chain (order only: ; never gates, && needs success, || needs failure)
    AST_PIPE — | chain (pipe dependency with injection)
      AST_BG     — & background modifier
      AST_REDIR_* — > / >> / 2> redirect
      AST_CMD   — leaf node: text + options
```

### Executor

The AST executor (`exec_ctx_t`) walks the tree recursively, carrying context:
`target_group` (preserved across pipe segments), `bg` (background flag), and
`dep_type` (dependency type). Each `AST_CMD` leaf spawns a task via the scheduler.

### History Expansion

There is none. `!` is only special at the **start of a line** (the local shell — see Local
Shell below); a `!n` or `!!` inside a task description is literal text.

---

## Shell-like Syntax (on by default)

Everything below borrows a shell's vocabulary: the sigil `+` (open a new group) and the
operators `|` `;` `&` `>` `>>` `2>`. **That vocabulary is ON by default** — the operators
are EdgeClaw's own idiom — and it costs ordinary text nothing: a line is only parsed when
it *begins* with a quote or with `+`, so plain conversation needs no escaping and a `|`
inside a sentence is just a character.

```
/shell off
```

With it **off**, every line that is not a `/` command is **one task description,
verbatim** — no operators to get wrong, no sigil to escape. That is the escape hatch for a
workflow where even the quoted forms are unwanted.

The one thing to know while it is on: an **unquoted operand** in a shell line is refused,
never guessed (`"a" | b` comes back with the fix), because nothing says whether that `|`
was a pipe you meant or text you typed.

A line that starts with `/` is **always a command**, never a message. If no command answers
to that word the line is refused with `Unknown command`; it is not sent to the model, and
there is no spelling that turns it into one. The `/` only matters as the *first* character,
so text about a path can simply start with a word: `check /usr/bin for the old binary`.

**A shell line is recognised by its first character.** Every string in shell syntax is
quoted, so a shell line always begins with `"` or `'` — or with its own sigil, `+`. A
line beginning with none of those is **a normal message**: one task, verbatim, nothing
parsed out of it. That is what ordinary conversation looks like, and it is why it needs no
quoting:

```
analyze src/ for bugs                 a MESSAGE -- one task, nothing parsed
现在新建任务A|B                        a MESSAGE -- one task whose text contains the |
"analyze src/ for bugs"               shell -- a string literal (also one task, but parsed)
"scan src/" | "create a fix plan"     shell -- two tasks, the second fed the first's output
"alpha|beta"                          shell -- one task whose text contains the |
```

The quoting rule is bash's, and it has five forms — `"…"`, `'…'`, `"""…"""`, `'''…'''`
and `$'…'` — differing in which escapes they process, whether `{{…}}` expands, and what the
body may hold (the table is under **Shell Architecture** above). The two triple forms span
lines and let the body hold bare quotes, which is why they are what pasted text wants;
`'''…'''` is `$'…'` block-shaped, so it *does* process escapes while staying raw of `{{…}}`.
Inside a shell line quoting is mandatory: an unquoted operand is refused, never guessed
(`"a" | b` comes back with the fix). There is no escape character for the sigils —
quoting is what makes a `+` or `@` literal: `"+1 issue"` is a `+` and a task in the
*current* group.

The redirect target is a string too — `"say hi" > "out.md"` — and its quotes are
delimiters, not part of the path, which is what makes a filename with a space in it
expressible.

What follows the closing quote of a **shell line** is the **option area** (`-d <id>`,
`-g <group>`, `2>`, …). Anything else there is refused rather than dropped, so `"hello" and
more` is an error — not a task quietly called `hello`. `-g <id>` / `--group <id>` put that
stage's task in an existing group (it queues there if the group is busy, and leaves the group
in front where it was). The id may be a group's own id (its leader's task id) or **any task
id inside that group** — a member task id names its conversation just as well. `+` opens a
new group instead, and `&` means "run alongside". An unknown or unusable id is refused, not
quietly turned into a task in the current group.

A `/` command is different: its words are handed to the command, which reads its own
options out of them (the way `ls` reads `-l`). So there is no "option area" on a command
line and no rule that the description be quoted — `-d`, `--bg` are options only when they
are their own word, and quoting is what makes them text:

```
/task new 写脚本 -d 1      # a task called 写脚本 that waits for task 1
/task new '写脚本 -d 1'    # a task called 写脚本 -d 1; nothing to wait for
```

That is the same distinction a shell makes, and it is the whole reason quoting is worth
having: it says where a word begins and ends, nothing more.

`/` commands are never gated: the command layer is a different thing from the shell layer,
and `/shell` itself has to stay reachable to turn the switch back on. So `/task new`,
`/skill` and `/prompt` keep working either way.

**The rule above the input box tells you how the line you are typing will be read.** While you
are typing, the draft's name is written into the line, near the left, as a filled badge --
`─── message ───` for ordinary text (the empty box says nothing, there is nothing to read yet),
then `─── command ───` (`/…`),
`─── local shell ───` (`!…`), `─── shell ───` (a shell line), `─── syntax error ───` (a line
that already cannot be parsed — the same badge, not an alarm: half-typed quotes are *supposed*
to be unterminated while you type). The label comes
from the same predicate the dispatch uses, so it cannot disagree with what Enter does, and the
prompt below it never moves.

The state is persisted (`config.json` → `shell_syntax`). `/shell on|off` is the only way
to flip it — deliberately no CLI flag, so there is one way to say it and it is the one that
persists — and `/shell` with no argument reports the current state. It is deliberately not
a footer cell: the switch changes once in a blue moon, and its effect shows up where it
matters (a line that will be parsed says so above the input).

**What the switch does *not* govern.** It is about the line you type. Three things sit
outside it:

- **A `/prompt` or `/skill` body is a document, not input to this layer.** It becomes one
  task's input, verbatim; the operators do nothing inside it and the input layer's `{{…}}`
  references are not collected. That is deliberate: a template is authored content, and an
  author must not have the meaning of their template depend on the *reader's* setting —
  they could never reproduce a bug report. (It is the same decision that made skill bodies
  spawn directly, and the same shape as a `'''` block: one literal atom.)
- **`@` is not part of it.** `@file` is a file reference — not a Unix shell vocabulary —
  so it is expected to work with the switch off
  too. The migration hint an old `@desc` gets is the one piece that only makes sense with
  the switch on, since that is the only world where `@desc` ever meant a group.
- **`!` is not part of it.** `!cmd` never enters the parser: it is a one-token dispatch to
  a task that issues one `exec_shell` call, so it means the same thing on or off. The
  switch governs the *vocabulary* of the parser, and `!` is not in that vocabulary — with
  the switch off it would be a plain word that happens to start with a bang, and turning a
  command into a task description is never what a user wants from a safety switch.

---

## Quick Task Syntax (`+`)

Needs the shell-like syntax (**on by default**); `/shell off` turns it off.

Use `+` to create a task in a **new** group with one line:

```
+"find performance bugs in src/"
```

The description is a quoted string like any other (see Shell-like Syntax above); quoting is
also how you write one that itself starts with `+` or `@`.

To pass options, they ride after the closing quote — a `+` command whose description is
unquoted while carrying an option (`-`, `-d <id>`, ...) is a syntax error, not a
silently-ignored flag:

```
+"find bugs" &                   # background
+"please merge" -d task-1        # wait for task-1 first
+"check code" -d t1 -d t2        # wait for multiple tasks
```

`+` only says "put it in a new group" (a plain string joins the current group). See
Shell-like Job Control below.

### Shell syntax and command syntax are separate

`+` is **shell** syntax; `/…` is **command** syntax. A line is one or the other, and they do
not compose: `+/task new …`, `+/skill …`, `+/prompt …` and `+!cmd` are not a thing, and are
refused -- rather than quietly becoming a task whose description is the command.

To put a task in a group of its own, say it in the syntax you are already in:

```
+"security audit"                         # shell: a new-group task
/task new "security audit" --new-group    # command: the same statement
```

A prompt or a skill has no `--new-group` of its own -- its arguments belong to the template,
so there is nowhere unambiguous to put the option. Open the group first, then run the
command in it.

To write a description that starts with a sigil, quote it — there is no escape character:

```
"+1 issue is still open"         # a `+` that is just text, in the CURRENT group
"@alice please take a look"      # a `@` that is just text
```

> `@` **used to be the new-group sigil.** It no longer creates a task: a leading `@` is
> answered with a migration hint, because silently rereading an old `@desc` as "a task in
> the current group" would move the task to another group without saying so.

---

## Local Shell (`!`)

Not governed by the switch (see above): `!` works with the shell-like syntax **on or off**.

A line starting with `!` runs a **local shell command** on this machine:

```
!git status
```

What happens is worth stating exactly, because it is also how the rest of the system
sees it: the command becomes **a task of its own** (its own line in the sidebar, its own
entry in the group's history) whose only job is to issue one `exec_shell` call. So

- the command runs through `sh -c` (on Windows: `powershell.exe -Command`, with an encoding
  prologue in front of it), in the session's working directory, subject to the
  sandbox setting (`/sandbox`), with the same output cap as the `exec_shell` tool the model
  uses and **no timeout at all** — a command runs until it exits. Bound it yourself when
  you want to: `!timeout 60 make -j8`;
- its output is that task's result, and it is **shown on screen and stored in the group's
  history** — the next prompt sees the command and its output;
- **no model is called** — no LLM request is made for it, and it costs no tokens.

| Input | Behavior |
|---|---|
| `!cmd` | run `cmd` (a task of its own) |
| `!!` | run this session's previous `!` command again |
| `"!cmd"` | the same text as a normal task description instead (a quoted string) |
| `!` alone | usage |

The text after `!` is a command line for `sh`, so it is **not** quoted here — quoting is
for the strings of our own syntax, and this payload belongs to the shell.

Commands that need a terminal (`sudo`, `vim`, `ssh`, an editor) fail immediately: the
child gets no tty. A non-zero exit is not a task failure — the output (including
stderr) is still the result.

A running command is stopped from the task side: `/task stop <id>` (or `/session stop`)
cancels the task and **kills the command's whole process group** — that is what makes
"no timeout" safe.

## @file References

`@path` attaches a file's content to the task. It is **not** shell syntax: it works with
the switch off, in a message and in a shell line's text alike, because it is a file
reference, not a shell operator.

```
> explain @src/main.c
> 看下 @src/tui/edc_input.hpp#40-80 这个滚动逻辑
> @src/ 目录里有什么
```

Rules:

- The `@` must open a token: line start, or right after whitespace. `foo@bar.com` and
  `@Override` inside pasted code are not references.
- The path runs to the next whitespace. Trailing ASCII punctuation is ignored when
  resolving (`看下 @a.c.` reads `a.c`), and the text is left exactly as typed.
- **Quote the path when it contains a space**: `@"my file.txt"` — same quoting rules as
  everywhere else (`@'…'` and `@$'…'` work too). Quotes are delimiters, and inside them
  nothing is taken back: `@"a.c."` reads the file literally named `a.c.`, where `@a.c.`
  reads `a.c`. An unterminated quote is not a reference at all, so the text is left alone
  rather than read up to the next space.
- `\@` is the escape: it becomes a literal `@` and attaches nothing.
- `@path#12` / `@path#12-20` attaches only those lines (1-based, inclusive; `#12-` runs to
  the end). The range may follow a closing quote: `@"my file.txt"#2-3`.
- A relative path is resolved against the **session's working directory**, and the read
  goes through the sandbox and symlink checks — the same rules the `read_file` tool obeys.
- A directory attaches its listing; a binary file is skipped with a note.
- Caps: 2000 lines / 64 KB per file, 128 KB per message. Truncation says so.
- A missing or unreadable file does not drop the message: the task is created and the
  failure appears in the attached content.

**Completion follows the same rule.** Typing `@` opens the picker; it stays open across a
space when a quote is open (`@"my fi` keeps listing) and closes once the quote is. Taking a
row writes back the form the parser can read: a path with a space (or a `#`) is quoted for
you, so `@my` → `my file.txt` inserts `@"my file.txt"`, not `@my file.txt` (which would name
the file `my`). A directory keeps the quote open for the next level (`@"my dir/`), and a
`#12` you already typed survives the completion.

What the model sees: your text keeps `@path` verbatim, and the file's content arrives as
its own message, shaped exactly like a `read_file` result
(`Called the Read tool with the following input: {"path":"src/main.c"}` + the body). Two
consequences: `raw_input`, the transcript, `/task history` and the sidebar keep showing
what you typed, and `{{...}}` references are never expanded inside a file's body.

> There is no input redirect. `<` used to read a file into a task's input; it is refused
> now with a pointer at `@file`, because `@file` does the same job better — anchored at the
> session's directory, sandboxed, capped, and visible in the text.

---

## Task Model

Three-layer Unix-like process model:

| EdgeClaw   | Unix        | Behavior                              |
|------------|-------------|---------------------------------------|
| **Task**   | Thread      | Conversation sharing history with siblings. |
| **Group**  | Process     | Isolated container. Cross-group needs a pipe (`\|`). |
| **Session**| Session     | Per-session history storage, groups container. |

### Task States

```
IDLE → WAITING_DEPS → LLM_PROCESSING ⇄ TOOL_CALLING → COMPLETED / CANCELLED / ERROR
                          INTERRUPTED (the loop stopped mid-flight)
```

The LLM_PROCESSING and TOOL_CALLING states alternate as the LLM invokes tools
and receives results. Tasks reach COMPLETED when the LLM produces a final
response; CANCELLED when stopped; ERROR on failure.

**Restart behavior**: on exit, every unfinished task is rewritten as **INTERRUPTED**
(the loop stopped underneath it -- that is what happened, so that is what is recorded),
queued ones included, and the interrupt propagates to dependents like a failure so nobody
is left waiting for a task that will not run on its own. Load reads that back as stated:
an INTERRUPTED task stays INTERRUPTED until `/task resume <id>` re-derives the state to
return to. Only fold / curation tasks resume by themselves (a half-done background round
is re-dispatched).

- unsatisfied dependencies → `WAITING_DEPS`
- an unfinished tool call → `TOOL_CALLING` (not-yet-started tools are re-run; a
  tool that was interrupted mid-flight gets a synthesized "interrupted" result)
- a pending turn (input not yet answered) → `LLM_PROCESSING`
- otherwise → `IDLE` (ready; there is no separate "waiting for input" phase)

**Failed tasks**: a task that failed mid-run is `ERROR` but keeps its half-finished
turn (and any interrupted tool ledger). `/task resume <id>` continues that turn
instead of starting over — it re-derives the same way (deps / tool chain / turn)
and re-drives it.

**Cancelled tasks**: a task stopped with `/task stop` is `CANCELLED`, but it is not
destroyed — its turn, messages and the work done so far are all kept (the tool
ledger is dropped, since a cancelled tool no longer has a result to wait for).
`/task resume <id>` revives it: the cancel flattened the step to `DONE`, so resume
re-derives the position. A tool call that was in flight when the task was stopped
gets a synthesized "interrupted" result first (the assistant message is the only
record left of it), so the next LLM request stays well-formed. Only `COMPLETED`
cannot be resumed.

- **COMPLETED**: terminal; its output stays readable with `/task output <id>`.
- **WAITING_DEPS**: accepts input and queues it until dependencies resolve.
- **INTERRUPTED**: the process went down while it was running; `/task resume` revives it.
  Like ERROR it propagates to its dependents (a JOIN dependent is cancelled, an order edge
  is voided), and it never holds a group's front.
- **ERROR**: a failed task; `/task resume` continues its unfinished turn.
- **CANCELLED**: stopped with `/task stop`; `/task resume` continues it too.

Those five are the *bucket*. `/task status <id>` also prints an **ended** line, because a
bucket is not a reason: `CANCELLED` covers "the user stopped it", "a `||` branch was
skipped because its source succeeded" and "a dependency was cancelled, so this could not
produce" (`STOPPED` / `SKIPPED` / `BLOCKED`), and `ERROR` covers "it failed by itself" and
"a dependency ended without producing" (`FAILED` / `BLOCKED`). `INTERRUPTED` stands alone.
A `BLOCKED` task also names which dependency blocked it and what that one's end was.
Resuming a task clears the reason (it can move again, so it has no end). A `FAILED` one
also records *why* the model call failed (`AUTH`, `CONTEXT_OVERFLOW`, `RATE_LIMIT`,
`TRANSPORT`, `OTHER`), and `/task resume` repeats it: a bad key or an overflowing context
does not heal by retrying.

State and reason still do not say what a busy task is *doing*: `LLM_PROCESSING` while a
tool runs looks the same as `LLM_PROCESSING` while the reply streams. So `/task status`
also prints a **running** block — but only the calls still in flight, never the ones that
already returned. The tool name and its JSON arguments are both shown, because the name is
not the command (`{"command":"ls -la"}` is). "In flight" is exactly the resume ledger: a
call enters it when the model asks for it (`queued`, not dispatched yet), becomes
`running` when dispatched, and leaves it the moment its result arrives — so a finished
call is not printed, and the block disappears by itself once the task settles. Earlier
turns are never listed; those are `/task history <id>`.

The sidebar's marker says the same thing at a glance — the colour is the state, the shape
is the reason: `■` the active task, `●` anything else, `*` finished while you were not
looking, `□` interrupted, `×` stopped by you, `–` skipped by `||`, `⊘` blocked by a
dependency. The `*` drops as soon as the task's content is in front of you — being the
active task, its output arriving live in the chat pane, or asking for it: `/task output`,
`/task status`, `/task fg`, and equally `/task history` / `/group history` (a transcript
on screen *is* the output; making the user re-read it through a second command to clear a
marker would be busywork). When a session opens with interrupted tasks, one line in the
chat says so (`/task resume <id>` takes one back at a time); it is not written to the
transcript, so it does not come back on the next load.

Two behaviours follow from the reason:

- **`BLOCKED` is not a decision, so nobody has to make it.** When the dependency named in
  `blocked_by` finally produces, the blocked task is put back in dependency-wait, runs on
  its own (`AWAIT_DEPS → READY`, then the normal scan drives it), and a one-line notice
  says so — the same task was just reported as having failed. Its `output` is cleared with
  it (that text described a state that is over). Two things do *not* trigger the release:
  another dependency of the same task finishing (that says nothing about the blocker), and
  the blocker merely being resumed — it has to actually produce. A routine queue advance
  (the next task in a group) is *not* announced.
- **`SKIPPED` cannot be resumed.** `||` decided the branch is not taken, and running it now
  would execute exactly that with the input it was created with. `/task resume` refuses and
  says so; send the command again if you want it to run.

### Dependency System

Tasks form a directed acyclic graph (DAG) via dependency edges. Each task
maintains two linked lists: `deps` (tasks it waits for) and `dependents`
(tasks waiting for it). **DFS cycle detection** runs on every new dependency
to prevent deadlocks.

Two dependency types:

| Type | Syntax | Behavior | On source CANCELLED |
|------|--------|----------|---------------------|
| **JOIN** | `\|` (pipe), `-d` | Source output is spliced in front of the destination's input, once per edge (see Context Sharing) | Destination is CANCELLED too — the dependency can never be satisfied |
| **SEQUENCE** | `;` | Destination waits for source, but no output injection | Destination is cancelled too, and the edge stays: resuming it returns it to the wait |

### Fork

`/task fork <parent> <desc>` creates a child task that **leads a group of its own**
and takes the foreground. It inherits the parent group's memory summary plus a snapshot
of the parent's conversation context up to the fork point (`desc` is its input).

---

## Shell-like Job Control

Everything in this section needs the shell-like syntax (see above): it is **on by
default**, and `/shell off` turns it off.

**Every string in a shell line is quoted** — `"alpha" | "beta"`, never `alpha | beta`.
Unquoted, nothing says whether that `|` is a pipe the user meant or a `|` inside their text,
so the line is refused and the fix is spelled out. Quote the operator instead and it is
text: `"alpha|beta"`.

(A line with no operator at all is *not* a shell line — see above: it is a message, and
stays as written. Only a line that begins with a quote or a sigil is parsed.)

| Shell             | EdgeClaw                      |
|-------------------|-------------------------------|
| `cmd &`           | `"input" &`                   |
| `jobs`            | `/task list`                  |
| `fg %1`           | `/task fg <task_id>`          |
| `bg %1`           | `/task bg`                    |
| `kill %1`         | `/task stop <task_id>`        |
| `cmd1 \| cmd2`    | `"a" \| "b"`                  |
| `fork()`          | `/task fork <parent> <desc>`  |

`&` is the background modifier: the task joins the **current** group but does not take
the foreground. `+"input"` is a different thing -- it puts the task in a **new** group
(`+"input" &` = new group, still background) -- so `+` alone is not `&`.

---

## Command Reference

**Arguments follow bash quoting.** Every `/command` tail is split the way a shell
splits words, and nothing is expanded (no `$VAR`, globs or backticks):

- unquoted blanks separate arguments;
- `'...'` is literal, `"..."` is literal except `\"` and `\\`;
- escapes have a home of their own, as in bash: `$'...'` (ANSI-C) is the only form
  that decodes `\n`, `\t`, `\xHH`, `\uHHHH` -- that is how a newline or a tab is
  written now (a real newline inside quotes works too); in-tree alias: `'''...'''`
  (its ANSI-C semantics took over the old "raw block" spelling);
- a value containing spaces has to be quoted: `/session new dev 'D:\my repo'`,
  `/sandbox add-rw 'C:\Program Files\tool'`;
- an unterminated quote is a syntax error, not a silently truncated argument;
- one deliberate Windows concession: outside quotes a backslash is a plain byte (bash
  would eat it), so `D:\github\edgeclaw` needs no quoting; a space therefore has to
  be quoted, not escaped (`'C:\Program Files\x'`, not `C:\Program\ Files\x`).
- free-text tails (`/task fork <id> <desc>`, `/group fold [id] [focus]`) take the
  remaining words joined by single spaces.

### General

| Command | Description |
|---------|-------------|
| `/help` | Show the command list |
| `/keymap list [scope]` | Show the current key bindings (scope: normal / palette / history / modal) |
| `/keymap set <action> <chord> [scope]` | Bind an action to a key, e.g. `/keymap set session.next <C-PageDown>`; chords are vim-style bracketed names and are unique per scope |
| `/keymap unset <action>` | Restore one action's default key |
| `/keymap reset` | Restore all key bindings to their defaults |
| `/whoami` | Show the current session, model, foreground group and active task |
| `/model` | List the current provider's chat models (the current one marked) |
| `/model <id>` | Switch model (persisted; the catalog's context window is applied too) |
| `/model search <q>` | Search chat models across all providers |
| `/prompt` | List the templates in `workspace/prompts/` |
| `/prompt <name> [args…]` | Load a template, substitute its `$1` … `$N` / `$ARGUMENTS` placeholders (those two are the whole vocabulary; `{{…}}` and `${…}` are NOT placeholders), and make the body ONE task — as written. A body is a **document**, not a command line: `\| ; & >` in it do nothing, and `{{…}}` in it is plain text too (the last placeholder takes the remaining args; a body with no placeholder gets the args appended). `--new-group` runs it in a group of its own, `--group <id>` (or `--group=<id>`) in that existing group |
| `/skill` | List the skills — ours, plus any found in a `.claude` / `.agents` / `.pi` / `.opencode` skills directory |
| `/skill <name> [args…]` | Run a skill directly: its `SKILL.md` body goes into this task wrapped in a `<skill name=… location=…>` block (so the model knows where the skill's relative paths hang off); the args are substituted, or appended after the closing tag when the body has none. Same as a prompt body, the text is a **document**: one task, verbatim. `--new-group` / `--group <id>` place it, exactly as for `/prompt` |
| `/reload` | Re-read the resource files and rebuild the cached system prompt (a skill or AGENTS.md edited on disk takes effect; `config.json` still needs a restart) |
| `/mcp` | List configured MCP servers and their state (server tools are shown in the prompt's tool section) |
| `/mcp reconnect <name>` | Reconnect one MCP server (restarts its transport and re-registers its tools) |
| `/mcp disable <name>` / `/mcp enable <name>` | Stop or start one MCP server for this run (does not edit `mcp.json`) |
| `/connect` | Guided setup: choose a provider, API key, and model (three-step wizard). Below the provider list, pinned so it never scrolls out of view, a **Custom endpoint** row covers an endpoint the catalog does not list: the wizard then asks for base URL, API key, model id and context window (five steps). Pasting a base URL into the provider search box carries it straight through |
| `/update` | Install a newer release, if one is available: shows the version and what updating costs, then runs the installer. Only a copy the installer put there can update itself; anything else gets the command to run by hand. The app never restarts itself |
| `/encrypt` | Turn encryption back on after choosing "no encryption" at setup: prompts for a passphrase and re-encrypts the stored API key. Refuses when a key is already loaded |
| `/sandbox [on\|off]` | Enable/disable the filesystem sandbox |
| `/sandbox list` | Show the sandbox allow/deny path lists |
| `/sandbox add-ro <dir>` | Make a path read-only (it leaves the rw/deny lists) |
| `/sandbox rm-ro <dir>` | Drop a read-only path |
| `/sandbox add-rw <dir>` | Make a path read-write (it leaves the ro/deny lists) |
| `/sandbox rm-rw <dir>` | Drop a read-write path |
| `/sandbox add-deny <dir\|file>` | Mask a directory or a single file (wins over ro/rw; e.g. `~/.ssh`, `~/.secrets.env`) |
| `/sandbox rm-deny <dir\|file>` | Unmask a directory or file. An explicit `deny_paths` is authoritative: defaults are seeded only when the list is missing or empty, so a removed default stays removed across restarts |
| `/sandbox add-env <NAME>` | Forward an extra environment variable to sandboxed subprocesses (`exec_shell` and stdio MCP servers), persisted in `config.json` (`sandbox.env_passthrough`); names must be `[A-Za-z0-9_]+` |
| `/sandbox rm-env <NAME>` | Stop forwarding an extra environment variable (persisted) |
| `/shell [on\|off]` | Turn the shell-like input syntax on or off (on by default; persisted; `/shell` alone reports the state) |
| `/theme [list]` | List installed vim colorschemes in `~/.edgeclaw/colors/` and show the active one |
| `/theme use <name>` | Apply an installed colorscheme immediately (no restart; persisted to `config.json`) |
| `/theme reload` | Re-read the active colorscheme after you edit its file |
| `/theme off` | Restore the built-in dark/light palette |

### Session

| Command | Description |
|---------|-------------|
| `/session new [name] <dir>` | Start a new session bound to `<dir>` (the name is optional, the directory is not: an unusable directory fails the command and creates no session) |
| `/session switch <name_or_id>` | Switch to another session; if the session exists but its tab is closed, this reopens it |
| `/session open <name_or_id>` | Open a closed session again as a tab (its history is kept) |
| `/session close [name_or_id]` | Close a session's tab (default: the current one) without deleting its history; reopen it with `open` or `switch` |
| `/session list` | List all sessions |
| `/session info` | Show current session details |
| `/session status [id]` | Show a session's state (no id = the active session) |
| `/session save` | Persist the current session's history and state |
| `/session stop` | Cancel all active tasks in the current session |
| `/session remove <name_or_id>` | Remove a session (the last one cannot be removed) |
| `/session rename <old> <new>` | Rename a session |
| `/session memo` · `/session memo show [id]` | Show the session memory (all entries, or one entry's detail) |
| `/session memo search <q>` | Search the session memory |
| `/session memo curate [focus]` | Curate durable entries out of the group memories now |
| `/session memo compact` | Compact the session memory now (merge / condense / rebuild) |

The top of the main pane shows one **tab per open session**, with the displayed one highlighted.
Closing a tab (`/session close`, or `Ctrl+W`) keeps the session's history; `Ctrl+PgDn` / `Ctrl+PgUp`
cycle tabs, `Ctrl+1`…`Ctrl+9` jump to a tab by position, and `Ctrl+N` opens a new session bound to
the current directory. These are the defaults — all of them are rebindable with `/keymap set`
(vim-style chord names, scoped to normal/palette/history/modal). Only open sessions get a tab;
a new run opens just the session that was active when you left.

### Task Creation

| Command | Description |
|---------|-------------|
| `/task new <desc>` | Create a task in the group in front (queues behind whatever runs there) |
| `/task new <desc> --bg` | Same group, but background: runs alongside, takes no foreground |
| `/task new <desc> --new-group` | Open a group of its own (a fresh conversation) and take the foreground |
| `/task new <desc> -g <id>` | Create in that existing group (`--group <id>` is the long form). The id may be a group id (its leader's task id) or any task id inside the group |
| `/task new <desc> -d <tid>` | Create + wait for dependency, injecting its output (repeatable) |

`<desc>` does not need quotes. Quote it when the description itself contains something
that looks like an option: `/task new 'fix -d 1'` is a description, `/task new fix -d 1`
is a task called `fix` waiting for task `1`. The last word wins as the value of `-d`/`-g`,
and a missing value is a usage error.
| `/task fork <pid> <desc>` | Fork: a child task that leads a group of its own and takes the foreground, inheriting the parent group's memory and a snapshot of its context |

### Task Inspection

| Command | Description |
|---------|-------------|
| `/task list` | List all groups and tasks. Active task marked with `*` (e.g. `[L*]` or `[M*]`). |
| `/task status [tid]` | Show task details (state, deps, output, and the tool call it is running right now) |
| `/task output <tid>` | Show only the task's output text |
| `/task history <tid>` | Show the task's messages (`--json` = raw payload) |

### Foreground / Active

| Command | Description |
|---------|-------------|
| `/task fg <tid>` | Foreground + set as active. **Only the active task outputs to terminal.** |
| `/task bg [tid]` | Move the foreground group (or that task) to the background |

### Task Control

| Command | Description |
|---------|-------------|
| `/task stop [tid]` | Cancel a task (SIGTERM — notifies dependents). Without an id, stops the active task of the foreground group; errors if the id is not found |
| `/task resume <id>` | Resume an INTERRUPTED, ERROR or CANCELLED task: re-derives state (deps / tool chain / turn) and drives it; an ERROR or CANCELLED task continues its unfinished turn. The id is **required** — there is no batch form, and no "the obvious one" derivation |
| `/task dep <id> [--drop [<sid>]]` | Show a task's dependency edges (kind, state, and the source's own state). `--drop` voids one edge — or every outstanding one when no source is named — so a task waiting on a source that can never produce again (its session is gone) can run; the drop persists, and the task is re-decided immediately |

### Group

| Command | Description |
|---------|-------------|
| `/group list [--all]` | List groups of the session (`--all` includes archived ones) |
| `/group info [id]` | A group's context / fold numbers (window, the fold line, how far it is, epoch, failures, fold in flight); no id = the foreground group |
| `/group files [id]` | The files the group's **folded** work read / modified. A snapshot written when a fold lands, not a live view: later edits are not reflected and `exec_shell` calls (`sed -i`, `cat`, `git checkout`) are never tracked |
| `/group memo [id]` | Show a group's folded memory (the L1 summary a fold left behind), read from the database. No id = the foreground group; an archived group's memory is still readable by id. Read-only |
| `/group history <id>` | The whole group's history, one block per member |
| `/group fold [id] [focus]` | Fold the group now, ignoring the trigger; no id = the foreground group |
| `/group archive <id> [--force] [--no-harvest] [--curate]` | Retire a group out of the sidebar; keeps its knowledge (see below) |
| `/group restore <id>` | Bring an archived group back |
| `/group rm <id> --yes` | Hard-delete an archived group (confirmed); its memory entry is kept |

### Retiring groups

As groups accumulate, `/group archive <id>` retires one out of the sidebar without
losing its work. The lifecycle is `active → archived → gone` (a confirmed hard delete),
with `restore` reversing the first step.

- **Archive is soft.** The group stays in the session with all its tasks, history and
  Group Memory; it just stops being drawn and stops accepting new work (`-g`/`--group`
  on an archived id is refused). `/group list --all` shows archived groups and when they
  were archived; `info` and `history` still work on them.
- **Knowledge is kept.** Before hiding, one deterministic session-memory entry is seeded
  from the group's folded memory, so `/session memo search` still reaches it.
  `--no-harvest` skips that. `--curate` (opt-in) additionally runs an L2 curation to
  merge the material into existing entries — it is a separate LLM task and never runs
  automatically, including in batch mode.
- **Unfinished tasks.** Archive refuses while a member is still running and lists what
  is left; `--force` cancels them like `/task stop`. The system group is never
  archivable. Archiving the foreground group moves the front to the most recently used
  remaining group.
- **Batch.** `/group archive --idle 30d [--dry-run]` retires finished, non-system,
  non-foreground groups idle for at least that long. `--dry-run` previews the matches;
  idleness is measured from when a group's last active task finished; that clock is
  persisted, so it survives a restart.
- **Hard delete** is a separate, confirmed step: `/group rm <id> --yes` only accepts an
  archived group, drops cross-group dependency edges, and frees its tasks; the
  session-memory entry survives.

### Scheduling

Scheduled jobs live in the `jobs` table of `edgeclaw.db` and are created by the
assistant (the `crontab` tool). These commands are how a person sees and manages them:

| Command | Description |
|---------|-------------|
| `/jobs` (or `/jobs list`) | Every job: its id, name, schedule (`cron 0 3 * * *`, `every 2h`, `one-shot`) and when it runs next — local time, how far away, and the zone it was scheduled in |
| `/jobs run <id>` | Fire a job **now**. Its instruction goes through the input pipeline exactly as a timer firing does, so the task is the one the schedule would have created; the schedule itself is left alone |
| `/jobs rm <id>` | Remove a job |

`<id>` is any unique prefix of a job's id (they are uuids, so the first eight characters
are enough). An unknown or ambiguous prefix changes nothing and says which it was.

**Where a fired job's task lands.** A job records the session and group it was
created in. When it fires — by timer or by `/jobs run` — the task is placed back
in that group, not in whichever group happens to be in front at the time. If that
group no longer exists or cannot take work (archived, orphaned, or its session is
gone), the task falls back to the active session's foreground group. Jobs created
before this behavior was added carry no group and always use the foreground group.

---

### Where a template's task goes

A `/prompt` or `/skill` task joins the group in front, unless you say otherwise:

```
> /prompt --new-group review src/main.c        # a fresh conversation for this one
> /prompt review --new-group src/main.c        # same thing; position does not matter
> /prompt --group grp-3 review src/main.c      # into an existing group
> /prompt --group=grp-3 review src/main.c      # the same, equals form
> /prompt --bg review src/main.c               # alongside: no queueing, no front
```

`--new-group` and `--group <id>` (equals form `--group=<id>` too) may stand before or after
the template name.

A group runs one task at a time, and that applies whether or not it is the group in front:
a task sent to a group that is still busy waits for the task already running there.

To run something alongside instead, say so explicitly: `&` on a shell line, `--bg` on
`/task new`, `/prompt` or `/skill`. A `--bg` task does not queue and does not take the
front — with `--new-group` it opens a group and leaves the group in front alone. A `--…` token
anywhere on the line is read as an option, so **a template argument may not start with `--`**
— quote it (`/prompt review "--strict"`) when a template really needs that word. Single
dashes are ordinary arguments (`/prompt review -strict`).

## Themes

EdgeClaw ships a dark and a light palette and picks between them from the terminal
background. You can instead load a **Vim colorscheme**: the TUI reads its `highlight`
groups and repaints every widget immediately — no restart, no recompile.

```
/theme list                              # see what is installed and what is active
/theme use gruvbox                       # apply it now (saved to config.json)
/theme reload                            # after editing the .vim file
/theme off                               # back to the built-in palette
```

Themes live in `~/.edgeclaw/colors/<name>.vim`. There is no install command: to add
one, just give EdgeClaw the URL of a Vim colorscheme (for example a GitHub raw link)
and ask it to install the theme. The agent downloads the `.vim` file, saves it under
`~/.edgeclaw/colors/` and tells you the name to use. Nothing is scanned from Vim's
own config directories. The chosen name is persisted under the `theme` key in
`config.json` and re-applied on the next launch.

Only the classic `highlight` / `hi` commands are understood (`guifg`, `guibg`,
`ctermfg`, `ctermbg`, `#rrggbb`, `#rgb`, color names, `NONE`, `hi link`, and `fg`/`bg`
references to `Normal`). Nothing in the file is executed: themes that compute their
colors with Vimscript (`execute()`) or Lua (`nvim_set_hl`) cannot be imported and are
rejected with an explanation. Vim has no group for a few EdgeClaw-specific roles
(the folded-paste chip, mentions), so those are derived from the imported colors;
surface pairs that would otherwise be indistinguishable are widened to keep pane
boundaries visible.

## Icons and fonts

The TUI uses **Nerd Font** glyphs for its icons (task states, session tabs, the footer).
If your terminal font has no Nerd Font glyphs, those icons appear as boxes and can shift
column alignment. Two options:

- Install a Nerd Font — **MesloLGS NF**, **JetBrainsMono Nerd Font** or **FiraCode Nerd
  Font** are known to cover every glyph used — and select it as your terminal's font
  (download from <https://www.nerdfonts.com/>).
- Or set `EDGECLAW_ICONS=ascii` before launching to use plain one-cell text icons instead.
  Only the exact value `ascii` switches; anything else keeps the Nerd Font default. The
  variable is read once at startup, so restart the app after changing it.

## Output

Only the session's **active task** outputs to the terminal. `/task fg` changes
the active task. Other tasks complete silently; use
`/task output <id>` to read their output.

---

## Variable Expansion

Task references (`{{…}}`) undergo a **two-phase expansion** — and they belong to the
**shell** syntax: only a line the shell parses recognizes one.

**A reference names its task: `{{<id>}}` and nothing else.** There is no `{{LAST}}`
(which completed task?) and no `{{SELF}}` (which task is "me"?). Both used to exist and
both were removed: `{{LAST}}` tied a task's input to completion order, and `{{SELF}}`
could only ever name the task created *before* it, because collection runs before the
spawn. Writing the id is unambiguous, and it is the whole vocabulary.

And because every string in a shell line is quoted, **the reference has to be written
inside the quotes**. `"based on {{3}}, plan the fix"` is a reference; `based on
{{3}}, plan the fix` is a plain message — the shell layer never sees it, nothing is
collected, nothing is substituted, and the braces reach the model as typed. A line that
starts with `"`, `'` or `+` is the only place a reference can live.

A task created by a **command** takes its input as text, never as a shell line. So a
`{{3}}` written in a `/task new` description, or in a `/prompt` or `/skill` body, is
plain text: no reference is recognized, no dependency is made, nothing is substituted. The
same goes for the operators there — a command's input is not split into a `|` chain, and
`>` does not redirect.

The sigil is `{{…}}`, **not** `$`: `$` belongs to the prompt template layer (`$1` … `$N`,
`$ARGUMENTS`), so the two layers never collide.

### Phase 1: Collect (at task creation)

When a task is created with `{{<id>}}`:
1. The reference is **validated** — the target task must exist
2. An **implicit dependency** is added from this task to the referenced task
3. The `{{…}}` text is **preserved** as-is in the task input

### Phase 2: Expand (when dependencies resolve)

Once the referenced task completes:
1. The reference is replaced with the referenced task's **actual output text**
2. The expanded input is then sent to the LLM

This means references are resolved **just in time** — the task waits for
its dependency, then substitutes the output before LLM processing begins.

| Reference | Meaning |
|----------|---------|
| `{{<id>}}` | Output of the task with that id (e.g. `{{1}}`, `{{12}}`) |

**Only that form counts.** Any other `{{…}}` — `{{LAST}}`, `{{SELF}}`, a pasted
`{{ var }}`, a stray brace — is copied verbatim, and so is every `$`: nothing becomes a
reference unless it is spelled exactly, which is what makes pasted text (Jinja, shell
snippets, `$HOME`, `$5.00`) safe. A removed spelling is not an error, it is text: that is
the same rule, applied to the names this version no longer knows.

Expansion happens **after** pipe splitting and redirect stripping, so any `|`
or `>` in expanded output is treated as literal text.

---

## Context Sharing

**Within a group**: all tasks share the full conversation history automatically.

**Cross-task** (a `-d` dependency, or a `|` pipe -- both add the same JOIN edge):
when the source task completes, its **final output** is spliced in front of the
destination's own input. Not a separate message: the destination's first `user`
message is rewritten to carry the material, then a blank line, then the text the
task was created with. Only the output travels -- the source's prompt and earlier
turns stay in its own task:

```
[subtask analyze result]:
Found 3 performance issues ...
```

Two consequences worth knowing:

- **One splice per edge.** The edge is marked `injected` as soon as the material
  is in the input, so a task that runs again (resumed, or its next turn) does not
  receive the same output twice -- it is already in its history. Several edges are
  spliced in dependency order, as one block separated by blank lines.
- **A memory source contributes its output alone.** When the source is a memory
  sink (`/group fold`, curation), its "input" is the whole corpus (a fold prompt
  can be hundreds of KB) and says what its output says, so only the output is
  spliced -- with no `[subtask ...]` header.

A source that ends any other way injects nothing: a `CANCELLED` source cancels its
JOIN destination (the edge can never be satisfied), and a SEQUENCE (`;`) edge only
waits -- it never carries output.

(The one abnormal shape: a task whose active turn holds no `user` message -- nothing
to splice into -- gets the material as an extra `system` message instead, so the
output is never silently dropped.)

---

## Workflow Examples

### Quick Conversation

```
$ edgeclaw
> hello
Welcome! How can I help?
> +code "write a Python HTTP server"
```

### Pipe Chain (output injected at each step)

```
> "scan src/ for vulnerabilities" | "create a fix plan" | "apply the patches"
```

Creates three tasks in sequence. Task 2 gets task 1's output spliced in front of
its own input; task 3 gets task 2's. All share the same group.
(Each operand is quoted because the line uses an operator — see Shell-like
Syntax above.)

### Sequential (no injection between steps)

```
> "review src/" ; "run the test suite" ; "commit and push"
```

Creates three tasks that run in order. Unlike `|`, task outputs are NOT injected
between segments — each task starts fresh.

### Background + Dependencies

```
> +"analyze error logs in /var/log" &
> +"audit all API endpoints" &
> +"merge both findings" -d task-1 -d task-2
```

### Combined Syntax: Pipes + Redirects

```
> "analyze codebase" | "find critical bugs" | "generate report" > bugs.md
> "build project" 2> build-errors.log
```

Note: there is no input redirect. To give a task a file's content, reference it with
`@path` (see `@file` below): `<` used to do this, and it was removed because `@file`
does it better — relative to the session's directory, through the sandbox, with a size
cap, and visible in the text the model reads.

### Variable Expansion

```
> find performance bottlenecks in src/                  # a message, not shell syntax
... task 1 completes with output ...
> "based on {{1}}, create an optimization plan"        # shell: quoted, so it expands
... task 3 waits for task 1, then sees its output ...
```

### Local Shell

```
> !git status          # runs on this machine, as a task of its own
... task 2 completes with the command's output ...

> !make -j8            # a command that needs a terminal fails fast (no tty)
> !!                   # runs `make -j8` again
```

### Cross-Group Chain

Three separate conversations, wired together by hand. `--new-group` is what makes them
separate -- without it they would all land in the group in front. `-d <id>` makes a task
wait for another, and the source's output is spliced into its input.

```
> /task new "security audit" --new-group
> /task new "performance review" --new-group
> /task new "final summary" --new-group -d task-1 -d task-2

... task-1, task-2 complete → task-3 runs with both reports injected ...

> /task fg task-3
→ task-3's input carries both reports, each under a [subtask ... result] header
```

### Fork

```
> /task fork task-0 "review the database schema"
```

Creates a child task that leads a group of its own (taking the foreground),
inheriting the parent's memory and conversation context up to the fork point.

---

## The API key: three ways to protect it

`config.json` holds a provider API key. On first run EdgeClaw asks how to protect it, and
the three answers are a policy choice, not a formality — they differ in what protects the
key and in what it costs to start the program.

| Choice | Where the key lives | Each launch | Protects against a copied disk? |
|---|---|---|---|
| **A passphrase** (type one) | AES-256-GCM ciphertext in `config.json`; the wrapping key is derived from the passphrase at startup and never written | type it once | **yes** — nothing on disk can decrypt it |
| **Enter**, no passphrase | plaintext in `config.json` | nothing to type | **no** |
| **`EDGECLAW_MASTER_KEY`** | same ciphertext; the passphrase comes from the environment | nothing to type | **only if that variable is not itself on disk** |

The passphrase is hardened with PBKDF2-HMAC-SHA256 over 600,000 iterations and a
per-install random salt, so guessing it offline is expensive. What it is *not* is
recoverable: losing it costs the API key (re-enter it with `/connect`), not your settings
or history.

Choosing no encryption is a real option, not a degraded mode — an install that keeps
nothing sensitive in `config.json` gains little from a prompt on every launch. What it
cannot do is protect the key, and that is stated plainly at the prompt.

**The environment variable is the CI/Docker route, and the easy one to get wrong.** It is
read before the interactive prompt exists, which is what makes a headless start work. If
you keep it in a file so a shell can source it — the common move — then the passphrase is
on disk, and the first row's advantage quietly disappears: whoever can read that file (or
the disk) has both halves. If you take that route, keep the file `0600` and deny it to the
sandbox with `/sandbox add-deny <path>`.

The mode is recorded by the shape of the value itself — a ciphertext carries the
`EDGECLAW_ENC:v1:` tag, a plaintext key does not — so there is no separate flag that could
disagree with reality, and a no-encryption install starts without a terminal.

```
/sandbox add-deny /home/you/.secrets.env    # after moving the key into a dotfile
```

Arguments to `/sandbox` are not shell-expanded: no `~`, no `$VAR`, no globs. That is why
the example spells the path out — `~/.secrets.env` would be taken literally and match
nothing.

## Files

| Path | Description |
|------|-------------|
| `~/.edgeclaw/` | EdgeClaw home directory |
| `~/.edgeclaw/config.json` | Configuration (API key, model) |
| `~/.edgeclaw/workspace/` | Workspace root |
| `~/.edgeclaw/workspace/<sid>/` | Per-session directory (transcript lives in the `chat_bubbles` table of `edgeclaw.db`) |
| `~/.edgeclaw/workspace/skills/` | Custom skill SKILL.md files |

### Where prompts and skills come from

`/prompt` and `/skill` read more than `~/.edgeclaw/workspace`: the directories other agent
tools use are searched as well, so an existing template or skill works here unedited.
Precedence — the first hit wins:

| # | Root |
|---|------|
| 1 | the **project**, walking up from the session's directory: `.edgeclaw` `.claude` `.agents` `.opencode` `.pi` (nearest level first) |
| 2 | `~/.edgeclaw/workspace` (ours, the only writable one) |
| 3 | the user's: `~/.claude` · `~/.agents` · `~/.config/opencode` · `~/.pi/agent` |

A root may keep templates in `prompts/` or `command/` `commands/`, and skills in `skills/`
or `skill/`. The project level can be switched off with
`load_project_resources: false` in `config.json`.

**A collision is reported, not swallowed.** When the same name exists in two roots the
higher one wins and the shadowed copy is named: a warning in the log, and a
`_(shadowed: …)_` line under it in `/prompt` and `/skill`.

## See Also

- Architecture: `docs/task-session-architecture.md`
- Source: <https://github.com/edgeclaw-chat/edgeclaw>
