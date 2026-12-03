# Frame-level rendering measurements

Tools for answering "where does a TUI frame's time actually go", and for
verifying that a rendering change really moved the numbers.

They exist because CPU sampling alone cannot separate the stages: a frame that
blocks in `write(2)` shows up as *idle*, not as expensive, and perf attributes
`Draw` to whatever happened to be running. These tools time the stages
in-process and can also model a slow terminal.

## Stages

`ftxui-frame-probe.patch` adds timers around each step of
`App::Internal::Draw()` (ftxui 7.0.0):

| field | code | what it is |
|---|---|---|
| `dom` | `component->Render()` | EdgeClaw widget tree, markdown, highlighting |
| `meanreq` | `document->ComputeRequirement()` | root requirement pass |
| `layout` | `Render(screen, doc, selection)` | layout iterations + every node writing cells |
| `tostring` | `Screen::ToString(buf)` | cells -> ANSI string |
| `flush` | `TerminalFlush()` | the actual `write(2)` to the terminal |
| `clear` | `Screen::Clear()` | blank the cells for the next frame |
| `total` | whole `Draw()` | |

Plus, for judging incremental-rendering work:

| field | meaning |
|---|---|
| `bytes` | bytes emitted for that frame |
| `changed` | cells differing from the previous frame |
| `runs` | contiguous changed spans (= one cursor move each) |
| `dbytes` | bytes a run-based diff would emit |
| `dcmp` | cost of the cell comparison itself |
| `setbox` | `Node::SetBox` calls = size of the layout traversal |

Nothing goes to stdout: the probe writes to the file named by
`$EDGECLAW_FT_PROBE`, because the tty it owns is the screen being measured.

## Use

```sh
tools/perf/probe.sh enable
bazel build -c opt //src/tui:edgeclaw
# scripts and an isolated HOME are described below
tools/perf/pty_probe.py typing --keys "hello world" --home $HOME_ISO --outdir /tmp/m
tools/perf/analyze.py /tmp/m/probe_typing.log /tmp/m/phases_typing.json
tools/perf/analyze.py /tmp/m/probe_ssh.log          # same scenario, slow link
tools/perf/probe.sh disable                         # back to a normal build
```

`--throttle 300000` caps how fast the harness drains the pty, which is how you
model an SSH session. With it, `flush` grows to ~98% of the frame: that is the
case where rendering work is irrelevant and only the byte count matters.

### Isolated HOME

`pty_probe.py` needs a private `HOME` so it does not fight the running instance
for the state database, and it needs the master key:

```sh
export HOME_ISO=~/.cache/edcperf
mkdir -p $HOME_ISO/.edgeclaw/workspace
cp ~/.edgeclaw/config.json ~/.edgeclaw/.key_hash $HOME_ISO/.edgeclaw/
cp -r ~/.edgeclaw/colors $HOME_ISO/.edgeclaw/ 2>/dev/null
# a live instance locks its database; copy the files (and the WAL) instead
cp ~/.edgeclaw/workspace/edgeclaw.db{,-wal} $HOME_ISO/.edgeclaw/workspace/
# the master key lives in the environment of a running instance
tr '\0' '\n' < /proc/<pid>/environ | grep '^EDGECLAW_MASTER_KEY=' \
    | sed 's/^[^=]*=//' > $HOME_ISO/.mk
chmod 600 $HOME_ISO/.mk
```

`.key_hash` carries the KDF salt, so copying `config.json` without it fails
with `Decryption failed: -25344`.

## What the numbers looked like when this was written

229x59, long chat history, steady-state frames, local terminal:

```
layout   1.43 ms  34-41%     <- DOM -> cells, ~1009 nodes every frame
flush    1.17 ms  27-32%     <- ~23 KB written per frame
tostring 0.45 ms    11%
dom      0.44 ms  11-13%
clear    0.59 ms   8-14%
```

Two findings worth remembering:

* A frame where only a spinner advances changes **2 cells** out of 13511 while
  still walking all ~1009 nodes. Diffing the output is worth ~99% of the bytes;
  it does nothing for `layout`.
* `dcmp` measured 0.4 ms when comparing cells with `Color::operator==`
  (out-of-line, ~28 ns/cell). That is the same order as `tostring`, so any real
  diff must fingerprint cells first instead of calling the operator per cell.
