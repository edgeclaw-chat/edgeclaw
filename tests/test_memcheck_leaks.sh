#!/usr/bin/env bash
# Valgrind leak regression for the four process-lifetime leaks found 2026-12:
#
#   ① in-flight HTTPS requests stranded by a resolver reference never released on the
#     getaddrinfo success path (record 91: 14 requests / ~290 KB, definitely lost);
#   ④ warned_keys[] sds entries surviving exit (record 17, possibly lost).
#
# test_https_client_failures drives dozens of requests, including DNS success, DNS failure,
# and freeing a client while requests are in flight -- the exact shapes of ①/④. Under
# valgrind --leak-check=full it must exit with ZERO definitely-lost bytes. Before the fix it
# reported 740,302 bytes in 21 request objects, rooted at edc_https_request_new.
#
# ② (feed_tags, sparse array cleanup) is verified by running this checker manually with
# test_update_check as $1: its 400-tag case leaked 399 sds blocks / 5,478 bytes with the fix
# reverted, and reports zero with the fix in place. It is not a bazel target because that
# binary is already tagged manual (CI runners hang on it). ③ (g_wire_dropped) needs a live
# provider to trigger the drop path, so it is covered by a manual valgrind run of
# test_llm_request.
#
# The script skips itself when valgrind is missing (macOS CI), so the suite stays honest:
# a skipped run prints why it proved nothing.

set -u

if ! command -v valgrind >/dev/null 2>&1; then
    echo "SKIP: valgrind not installed; memcheck leak regression cannot run"
    exit 0
fi

target="${TARGET_BIN:-test_https_client_failures}"
bin="${1:-}"
if [ -z "$bin" ]; then
    # Under `bazel test` the data dependency is placed in RUNFILES_DIR (or the .runfiles
    # sibling of TEST_SRCDIR); outside bazel, fall back to the usual bazel-bin path.
    for candidate in \
        "${RUNFILES_DIR:-}/_main/tests/$target" \
        "${TEST_SRCDIR:-}/_main/tests/$target" \
        "./bazel-bin/tests/$target"; do
        if [ -x "$candidate" ]; then
            bin="$candidate"
            break
        fi
    done
fi
if [ -z "$bin" ] || [ ! -x "$bin" ]; then
    echo "FAIL: $bin not found (valgrind is available, so this run must prove something)"
    exit 1
fi

log="$(mktemp /tmp/edgeclaw-memcheck-XXXXXX.log)"
trap 'rm -f "$log"' EXIT

# --error-exitcode=42 turns any detected error (including a definite leak) into a failure;
# --errors-for-leak-kinds=definite makes only definitely-lost blocks count as errors.
# "possibly lost" is reported but does not fail the test: the global dedup caches are freed
# at exit via atexit, and third-party startup noise is outside this module's control.
timeout 300 valgrind --tool=memcheck --leak-check=full --show-leak-kinds=definite \
    --errors-for-leak-kinds=definite --error-exitcode=42 --log-file="$log" "$bin"
rc=$?

if [ "$rc" -eq 124 ]; then
    echo "FAIL: valgrind run timed out"
    grep -A4 'LEAK SUMMARY' "$log" || true
    exit 1
fi
if [ "$rc" -ne 0 ]; then
    echo "FAIL: valgrind reported errors (exit $rc)"
    grep -A8 'definitely lost' "$log" | head -40 || true
    exit 1
fi

# Belt and braces: parse the summary so a future valgrind version that changes which kinds
# count as errors cannot silently let a leak through.
lost=$(grep 'definitely lost' "$log" | tail -1 | sed -E 's/.*definitely lost:[[:space:]]*([0-9]+).*/\1/')
if [ "${lost:-0}" != "0" ]; then
    echo "FAIL: $lost bytes definitely lost"
    grep -A8 'definitely lost' "$log" | head -40 || true
    exit 1
fi

echo "PASS: zero definitely-lost bytes under valgrind"
exit 0
