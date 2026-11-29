#!/usr/bin/env bash
set -euo pipefail

RUNPIPE="${1:-../runpipe}"
TMPDIR_TEST="$(mktemp -d)"
trap 'rm -rf "$TMPDIR_TEST"' EXIT

fail() {
	printf "\033[31;1mFAIL: %s\033[0m\n" "$1" >&2
	exit 1
}

pass() {
	printf "\033[32;1mok: %s\033[0m\n" "$1"
}

# 1. Bounded tail ring-buffer (-L 1 => 1 KiB tail)
LOG="$TMPDIR_TEST/tail.log"
META="$TMPDIR_TEST/tail.meta"
set +e
"$RUNPIPE" -o "$LOG" -L 1 -M "$META" \
	/bin/sh -c 'for i in $(seq 1 200); do echo "Q_$i"; read -r line || break; done; exit 42' \
	= \
	/bin/sh -c 'while read -r line; do echo "A_$line"; done'
rc=$?
set -e
[ "$rc" -eq 42 ] || fail "expected exit 42, got $rc"
grep -q '^\[\.\.\. truncated ' "$LOG" || fail "expected truncation header in bounded tail log"
grep -q 'A_Q_200' "$LOG" || fail "expected final tail message A_Q_200 in bounded log"
if grep -q 'Q_1$' "$LOG"; then
	fail "expected head message Q_1 to be evicted from 1 KiB tail log"
fi
grep -q '^exitcode: 42$' "$META" || fail "expected exitcode: 42 in meta"
grep -q '^bytes-transferred: [1-9]' "$META" || fail "expected non-zero bytes-transferred in meta"
pass "bounded tail ring-buffer (-L)"

# 2. Validator grace termination (-G 0.2): stuck validator is killed promptly after solution exits
t0=$(date +%s%3N)
set +e
"$RUNPIPE" -G 0.2 \
	/bin/sh -c 'sleep 30; exit 42' \
	= \
	/bin/sh -c 'exit 0' >/dev/null 2>"$TMPDIR_TEST/grace.err"
rc=$?
set -e
t1=$(date +%s%3N)
elapsed=$((t1 - t0))
[ "$rc" -ne 42 ] || fail "stuck validator should have been terminated, not exited 42"
[ "$elapsed" -lt 2500 ] || fail "validator grace took too long (${elapsed}ms)"
grep -q 'validator did not exit' "$TMPDIR_TEST/grace.err" || fail "expected validator grace warning in stderr"
pass "validator grace termination (-G)"

# 3. Interactive --streamsize (-s 1): solution flooding stdout is killed
set +e
"$RUNPIPE" -s 1 -o "$TMPDIR_TEST/ole.log" \
	/bin/sh -c 'cat >/dev/null; exit 42' \
	= \
	/bin/sh -c 'yes DOMjudge_flood_line' >/dev/null 2>"$TMPDIR_TEST/ole.err"
rc=$?
set -e
[ "$rc" -eq 42 ] || fail "expected validator exit 42 after OLE kill, got $rc"
grep -q 'output limit exceeded' "$TMPDIR_TEST/ole.err" || fail "expected output limit exceeded warning"
pass "interactive --streamsize enforcement (-s)"
