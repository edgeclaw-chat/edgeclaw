#!/usr/bin/env python3
"""Drive the TUI in a real pty at a fixed size, with a controlled terminal read
rate, and synthesise wheel/key bursts so a given rendering scenario can be
measured deterministically.

Meant to be paired with tools/perf/ftxui-frame-probe.patch, which makes the
binary append one line per drawn frame to $EDGECLAW_FT_PROBE:

    frame dom=.. meanreq=.. layout=.. tostring=.. flush=.. clear=.. total=..
          bytes=.. dim=.. resized=.. n=.. changed=.. runs=.. dbytes=..
          dcmp=.. setbox=.. iters=..

Stage mapping (all times in ms):
    dom      component->Render()     EdgeClaw widget tree + markdown
    meanreq  document->ComputeRequirement()
    layout   Render(screen, doc)     layout iterations + nodes writing cells
    tostring Screen::ToString()      cells -> ANSI string
    flush    TerminalFlush()         the actual write(2) to the terminal
    clear    Screen::Clear()         blank the cells for the next frame
    changed  cells that differ from the previous frame
    dbytes   bytes a run-based diff would emit (cursor + SGR + glyphs)
    setbox   Node::SetBox calls      size of the layout traversal

Nothing is written to the app's stdout: the probe goes to a file, because the
tty it owns is the screen we are measuring.

Usage:
    pty_probe.py <tag> [--throttle BPS] [--size COLSxROWS] [--wheel N]
                 [--keys TEXT] [--startup S] [--outdir DIR]

    # fast local terminal, long history, one burst of 64 wheel-ups
    pty_probe.py scroll --wheel 64

    # same scenario behind a 300 KB/s link (a slow SSH session)
    pty_probe.py ssh --wheel 64 --throttle 300000

    # mostly-static frames: type into the input box
    pty_probe.py typing --keys "hello world"
"""
import argparse
import fcntl
import json
import os
import pty
import select
import signal
import struct
import subprocess
import sys
import termios
import time

DEFAULT_BIN = "bazel-bin/src/tui/edgeclaw"


def wheel_event(code, x, y):
    """SGR mouse report. 64 = wheel up, 65 = wheel down."""
    return ("\x1b[<%d;%d;%dM" % (code, x, y)).encode()


def count_lines(path):
    try:
        with open(path, "rb") as f:
            return sum(1 for _ in f)
    except FileNotFoundError:
        return 0


def run(args):
    probe = os.path.join(args.outdir, "probe.log")
    if os.path.exists(probe):
        os.remove(probe)

    master, slave = pty.openpty()
    fcntl.ioctl(slave, termios.TIOCSWINSZ,
                struct.pack("HHHH", args.rows, args.cols, 0, 0))

    env = dict(os.environ)
    env["TERM"] = "xterm-256color"
    env["EDGECLAW_FT_PROBE"] = probe
    if args.home:
        env["HOME"] = args.home
    key_file = os.path.join(args.home or "", ".mk")
    if args.home and os.path.exists(key_file):
        with open(key_file) as f:
            env["EDGECLAW_MASTER_KEY"] = f.read().strip()

    proc = subprocess.Popen([args.binary, "--no-sandbox"],
                            stdin=slave, stdout=slave, stderr=slave,
                            env=env, start_new_session=True)
    os.close(slave)

    t0 = time.monotonic()
    script = []          # (at_s, bytes)
    marks = []           # (label, at_s)

    at = args.startup
    for i in range(args.wheel):
        script.append((at, wheel_event(args.wheel_code, args.x, args.y)))
        at += 0.015      # a fast flick
    if args.wheel:
        marks.append(("wheel%d_x%d" % (args.wheel_code, args.wheel),
                      at))

    if args.keys:
        at += args.key_gap
        for ch in args.keys:
            script.append((at, ch.encode()))
            at += 0.040  # a person typing
        marks.append(("keys_x%d" % len(args.keys), at))

    total = at + args.tail

    phases = [("startup", 0)]
    budget = 0.0
    last = t0
    total_bytes = 0
    si = 0
    mi = 0
    while True:
        now = time.monotonic()
        if now - t0 > total:
            break
        # Deliver scheduled input without ever stalling the read loop.
        while si < len(script) and now - t0 >= script[si][0]:
            try:
                os.write(master, script[si][1])
            except OSError:
                pass
            si += 1
        while mi < len(marks) and now - t0 >= marks[mi][1]:
            phases.append((marks[mi][0], count_lines(probe)))
            mi += 1

        ready, _, _ = select.select([master], [], [], 0.002)
        if not ready:
            continue

        now2 = time.monotonic()
        allowance = 1 << 20
        if args.throttle:
            budget = min(budget + args.throttle * (now2 - last),
                         args.throttle * 0.03)
            allowance = int(budget)
        last = now2
        if allowance <= 0:
            continue
        try:
            data = os.read(master, min(65536, allowance))
        except OSError:
            continue
        if data:
            total_bytes += len(data)
            budget -= len(data)

    wall = time.monotonic() - t0
    try:
        os.killpg(os.getpgid(proc.pid), signal.SIGTERM)
        proc.wait(timeout=25)
    except Exception:
        try:
            os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
        except Exception:
            proc.kill()

    phases.append(("end", count_lines(probe)))
    summary = {
        "tag": args.tag,
        "throttle_bps": args.throttle,
        "size": "%dx%d" % (args.cols, args.rows),
        "wall_s": round(wall, 2),
        "pty_bytes": total_bytes,
        "pty_MBps": round(total_bytes / wall / 1e6, 2),
        "frames": count_lines(probe),
        "phases": phases,
    }
    if os.path.exists(probe):
        os.rename(probe, os.path.join(args.outdir, "probe_%s.log" % args.tag))
    with open(os.path.join(args.outdir, "phases_%s.json" % args.tag), "w") as f:
        json.dump(summary, f, indent=1)
    print(json.dumps(summary, indent=1))


def main():
    p = argparse.ArgumentParser()
    p.add_argument("tag")
    p.add_argument("--binary", default=os.environ.get("EDCPERF_BIN", DEFAULT_BIN))
    p.add_argument("--home", default=os.environ.get("EDCPERF_HOME"),
                   help="isolated HOME holding .edgeclaw/ and .mk (master key)")
    p.add_argument("--outdir", default=".")
    p.add_argument("--throttle", type=int, default=None,
                   help="terminal read rate in bytes/s (models a slow link)")
    p.add_argument("--size", default="229x59")
    p.add_argument("--wheel", type=int, default=0, help="wheel events to send")
    p.add_argument("--wheel-code", type=int, default=64, help="64 up, 65 down")
    p.add_argument("--keys", default="", help="text to type one char at a time")
    p.add_argument("--key-gap", type=float, default=0.5)
    p.add_argument("--startup", type=float, default=14.0,
                   help="seconds to let the first frame settle")
    p.add_argument("--tail", type=float, default=3.0)
    args = p.parse_args()

    args.cols, args.rows = (int(v) for v in args.size.split("x"))
    args.x = max(40, args.cols // 2)
    args.y = max(3, args.rows // 2)
    run(args)


if __name__ == "__main__":
    sys.exit(main())
