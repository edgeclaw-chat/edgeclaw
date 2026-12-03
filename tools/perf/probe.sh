#!/bin/sh
# Wire tools/perf/ftxui-frame-probe.patch into the build, or take it back out.
#
#   tools/perf/probe.sh enable     # patch MODULE.bazel + patches/BUILD.bazel
#   tools/perf/probe.sh disable    # restore both from git
#   tools/perf/probe.sh status
#
# The patch makes ftxui's App::Internal::Draw() append one line per drawn frame
# to $EDGECLAW_FT_PROBE. It changes nothing when that variable is unset, so an
# enabled build costs a getenv() and a branch per frame -- still, it is a
# measurement build: keep it out of anything you ship.
set -e

root=$(git rev-parse --show-toplevel)
cd "$root"

patch=tools/perf/ftxui-frame-probe.patch
marker=ftxui-frame-probe

enable() {
    [ -f "$patch" ] || { echo "missing $patch" >&2; exit 1; }
    if grep -q "$marker" MODULE.bazel; then
        echo "already enabled"
        return
    fi
    cp -n patches/ftxui-frame-probe.patch /tmp/ 2>/dev/null || true
    cp "$patch" patches/
    python3 - <<'EOF'
import re
with open('MODULE.bazel') as f:
    s = f.read()
s = s.replace(
    '    patches = ["//patches:ftxui-conpty-input.patch"],',
    '    patches = ["//patches:ftxui-conpty-input.patch",\n'
    '               "//patches:ftxui-frame-probe.patch"],')
with open('MODULE.bazel', 'w') as f:
    f.write(s)
with open('patches/BUILD.bazel') as f:
    s = f.read()
s = s.replace('    "ftxui-conpty-input.patch",',
              '    "ftxui-conpty-input.patch",\n'
              '    "ftxui-frame-probe.patch",')
with open('patches/BUILD.bazel', 'w') as f:
    f.write(s)
EOF
    echo "enabled; rebuild with: bazel build -c opt //src/tui:edgeclaw"
}

disable() {
    git checkout -- MODULE.bazel patches/BUILD.bazel 2>/dev/null || true
    rm -f patches/ftxui-frame-probe.patch
    echo "disabled"
}

status() {
    if grep -q "$marker" MODULE.bazel; then
        echo "enabled"
    else
        echo "disabled"
    fi
}

case "${1:-status}" in
    enable)  enable ;;
    disable) disable ;;
    status)  status ;;
    *) echo "usage: $0 {enable|disable|status}" >&2; exit 2 ;;
esac
