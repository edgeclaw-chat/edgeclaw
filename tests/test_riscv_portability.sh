#!/usr/bin/env bash
# tests/test_riscv_portability.sh -- wrapper for tools/check_riscv_portability.py.
#
# The checker must see the repo tree (via the //:riscv_portability_inputs filegroup) so it can
# lint .bazelrc and the toolchain files. It also has a self-test: feed it a config with a
# hardcoded home path and require it to fail, so a lint that silently always passes cannot
# masquerade as a clean tree.

set -u

ROOT="${TEST_SRCDIR}/${TEST_WORKSPACE}"
CHECKER="${ROOT}/tools/check_riscv_portability.py"
[ -f "$CHECKER" ] || { echo "missing: $CHECKER" >&2; exit 1; }
command -v python3 >/dev/null 2>&1 || { echo "python3 required" >&2; exit 1; }

fails=0
checks=0
check() {
    checks=$((checks + 1))
    if [ "$1" = "$2" ]; then
        printf 'ok    %s\n' "$3"
    else
        printf 'FAIL  %s\n        got:  %s\n        want: %s\n' "$3" "$1" "$2"
        fails=$((fails + 1))
    fi
}

# 1. The real tree must be clean.
python3 "$CHECKER" "$ROOT" >/dev/null 2>&1
check "$?" "0" "real riscv config has no hardcoded paths"

# 2. Self-test: a copy of the tree with one hardcoded home path in .bazelrc must be
#    rejected. Reuse the real files, append one offending line.
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
cp "$ROOT/.bazelrc" "$WORK/.bazelrc.tmp" 2>/dev/null || true
# The checker scans a fixed file list under its root, so build a minimal tree.
for f in .bazelrc toolchain/riscv64_toolchain_repo.bzl; do
    mkdir -p "$WORK/$(dirname "$f")"
    cp "$ROOT/$f" "$WORK/$f" 2>/dev/null || printf '' > "$WORK/$f"
done
printf '\nbuild:riscv64 --repo_env=RISCV64_CROSS_COMPILE=/home/someuser/cross/bin/riscv64-linux-gnu-\n' >> "$WORK/.bazelrc"
python3 "$CHECKER" "$WORK" >/dev/null 2>&1
check "$?" "1" "lint rejects a hardcoded /home/<user> toolchain path"

rm -f "$WORK/.bazelrc.tmp"

printf 'checks=%d failed=%d\n' "$checks" "$fails"
[ "$fails" -eq 0 ]
