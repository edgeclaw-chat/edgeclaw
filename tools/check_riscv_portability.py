#!/usr/bin/env python3
"""Reject machine-specific absolute paths in the riscv64 cross-build config.

The riscv64 toolchain is opt-in and installed at a user-chosen location. The
bazel config and toolchain repo rule must read RISCV64_CROSS_COMPILE and
LD_LIBRARY_PATH from the invoking environment, never embed a particular user's
home directory. A hardcoded `/home/<user>/...` makes the config build only on
the author's machine and fails silently for everyone else.

This lint scans the files that make up the riscv64 cross-build path and fails
if any of them contains a `/home/<name>/` path or the current user's home.
Run it as `python3 tools/check_riscv_portability.py <repo-root>`; it is wired
up as //tests:test_riscv_portability.
"""
import os
import re
import sys

# Files that carry toolchain paths for the riscv64 cross-build. These are the
# only places a machine-specific install location could be hardcoded; the C
# sources only contain arch #ifdefs and no filesystem paths.
FILES = [
    ".bazelrc",
    "toolchain/riscv64_toolchain_repo.bzl",
]

# Any absolute path under a user's home directory. Covers /home/conley,
# /Users/conley, /home/ubuntu etc.; a machine-specific prefix has no place in
# a checked-in build config.
HOME_PATH = re.compile(r"(?:^|[\s\"'=])(?:/home|/Users|/root)/[A-Za-z0-9_.-]+/")


def main():
    root = sys.argv[1] if len(sys.argv) > 1 else "."
    home = os.path.expanduser("~")
    offenders = []
    for rel in FILES:
        path = os.path.join(root, rel)
        if not os.path.isfile(path):
            print("missing: %s" % path, file=sys.stderr)
            return 1
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            for lineno, line in enumerate(f, 1):
                if HOME_PATH.search(line) or (home and home in line):
                    offenders.append("%s:%d: %s" % (rel, lineno, line.rstrip()))

    if offenders:
        print("riscv64 config contains machine-specific paths:", file=sys.stderr)
        for o in offenders:
            print("  " + o, file=sys.stderr)
        print("Pass the toolchain location via RISCV64_CROSS_COMPILE and "
              "LD_LIBRARY_PATH instead of hardcoding it.", file=sys.stderr)
        return 1

    print("ok: riscv64 config has no hardcoded user/machine paths")
    return 0


if __name__ == "__main__":
    sys.exit(main())
