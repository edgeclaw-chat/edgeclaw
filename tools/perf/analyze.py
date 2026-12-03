#!/usr/bin/env python3
"""Aggregate the per-frame lines written by tools/perf/ftxui-frame-probe.patch.

    analyze.py probe_<tag>.log [phases_<tag>.json]

Prints mean / p50 / p95 / share per pipeline stage, plus the diff-potential
columns (changed cells, runs, dbytes) when the probe recorded them.

Reading it:
  * layout is the DOM->cells stage: a whole-tree SetBox + Render walk.
  * tostring is cells->ANSI; flush is the write(2) to the terminal.
  * share is computed against the sum of stage times, so it answers
    "where does the frame time go", not "how many bytes".
  * frames that repaint everything on purpose (first frame, resize) are
    excluded from the steady-state table; they are reported separately.
"""
import json
import re
import statistics
import sys

STAGES = ("dom", "meanreq", "layout", "tostring", "flush", "clear")
INTS = ("bytes", "changed", "runs", "dbytes", "setbox", "iters", "n")


def parse(path):
    rows = []
    for line in open(path):
        if not line.startswith("frame "):
            continue
        row = {k: float(v) for k, v in re.findall(r"(\w+)=([\d.]+)", line)}
        for key in INTS:
            m = re.search(key + r"=(\d+)", line)
            if m:
                row[key] = int(m.group(1))
        rows.append(row)
    return rows


def pct(values, q):
    if not values:
        return 0.0
    s = sorted(values)
    return s[min(len(s) - 1, max(0, int(round(q * (len(s) - 1)))))]


def table(rows, label):
    if not rows:
        return
    total = statistics.mean(r["total"] for r in rows)
    print("\n### %s  (%d frames, mean frame %.2f ms)"
          % (label, len(rows), total))
    print("  %-9s %8s %8s %8s %8s %8s" %
          ("stage", "mean", "p50", "p95", "max", "share"))
    for key in STAGES:
        v = [r[key] for r in rows]
        share = 100 * sum(v) / sum(r["total"] for r in rows)
        print("  %-9s %8.3f %8.3f %8.3f %8.3f %7.1f%%"
              % (key, statistics.mean(v), pct(v, .5), pct(v, .95),
                 max(v), share))
    if "dbytes" in rows[0]:
        print("  -- diff potential --")
        for key in ("changed", "runs", "dbytes", "dcmp", "setbox"):
            if key not in rows[0]:
                continue
            v = [r[key] for r in rows]
            print("  %-9s %8.1f %8.1f %8.1f %8.1f"
                  % (key, statistics.mean(v), pct(v, .5), pct(v, .95), max(v)))
        full = statistics.mean(r["bytes"] for r in rows)
        diff = statistics.mean(r["dbytes"] for r in rows)
        if full:
            print("  diff is %.1f%% of a full frame (%d B -> %d B)"
                  % (100 * diff / full, full, diff))


def main():
    path = sys.argv[1]
    rows = parse(path)
    if not rows:
        sys.exit("no frame lines in %s (was EDGECLAW_FT_PROBE set?)" % path)
    table(rows, "all frames")
    cold = [r for r in rows if r.get("resized", 0) or r["total"] > 5.0]
    warm = [r for r in rows if not r.get("resized", 0) and r["total"] <= 5.0]
    table(cold, "cold frames (first frame / resize / outlier)")
    table(warm, "steady-state frames")
    if len(sys.argv) > 2:
        phases = json.load(open(sys.argv[2]))["phases"]
        for i, (label, start) in enumerate(phases):
            end = phases[i + 1][1] if i + 1 < len(phases) else len(rows)
            table(rows[start:end], "phase: " + label)


if __name__ == "__main__":
    main()
