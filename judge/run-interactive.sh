#!/bin/bash

# Run wrapper-script to be called from 'testcase_run.sh'.
#
# This script is meant to simplify writing interactive problems where the
# contestants' solution bi-directionally communicates with a jury program, e.g.
# while playing a two player game.
#
# Usage: $0 <testin> <progout> <testout> <metafile> <feedbackdir> <program>...
#
# <testin>      File containing test-input.
# <testout>     File containing test-output.
# <progout>     File where to write solution output. Note: this is unused.
# <feedbackdir> Directory to write jury feedback files to.
# <program>     Command and options of the program to be run.

# A jury-written program called 'runjury' should be available; this program
# will normally be compiled by the build script in the validator directory.
# This program should communicate with the contestants' program to provide
# input and read output via stdin/stdout. This wrapper script handles the setup
# of bi-directional pipes. The jury program should accept the following calling
# syntax:
#
#    runjury <testin> <testout> <feedbackdir> < <output of the program>
#
# The jury program should exit with exitcode 42 if the submissions is accepted,
# 43 otherwise.

TESTIN="$1";  shift
PROGOUT="$1"; shift
TESTOUT="$1"; shift
META="$1"; shift
FEEDBACK="$1"; shift

MYDIR="$(dirname $0)"

# Split incoming `[sudo] runguard [opts...] -- <solution...>` at `--` so we can
# pass interactive options directly to runguard and run both validator and
# solution under a single runguard supervisor.
RUNGUARD_ARGS=()
SOLUTION_ARGS=()
found_sep=0
for arg in "$@"; do
	if [ "$found_sep" -eq 0 ] && [ "$arg" = "--" ]; then
		found_sep=1
		continue
	fi
	if [ "$found_sep" -eq 0 ]; then
		RUNGUARD_ARGS+=("$arg")
	else
		SOLUTION_ARGS+=("$arg")
	fi
done

if [ "$found_sep" -eq 1 ]; then
	LOGSIZE_OPT=()
	if [ -n "${FILELIMIT:-}" ]; then
		LOGSIZE_OPT=("--interaction-logsize=$FILELIMIT")
	fi
	exec "${RUNGUARD_ARGS[@]}" \
		--interactive \
		--interaction-log="$PROGOUT" \
		"${LOGSIZE_OPT[@]}" \
		--validator-meta="$META" \
		-- \
		"$MYDIR/runjury" "$TESTIN" "$TESTOUT" "$FEEDBACK" = "${SOLUTION_ARGS[@]}"
else
	# Fallback if invoked without a runguard `--` separator.
	exec ../../dj-bin/runpipe ${DEBUG:+-v} -M "$META" -o "$PROGOUT" \
		"$MYDIR/runjury" "$TESTIN" "$TESTOUT" "$FEEDBACK" = "$@"
fi
