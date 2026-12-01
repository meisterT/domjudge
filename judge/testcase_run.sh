#!/bin/sh

# Script to test (run and compare) submissions with a single testcase
#
# Usage: $0 <testdata.in> <testdata.out> <timelimit> <workdir>
#           <run> <compare> <compare-args>
#
# <testdata.in>     File containing test-input with absolute pathname.
# <testdata.out>    File containing test-output with absolute pathname.
# <timelimit>       Timelimit in seconds, optionally followed by ':' and
#                   the hard limit to kill still running submissions.
# <workdir>         Directory where to execute submission in a chroot-ed
#                   environment. For best security leave it as empty as possible.
#                   Certainly do not place output-files there!
# <run>             Absolute path to run script to use.
# <compare>         Absolute path to compare script to use, optional.
# <compare-args>    Arguments to pass to compare script, optional.
#
# Default run and compare scripts can be configured in the database.
#
# Exit automatically, whenever a simple command fails and trap it:
set -e
trap 'cleanup ; error' EXIT

cleanup ()
{
	# Remove some copied files to save disk space
	if [ "$WORKDIR" ]; then
		if [ -e "$WORKDIR/../../dj-bin/runpipe" ]; then
			rm -f "$WORKDIR/../../dj-bin/runpipe" 2> /dev/null || true
		fi

		# Replace copied testdata by symlinks to reduce disk usage
		if [ "${TESTIN_COPIED:-0}" -eq 1 ] && [ -f "$WORKDIR/testdata.in" ]; then
			rm -f "$WORKDIR/testdata.in"
			ln -s "$TESTIN" "$WORKDIR/testdata.in"
		fi
		if [ "${TESTOUT_COPIED:-0}" -eq 1 ] && [ -f "$WORKDIR/testdata.out" ]; then
			rm -f "$WORKDIR/testdata.out"
			ln -s "$TESTOUT" "$WORKDIR/testdata.out"
		fi

		# Remove access to workdir for next runs
		chmod go= "$WORKDIR"
	fi

	# Copy runguard and program stderr to system output. The display is
	# truncated to normal size in the jury web interface.
	if [ -s runguard.err ]; then
		echo  "********** runguard stderr follows **********" >> system.out
		cat runguard.err >> system.out
	fi
}

cleanexit ()
{
	set +e
	trap - EXIT

	cleanup

	logmsg $LOG_DEBUG "exiting with status '$1'"
	exit $1
}

# Runs command without error trapping and check exitcode
runcheck ()
{
	logmsg $LOG_DEBUG "runcheck: $*"
	set +e
	"$@"
	exitcode=$?
	set -e
}

# Error and logging functions
# shellcheck disable=SC1090
. "$DJ_LIBDIR/lib.error.sh"


CPUSET=""
CPUSET_OPT=""
# Do argument parsing
OPTIND=1 # reset if necessary
while getopts "n:" opt; do
	case $opt in
		n)
			CPUSET="$OPTARG"
			;;
		:)
			echo "Option -$OPTARG requires an argument." >&2
			;;
		*)
			echo "Invalid option specified." >&2
			exit 1
			;;
	esac
done
# Shift any of the arguments out of the way
shift $((OPTIND-1))
[ "$1" = "--" ] && shift

if [ -r /proc/sys/kernel/hostname ]; then
	read -r HOSTNAME_SHORT < /proc/sys/kernel/hostname
else
	HOSTNAME_SHORT="$(hostname)"
fi
HOSTNAME_SHORT="${HOSTNAME_SHORT%%.*}"

if [ -n "$CPUSET" ]; then
	CPUSET_OPT="-P $CPUSET"
	LOGFILE="$DJ_LOGDIR/judge.${HOSTNAME_SHORT}-$CPUSET.log"
else
	LOGFILE="$DJ_LOGDIR/judge.${HOSTNAME_SHORT}.log"
fi

# Logging:
LOGLEVEL=$LOG_DEBUG
PROGNAME="${0##*/}"

# Check for judge backend debugging:
if [ "$DEBUG" ]; then
	export DEBUG
	export VERBOSE=$LOG_DEBUG
	logmsg $LOG_NOTICE "debugging enabled, DEBUG='$DEBUG'"
else
	export VERBOSE=$LOG_ERR
fi

# Location of scripts/programs:
SCRIPTDIR="$DJ_LIBJUDGEDIR"
GAINROOT="sudo -n"
RUNGUARD="$DJ_BINDIR/runguard"
RUNPIPE="$DJ_BINDIR/runpipe"
PROGRAM="execdir/program"

logmsg $LOG_INFO "starting '$0', PID = $$"

[ $# -ge 4 ] || error "not enough arguments. See script-code for usage."
TESTIN="$1";    shift
TESTOUT="$1";   shift
TIMELIMIT="$1"; shift
WORKDIR="$1";   shift
RUN_SCRIPT="$1";
COMPARE_SCRIPT="$2";
COMPARE_ARGS="$3";
logmsg $LOG_DEBUG "arguments: '$TESTIN' '$TESTOUT' '$TIMELIMIT' '$WORKDIR'"
logmsg $LOG_DEBUG "optionals: '$RUN_SCRIPT' '$COMPARE_SCRIPT' '$COMPARE_ARGS'"

[ -r "$TESTIN"  ] || error "test-input not found: $TESTIN"
[ -r "$TESTOUT" ] || error "test-output not found: $TESTOUT"
if [ ! -d "$WORKDIR" ] || [ ! -w "$WORKDIR" ] || [ ! -x "$WORKDIR" ]; then
	error "Workdir not found or not writable: $WORKDIR"
fi
if [ -z "$COMPARE_SCRIPT" ]; then
	export COMBINED_RUN_COMPARE=1
else
	export COMBINED_RUN_COMPARE=0
fi
[ -x "$WORKDIR/$PROGRAM" ] || error "submission program not found or not executable: '$WORKDIR/$PROGRAM'"
[ -x "$RUN_SCRIPT" ] || error "run script not found or not executable: $RUN_SCRIPT"
[ -x "$RUNGUARD" ] || error "runguard not found or not executable: $RUNGUARD"
if [ ! -x "$COMPARE_SCRIPT" ] && [ $COMBINED_RUN_COMPARE -eq 0 ]; then
	error "compare script not found or not executable: $COMPARE_SCRIPT"
fi

cd -P "$WORKDIR"

# Get the last two directory entries of $PWD
PARENT_DIR="${PWD%/*}"
PREFIX="/${PARENT_DIR##*/}/${PWD##*/}"

# Make testing/execute dir accessible for RUNUSER:
chmod a+x "$WORKDIR" "$WORKDIR/execdir"

# Create files which are expected to exist:
: >> system.out                  # Judging system output (info/debug/error)
: >> program.out                 # Program output
: >> program.err                 # Program stderr (for extra information)
: >> program.meta                # Metadata
: >> runguard.err                # Runguard stderr
: >> compare.meta                # Compare runguard metadata
: >> compare.err                 # Compare runguard stderr

logmsg $LOG_INFO "setting up testing (chroot) environment"

# Hardlink the testdata input (fall back to copy across filesystems)
TESTIN_COPIED=0
ln "$TESTIN" "$WORKDIR/testdata.in" 2>/dev/null || { cp "$TESTIN" "$WORKDIR/testdata.in" && TESTIN_COPIED=1; }

if [ ! -d ../../bin ] || [ ! -d ../../dev ]; then
	# shellcheck disable=SC2174
	mkdir -p -m 0711 ../../bin ../../dev
fi
if [ $COMBINED_RUN_COMPARE -eq 1 ]; then
	if [ ! -d ../../dj-bin ]; then
		# shellcheck disable=SC2174
		mkdir -p -m 0711 ../../dj-bin
	fi
	# copy a support program for interactive problems:
	cp -pL "$RUNPIPE" ../../dj-bin/runpipe
	chmod a+rx        ../../dj-bin/runpipe
fi

# If we need to create a writable temp directory, do so
if [ "$CREATE_WRITABLE_TEMP_DIR" ]; then
	export TMPDIR="$PREFIX/write_tmp"
	# shellcheck disable=SC2174
	mkdir -m 777 -p "$WORKDIR/write_tmp"
fi

# Run the solution program (within a restricted environment):
logmsg $LOG_INFO "running program"

RUNARGS="testdata.in program.out"
if [ $COMBINED_RUN_COMPARE -eq 1 ]; then
	# A combined run and compare script may now already need the
	# feedback directory, and perhaps access to the test answers (but
	# only the original that lives outside the chroot).
	mkdir feedback
	RUNARGS="$RUNARGS $TESTOUT compare.meta feedback"
fi

exitcode=0
# To suppress false positive of FILELIMIT misspelling of TIMELIMIT:
# shellcheck disable=SC2153
runcheck "$RUN_SCRIPT" $RUNARGS \
	$GAINROOT "$RUNGUARD" ${DEBUG:+-v -V "DEBUG=$DEBUG"} ${TMPDIR:+ -V "TMPDIR=$TMPDIR"} $CPUSET_OPT \
	-r "$PWD/../.." \
	--nproc=$PROCLIMIT \
	--no-core --streamsize=$FILELIMIT \
	--user="$RUNUSER" --group="$RUNGROUP" \
	--walltime=$TIMELIMIT --cputime=$TIMELIMIT \
	--memsize=$MEMLIMIT --filesize=$FILELIMIT \
	--stderr=program.err --outmeta=program.meta -- \
	"$PREFIX/$PROGRAM" 2>runguard.err

if [ "$CREATE_WRITABLE_TEMP_DIR" ]; then
	# Revoke access to the TMPDIR as security measure
	chown -R "$(id -un):" "$TMPDIR"
	chmod -R go= "$TMPDIR"
fi

if [ $COMBINED_RUN_COMPARE -eq 0 ]; then
	# We first compare the output, so that even if the submission gets a
	# timelimit exceeded or runtime error verdict later, the jury can
	# still view the diff with what the submission produced.
	logmsg $LOG_INFO "comparing output"

	# Hardlink testdata output, only after program has run (fall back to copy across filesystems)
	TESTOUT_COPIED=0
	ln "$TESTOUT" "$WORKDIR/testdata.out" 2>/dev/null || { cp "$TESTOUT" "$WORKDIR/testdata.out" && TESTOUT_COPIED=1; }

	logmsg $LOG_DEBUG "starting compare script '$COMPARE_SCRIPT'"

	exitcode=0
	# Create dir for feedback files and make it writable for $RUNUSER
	mkdir feedback
	chmod a+w feedback

	runcheck $GAINROOT "$RUNGUARD" ${DEBUG:+-v} $CPUSET_OPT -u "$RUNUSER" -g "$RUNGROUP" \
		-m $SCRIPTMEMLIMIT -t $SCRIPTTIMELIMIT --no-core \
		-f $SCRIPTFILELIMIT -s $SCRIPTFILELIMIT -M compare.meta -- \
		"$COMPARE_SCRIPT" testdata.in testdata.out feedback/ $COMPARE_ARGS < program.out \
				  >compare.tmp 2>&1
fi

# Make sure that all feedback files are owned by the current
# user/group, so that we can append content.
$GAINROOT chown -R "$(id -un):" "$WORKDIR/feedback"
chmod -R go-w feedback

# Make sure that feedback file exists, since we assume this later.
if [ ! -f feedback/judgemessage.txt ]; then
	: >> feedback/judgemessage.txt
fi

# Append output validator error messages
# TODO: display extra
if [ -s feedback/judgeerror.txt ]; then
	printf "\\n---------- output validator (error) messages ----------\\n" >> feedback/judgemessage.txt
	cat feedback/judgeerror.txt >> feedback/judgemessage.txt
fi

compare_time_result=""
compare_validator_exited_first=""
compare_exitcode=""
if [ -r compare.meta ]; then
	while IFS=: read -r key val || [ -n "$key" ]; do
		val="${val# }"
		case "$key" in
			time-result)            compare_time_result="$val" ;;
			validator-exited-first) compare_validator_exited_first="$val" ;;
			exitcode)               compare_exitcode="$val" ;;
		esac
	done < compare.meta
fi

logmsg $LOG_DEBUG "checking compare script exit-status: $exitcode"
case "$compare_time_result" in
	*timelimit*)
		logmsg $LOG_ERR "Comparing aborted after $SCRIPTTIMELIMIT seconds, compare script output:\\n$(cat compare.tmp)"
		cleanexit ${E_COMPARE_ERROR:-1}
		;;
esac
# Append output validator stdin/stderr - display extra?
if [ -s compare.tmp ]; then
	printf "\\n---------- output validator stdout/stderr messages ----------\\n" >> feedback/judgemessage.txt
	cat compare.tmp >> feedback/judgemessage.txt
fi
if [ $exitcode -ne 42 ] && [ $exitcode -ne 43 ]; then
	logmsg $LOG_ERR "Comparing failed with exitcode $exitcode, compare script output:\\n$(cat feedback/judgemessage.txt)"
	cleanexit ${E_COMPARE_ERROR:-1}
fi

# Check for errors from running the program:
if [ ! -r program.meta ]; then
	error "'program.meta' not readable"
fi
logmsg $LOG_DEBUG "checking program run exit-status"
# There's no POSIX sh YAML parser, and the format is rigid enough that we
# can parse it with a single read loop here without spawning grep/sed.
timeused=""
program_cputime=""
program_walltime=""
program_exit=""
program_stdout=""
program_stderr=""
memory_bytes=""
program_time_result=""
program_output_truncated=""
while IFS=: read -r key val || [ -n "$key" ]; do
	val="${val# }"
	case "$key" in
		time-used)        timeused="$val" ;;
		cpu-time)         program_cputime="$val" ;;
		wall-time)        program_walltime="$val" ;;
		exitcode)         program_exit="$val" ;;
		stdout-bytes)     program_stdout="$val" ;;
		stderr-bytes)     program_stderr="$val" ;;
		memory-bytes)     memory_bytes="$val" ;;
		time-result)      program_time_result="$val" ;;
		output-truncated) program_output_truncated="$val" ;;
	esac
done < program.meta
resourceinfo="\
runtime: ${program_cputime}s cpu, ${program_walltime}s wall
memory used: ${memory_bytes} bytes"

if [ $COMBINED_RUN_COMPARE -eq 1 ] && [ "$compare_validator_exited_first" = "true" ] && [ "$compare_exitcode" = "43" ] ; then
	# For interactive problems with combined run/compare scripts, a
	# WA may override TLE and RTE.
	# FIXME: Maybe we are interested in when what program exited. If so, we
	# can write this to compare.meta
	case "$program_time_result" in
		*timelimit*)
			echo "Timelimit exceeded, but validator exited first with WA." >>system.out
			;;
		*)
			if [ "$program_exit" != "0" ]; then
				echo "Non-zero exitcode $program_exit, but validator exited first with WA." >>system.out
			fi
			;;
	esac
	echo "$resourceinfo" >>system.out
	cleanexit ${E_WRONG_ANSWER:-1}
fi

case "$program_time_result" in
	*timelimit*)
		echo "Timelimit exceeded." >>system.out
		echo "$resourceinfo" >>system.out
		cleanexit ${E_TIMELIMIT:-1}
		;;
esac
if [ "$program_exit" != "0" ]; then
	echo "Non-zero exitcode $program_exit" >>system.out
	echo "$resourceinfo" >>system.out
	cleanexit ${E_RUN_ERROR:-1}
fi

case ",$program_output_truncated," in
	*,stdout,*)
		echo "Output limit exceeded: $program_stdout > $((FILELIMIT*1024))" >>system.out
		echo "$resourceinfo" >>system.out
		cleanexit ${E_OUTPUT_LIMIT:-1}
		;;
esac

if [ $exitcode -eq 42 ]; then
	echo "Correct!" >>system.out
	echo "$resourceinfo" >>system.out
	cleanexit ${E_CORRECT:-1}
elif [ $exitcode -eq 43 ]; then
	# Special case detect no-output:
	if [ ! -s program.out ] && [ $COMBINED_RUN_COMPARE -eq 0 ];  then
		echo "Program produced no output." >>system.out
		echo "$resourceinfo" >>system.out
		cleanexit ${E_NO_OUTPUT:-1}
	fi
	echo "Wrong answer." >>system.out
	echo "$resourceinfo" >>system.out
	cleanexit ${E_WRONG_ANSWER:-1}
fi

# This should never be reached
exit ${E_INTERNAL_ERROR:-1}
