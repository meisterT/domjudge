/*
   runguard -- run command with restrictions.

   Part of the DOMjudge Programming Contest Jury System and licensed
   under the GNU GPL. See README and COPYING for details.

   Multiple minor improvements ported from the DOMjudge-ETH tree.

   Based on an idea from the timeout program, written by Wietse Venema
   as part of The Coroner's Toolkit.


   Program specifications:

   This program will run the specified command in a separate process
   group (session) and apply the restrictions as specified after
   forking, before executing the command.

   The stdin and stdout streams are passed to the command and runguard
   does not read or write to these. Error and verbose messages from
   runguard are by default written to stderr, hence mixed with stderr
   output of the command, unless that is optionally redirected to file.

   The command and its children are sent a SIGTERM after the runtime
   has passed, followed by a SIGKILL after 'killdelay'. The program is
   considered to have finished when the main program thread exits. At
   that time any children still running are killed.
 */

#include "config.h"

/* Some system/site specific config: VALID_USERS, CHROOT_PREFIX */
#include "runguard-config.h"

#include <sys/types.h>
#include <sys/wait.h>
#include <sys/param.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <csignal>
#include <cstdlib>
#include <mntent.h>
#include <unistd.h>
#include <cstring>
#include <cstdarg>
#include <cstdio>
#include <getopt.h>
#include <fnmatch.h>
#include <regex.h>
#include <pwd.h>
#include <grp.h>
#include <ctime>
#include <cmath>
#include <climits>
#include <cinttypes>
#include <libcgroup.h>
#include <sched.h>
#include <sys/sysinfo.h>
#include <vector>
#include <string>
#include <chrono>
#include <fstream>
#include "interaction_log.h"
#include "runguard_ebpf.h"

#define PROGRAM "runguard"
#define VERSION DOMJUDGE_VERSION "/" REVISION

#define max(x,y) ((x) > (y) ? (x) : (y))
#define min(x,y) ((x) < (y) ? (x) : (y))

/* Array indices for input/output file descriptors as used by pipe() */
#define PIPE_IN  1
#define PIPE_OUT 0

#define BUF_SIZE 4*1024

/* Types of time for writing to file. */
#define WALL_TIME_TYPE 0
#define CPU_TIME_TYPE  1

/* Strings to write to file when exceeding no/soft/hard/both limits. */
const char output_timelimit_str[4][16] = {
	"",
	"soft-timelimit",
	"hard-timelimit",
	"hard-timelimit"
};
/* Bitmask of soft/hard timelimit (used in array above and
 * {wall,cpu}timelimit_reached variabled below). */
const int soft_timelimit = 1;
const int hard_timelimit = 2;

const struct timespec killdelay = { 0, 100000000L }; /* 0.1 seconds */
const struct timespec cg_delete_delay = { 0, 10000000L }; /* 0.01 seconds */

extern int errno;

const int exit_failure = -1;

char  *progname;
char  *cmdname;
char **cmdargs;
char  *rootdir;
char  *rootchdir;
char  *stdoutfilename;
char  *stderrfilename;
char  *metafilename;
std::vector<std::string> environment_variables;
FILE  *metafile;

char  cgroupname[255];
const char *cpuset;

/* Linux Out-Of-Memory adjustment for current process. */
#define OOM_PATH_NEW "/proc/self/oom_score_adj"
#define OOM_PATH_OLD "/proc/self/oom_adj"
#define OOM_RESET_VALUE 0

char *runuser;
char *rungroup;
int runuid;
int rungid;
int use_root;
int use_walltime;
int use_cputime;
int use_user;
int use_group;
int redir_stdout;
int redir_stderr;
int limit_streamsize;
int outputmeta;
int outputtimetype;
int no_coredump;
int preserve_environment;
int be_verbose;
int be_quiet;
int show_help;
int show_version;
int in_error_handling = 0;

bool interactive_mode = false;
bool is_runpipe_compat = false;
std::string interaction_log_file;
size_t interaction_logsize = 0;
std::string validator_meta_file;
double validator_grace = 2.0;
int disable_ebpf = 0;
int require_ebpf = 0;

bool is_cgroup_v2 = false;

double walltimelimit[2], cputimelimit[2]; /* in seconds, soft and hard limits */
int walllimit_reached, cpulimit_reached; /* 1=soft, 2=hard, 3=both limits reached */
rlim_t memsize;
rlim_t filesize;
rlim_t nproc;
size_t streamsize;
int use_splice;

pid_t child_pid = -1;
pid_t validator_pid = -1;

int received_signal = -1;
int signal_pipe[2] = {-1, -1};

int child_pipefd[3][2];
int child_redirfd[3];
bool use_direct_fd[3] = {false, false, false};
off_t direct_fd_start_size[3] = {0, 0, 0};

struct timeval progstarttime, starttime, endtime;
struct tms startticks, endticks;

struct option const long_opts[] = {
	{"root",       required_argument, nullptr,         'r'},
	{"user",       required_argument, nullptr,         'u'},
	{"group",      required_argument, nullptr,         'g'},
	{"chdir",      required_argument, nullptr,         'd'},
	{"walltime",   required_argument, nullptr,         't'},
	{"cputime",    required_argument, nullptr,         'C'},
	{"memsize",    required_argument, nullptr,         'm'},
	{"filesize",   required_argument, nullptr,         'f'},
	{"nproc",      required_argument, nullptr,         'p'},
	{"cpuset",     required_argument, nullptr,         'P'},
	{"no-core",    no_argument,       nullptr,         'c'},
	{"stdout",     required_argument, nullptr,         'o'},
	{"stderr",     required_argument, nullptr,         'e'},
	{"streamsize", required_argument, nullptr,         's'},
	{"environment",no_argument,       nullptr,         'E'},
	{"variable",   required_argument, nullptr,         'V'},
	{"outmeta",    required_argument, nullptr,         'M'},
	{"interactive",no_argument,       nullptr,         'I'},
	{"interaction-log", required_argument, nullptr,    'O'},
	{"interaction-logsize", required_argument, nullptr,'L'},
	{"validator-meta",  required_argument, nullptr,    'W'},
	{"validator-grace", required_argument, nullptr,    'G'},
	{"no-ebpf",    no_argument,       &disable_ebpf,    1 },
	{"require-ebpf",no_argument,      &require_ebpf,    1 },
	{"verbose",    no_argument,       nullptr,         'v'},
	{"quiet",      no_argument,       nullptr,         'q'},
	{"help",       no_argument,       &show_help,       1 },
	{"version",    no_argument,       &show_version,    1 },
	{ nullptr,     0,                 nullptr,          0 }
};

void warning(   const char *, ...) __attribute__((format (printf, 1, 2)));
void verbose(   const char *, ...) __attribute__((format (printf, 1, 2)));
void error(int, const char *, ...) __attribute__((format (printf, 2, 3)));
void write_meta(const char *, const char *, ...) __attribute__((format (printf, 2, 3)));

void warning(const char *format, ...)
{
	va_list ap;
	va_start(ap,format);

	if ( ! be_quiet ) {
		fprintf(stderr,"%s: warning: ",progname);
		vfprintf(stderr,format,ap);
		fprintf(stderr,"\n");
	}

	va_end(ap);
}

void verbose(const char *format, ...)
{
	va_list ap;
	va_start(ap,format);

	if ( ! be_quiet && be_verbose ) {
        struct timeval currtime{};
		gettimeofday(&currtime,nullptr);
		double runtime = (currtime.tv_sec  - progstarttime.tv_sec ) +
		                 (currtime.tv_usec - progstarttime.tv_usec)*1E-6;
		fprintf(stderr,"%s [%d @ %10.6lf]: verbose: ",progname,getpid(),runtime);
		vfprintf(stderr,format,ap);
		fprintf(stderr,"\n");
	}

	va_end(ap);
}

void error(int errnum, const char *format, ...)
{
	// Silently ignore errors that happen while handling other errors.
	if (in_error_handling) return;
	in_error_handling = 1;

	va_list ap;
	va_start(ap,format);

	/*
	 * Make sure the signal handler for these (terminate()) does not
	 * interfere, we are exiting now anyway.
	 */
	sigset_t sigs;
	sigemptyset(&sigs);
	sigaddset(&sigs, SIGALRM);
	sigaddset(&sigs, SIGTERM);
	sigprocmask(SIG_BLOCK, &sigs, nullptr);

	/* First print to string to be able to reuse the message. */
	size_t errlen = strlen(progname)+255;
	if ( format!=nullptr ) errlen += strlen(format);

	char *errstr = (char *)malloc(errlen);
	if ( errstr==nullptr ) abort();

	sprintf(errstr,"%s",progname);
	size_t errpos = strlen(errstr);

	if ( format!=nullptr ) {
		snprintf(errstr+errpos,errlen-errpos,": ");
		errpos += 2;
		vsnprintf(errstr+errpos,errlen-errpos,format,ap);
		errpos += strlen(errstr+errpos);
	}
	if ( errnum!=0 ) {
		/* Special case libcgroup error codes. */
		if ( errnum==ECGOTHER ) {
			snprintf(errstr+errpos,errlen-errpos,": libcgroup");
			errpos += strlen(errstr+errpos);
			errnum = errno;
		}
		if ( errnum>=ECGROUPNOTCOMPILED && errnum<=ECGROUPNOTCOMPILED ) {
			snprintf(errstr+errpos,errlen-errpos,": %s",cgroup_strerror(errnum));
		} else {
			snprintf(errstr+errpos,errlen-errpos,": %s",strerror(errnum));
		}
		errpos += strlen(errstr+errpos);
	}
	if ( format==nullptr && errnum==0 ) {
		snprintf(errstr+errpos,errlen-errpos,": unknown error");
	}

	fprintf(stderr,"%s\nTry `%s --help' for more information.\n",errstr,progname);
	va_end(ap);

	write_meta("internal-error","%s",errstr);
	if ( outputmeta && metafile != nullptr && fclose(metafile)!=0 ) {
		fprintf(stderr,"\nError writing to metafile '%s'.\n",metafilename);
	}

	/* Make sure that all children are killed before terminating */
	if ( child_pid > 0 || validator_pid > 0 ) {
		verbose("sending SIGKILL");
		if ( child_pid > 0 && kill(-child_pid,SIGKILL)!=0 && errno!=ESRCH ) {
			fprintf(stderr,"unable to send SIGKILL to children while terminating "
					"due to previous error: %s\n", strerror(errno));
			/*
			 * continue, there is not much we can do here.
			 * In the worst case, this will trigger an error
			 * in testcase_run.sh, as the runuser may still be
			 * running processes
			 */
		}
		if ( validator_pid > 0 && kill(-validator_pid,SIGKILL)!=0 && errno!=ESRCH ) {
			fprintf(stderr,"unable to send SIGKILL to validator while terminating "
					"due to previous error: %s\n", strerror(errno));
		}

		/* Wait a while to make sure the process is killed by now. */
		nanosleep(&killdelay,nullptr);
	}

	exit(exit_failure);
}

void write_meta(const char *key, const char *format, ...)
{
	if ( !outputmeta ) return;

	va_list ap;
	va_start(ap,format);

	if ( fprintf(metafile,"%s: ",key)<=0 ) {
		outputmeta = 0;
		error(0,"cannot write to file `%s'",metafilename);
	}
	if ( vfprintf(metafile,format,ap)<0 ) {
		outputmeta = 0;
		error(0,"cannot write to file `%s'(vfprintf)",metafilename);
	}
	if ( fprintf(metafile,"\n")<=0 ) {
		outputmeta = 0;
		error(0,"cannot write to file `%s'",metafilename);
	}

	va_end(ap);
}

void version(const char *prog, const char *vers)
{
	printf("\
%s -- part of DOMjudge version %s\n\
Written by the DOMjudge developers\n\n\
DOMjudge comes with ABSOLUTELY NO WARRANTY.  This is free software, and you\n\
are welcome to redistribute it under certain conditions.  See the GNU\n\
General Public Licence for details.\n", prog, vers);
	exit(0);
}

void usage()
{
	printf("\
Usage: %s [OPTION]... COMMAND...\n\
Run COMMAND with restrictions.\n\
\n", progname);
	printf("\
  -r, --root=ROOT        run COMMAND with root directory set to ROOT\n\
  -u, --user=USER        run COMMAND as user with username or ID USER\n\
  -g, --group=GROUP      run COMMAND under group with name or ID GROUP\n\
  -d, --chdir=DIR        change to directory DIR after setting root directory\n\
  -t, --walltime=TIME    kill COMMAND after TIME wallclock seconds\n\
  -C, --cputime=TIME     set maximum CPU time to TIME seconds\n\
  -m, --memsize=SIZE     set total memory limit to SIZE kB\n\
  -f, --filesize=SIZE    set maximum created filesize to SIZE kB;\n");
	printf("\
  -p, --nproc=N          set maximum no. processes to N\n\
  -P, --cpuset=ID        use only processor number ID (or set, e.g. \"0,2-3\")\n\
  -c, --no-core          disable core dumps\n\
  -o, --stdout=FILE      redirect COMMAND stdout output to FILE\n\
  -e, --stderr=FILE      redirect COMMAND stderr output to FILE\n\
  -s, --streamsize=SIZE  truncate COMMAND stdout/stderr streams at SIZE kB\n\
  -E, --environment      preserve environment variables (default only PATH)\n\
  -V, --variable         add additional environment variables\n\
                           (in form KEY=VALUE;KEY2=VALUE2); may be passed\n\
                           multiple times\n\
  -M, --outmeta=FILE     write metadata (runtime, exitcode, etc.) to FILE\n\
  -I, --interactive      run VALIDATOR [ARGS...] = SOLUTION [ARGS...] interactively\n\
  -O, --interaction-log=FILE\n\
                         write timestamped interaction log to FILE\n\
  -L, --interaction-logsize=SIZE\n\
                         limit interaction log tail ring-buffer to SIZE kB\n\
  -W, --validator-meta=FILE\n\
                         write validator/interaction metadata to FILE\n\
  -G, --validator-grace=TIME\n\
                         seconds to wait for validator exit after solution (default 2.0)\n\
      --no-ebpf          disable eBPF pipe tap; always use userspace proxy\n\
      --require-ebpf     fail if eBPF pipe tap cannot be loaded/attached\n");
	printf("\
  -v, --verbose          display some extra warnings and information\n\
  -q, --quiet            suppress all warnings and verbose output\n\
      --help             display this help and exit\n\
      --version          output version information and exit\n");
	printf("\n\
Note that root privileges are needed for the `root' and `user' options.\n\
If `user' is set, then `group' defaults to the same to prevent security\n\
issues, since otherwise the process would retain group root permissions.\n\
The COMMAND path is relative to the changed ROOT directory if specified.\n\
TIME may be specified as a float; two floats separated by `:' are treated\n\
as soft and hard limits. The runtime written to file is that of the last\n\
of wall/cpu time options set, and defaults to CPU time when neither is set.\n\
When run setuid without the `user' option, the user ID is set to the\n\
real user ID.\n");
	exit(0);
}

void output_exit_time(int exitcode, double cpudiff)
{
	verbose("command exited with exitcode %d",exitcode);
	write_meta("exitcode","%d",exitcode);

	if (received_signal != -1) {
		write_meta("signal", "%d", received_signal);
	}

	double walldiff = (endtime.tv_sec  - starttime.tv_sec ) +
	                  (endtime.tv_usec - starttime.tv_usec)*1E-6;

	unsigned long ticks_per_second = sysconf(_SC_CLK_TCK);
	double userdiff = (double)(endticks.tms_cutime - startticks.tms_cutime) / ticks_per_second;
	double sysdiff  = (double)(endticks.tms_cstime - startticks.tms_cstime) / ticks_per_second;

	write_meta("wall-time","%.3f", walldiff);
	write_meta("user-time","%.3f", userdiff);
	write_meta("sys-time", "%.3f", sysdiff);
	write_meta("cpu-time", "%.3f", cpudiff);

	verbose("runtime is %.3f seconds real, %.3f user, %.3f sys",
	        walldiff, userdiff, sysdiff);

	if ( use_walltime && walldiff > walltimelimit[0] ) {
		walllimit_reached |= soft_timelimit;
		warning("timelimit exceeded (soft wall time)");
	}

	if ( use_cputime && cpudiff > cputimelimit[0] ) {
		cpulimit_reached |= soft_timelimit;
		warning("timelimit exceeded (soft cpu time)");
	}

	int timelimit_reached = 0;
	switch ( outputtimetype ) {
	case WALL_TIME_TYPE:
		write_meta("time-used","wall-time");
		timelimit_reached = walllimit_reached;
		break;
	case CPU_TIME_TYPE:
		write_meta("time-used","cpu-time");
		timelimit_reached = cpulimit_reached;
		break;
	default:
		error(0,"cannot write unknown time type `%d' to file",outputtimetype);
	}

	/* Hard limitlimit reached always has precedence. */
	if ( (walllimit_reached | cpulimit_reached) & hard_timelimit ) {
		timelimit_reached |= hard_timelimit;
	}

	write_meta("time-result","%s",output_timelimit_str[timelimit_reached]);
}

void check_remaining_procs()
{
	char path[1024];
	if (is_cgroup_v2) {
		snprintf(path, 1023, "/sys/fs/cgroup/%s/cgroup.procs", cgroupname);
	} else {
		snprintf(path, 1023, "/sys/fs/cgroup/cpuacct/%s/cgroup.procs", cgroupname);
	}

	FILE *file = fopen(path, "r");
	if (file == nullptr) {
		error(errno, "opening cgroups file `%s'", path);
	}

	fseek(file, 0L, SEEK_END);
	if (ftell(file) > 0) {
		error(0, "found left-over processes in cgroup controller, please check!");
	}
	if (fclose(file) != 0) error(errno, "closing file `%s'", path);
}

void output_cgroup_stats_v1(double *cputime)
{
	struct cgroup *cg;
	if ( (cg = cgroup_new_cgroup(cgroupname))==nullptr ) error(0,"cgroup_new_cgroup");

	int ret;
	if ((ret = cgroup_get_cgroup(cg)) != 0) error(ret,"get cgroup information");

	int64_t max_usage;
	struct cgroup_controller *cg_controller;
	cg_controller = cgroup_get_controller(cg, "memory");
	ret = cgroup_get_value_int64(cg_controller, "memory.memsw.max_usage_in_bytes", &max_usage);
	if ( ret!=0 ) error(ret,"get cgroup value memory.memsw.max_usage_in_bytes");

	verbose("total memory used: %" PRId64 " kB", max_usage/1024);
	write_meta("memory-bytes","%" PRId64, max_usage);

	int64_t cpu_time_int;
	cg_controller = cgroup_get_controller(cg, "cpuacct");
	ret = cgroup_get_value_int64(cg_controller, "cpuacct.usage", &cpu_time_int);
	if ( ret!=0 ) error(ret,"get cgroup value cpuacct.usage");

	*cputime = (double) cpu_time_int / 1.e9;

	cgroup_free(&cg);
}

void output_cgroup_stats_v2(double *cputime)
{
	struct cgroup *cg;
	if ( (cg = cgroup_new_cgroup(cgroupname))==NULL ) error(0,"cgroup_new_cgroup");

	int ret;
	if ((ret = cgroup_get_cgroup(cg)) != 0) error(ret,"get cgroup information");

	struct cgroup_controller *cg_controller = cgroup_get_controller(cg, "memory");
	int64_t max_usage = 0;
	ret = cgroup_get_value_int64(cg_controller, "memory.peak", &max_usage);
	if ( ret == ECGROUPVALUENOTEXIST ) {
		error(ret, "kernel too old and does not support memory.peak");
	} else if ( ret!=0 ) {
		error(ret,"get cgroup value memory.peak");
	}

	// There is no need to check swap usage, as we limit it to 0.
	verbose("total memory used: %" PRId64 " kB", max_usage/1024);
	write_meta("memory-bytes","%" PRId64, max_usage);

	struct cgroup_stat stat;
	void *handle;
	ret = cgroup_read_stats_begin("cpu", cgroupname, &handle, &stat);
	while (ret == 0) {
		verbose("cpu.stat: %s = %s", stat.name, stat.value);
		if (strcmp(stat.name, "usage_usec") == 0) {
			long long usec = strtoll(stat.value, NULL, 10);
			*cputime = usec / 1e6;
		}
		ret = cgroup_read_stats_next(&handle, &stat);
	}
	if ( ret!=ECGEOF ) error(ret,"get cgroup value cpu.stat");
	cgroup_read_stats_end(&handle);

	cgroup_free(&cg);

}

/* Temporary shorthand define for error handling. */
#define cgroup_add_value(type,name,value) \
	ret = cgroup_add_value_ ## type(cg_controller, name, value); \
	if ( ret!=0 ) error(ret,"set cgroup value " #name);

void cgroup_create()
{
	struct cgroup *cg;
	cg = cgroup_new_cgroup(cgroupname);
	if (!cg) error(0,"cgroup_new_cgroup");

	/* Set up the memory restrictions; these two options limit ram use
	   and ram+swap use. They are the same so no swapping can occur */
	struct cgroup_controller *cg_controller;
	if ( (cg_controller = cgroup_add_controller(cg, "memory"))==nullptr ) {
		error(0,"cgroup_add_controller memory");
	}

	int ret;
	if (is_cgroup_v2) {
		// TODO: do we want to set cpu.weight here as well?
		if (memsize != RLIM_INFINITY) {
			cgroup_add_value(uint64, "memory.max", memsize);
			cgroup_add_value(uint64, "memory.swap.max", 0);
		} else {
			cgroup_add_value(string, "memory.max", "max");
			cgroup_add_value(string, "memory.swap.max", "max");
		}
	} else {
		cgroup_add_value(uint64, "memory.limit_in_bytes", memsize);
		cgroup_add_value(uint64, "memory.memsw.limit_in_bytes", memsize);
	}

	/* Set up cpu restrictions; we pin the task to a specific set of
	   cpus. We also give it exclusive access to those cores, and set
	   no limits on memory nodes */
	if ( cpuset!=nullptr && strlen(cpuset)>0 ) {
		if ( (cg_controller = cgroup_add_controller(cg, "cpuset"))==nullptr ) {
			error(0,"cgroup_add_controller cpuset");
		}
		/* To make a cpuset exclusive, some additional setup outside of domjudge is
		   required, so for now, we will leave this commented out. */
		/* cgroup_add_value_int64(cg_controller, "cpuset.cpu_exclusive", 1); */
		cgroup_add_value(string, "cpuset.mems", "0");
		cgroup_add_value(string, "cpuset.cpus", cpuset);
	} else {
		verbose("cpuset undefined");
	}

	if (!is_cgroup_v2) {
		if ( (cg_controller = cgroup_add_controller(cg, "cpu"))==nullptr ) {
			error(0,"cgroup_add_controller cpu");
		}
		if ((cg_controller = cgroup_add_controller(cg, "cpuacct")) == nullptr) {
			error(0, "cgroup_add_controller cpuacct");
		}
	}

	/* Perform the actual creation of the cgroup */
	if ( (ret = cgroup_create_cgroup(cg, 1))!=0 ) error(ret,"creating cgroup");

	cgroup_free(&cg);
	verbose("created cgroup '%s'",cgroupname);
}

#undef cgroup_setval

void cgroup_attach()
{
	struct cgroup *cg;
	cg = cgroup_new_cgroup(cgroupname);
	if (!cg) error(0,"cgroup_new_cgroup");

	int ret;
	if ( (ret = cgroup_get_cgroup(cg))!=0 ) error(ret,"get cgroup information");

	/* Attach task to the cgroup */
	if ( (ret = cgroup_attach_task(cg))!=0 ) error(ret,"attach task to cgroup");

	cgroup_free(&cg);
}

void cgroup_kill()
{
	/* kill any remaining tasks, and wait for them to be gone */
	char mem_controller[10] = "memory";
	if (is_cgroup_v2) {
		int size;
		do {
			pid_t* pids;
			int ret = cgroup_get_procs(cgroupname, mem_controller, &pids, &size);
			if (ret != 0) error(ret, "cgroup_get_procs");
			for(int i = 0; i < size; i++) {
				kill(pids[i], SIGKILL);
			}
			free(pids);
		} while (size > 0);
	} else {
		while(1) {
			void *handle = nullptr;
			pid_t pid;
			int ret = cgroup_get_task_begin(cgroupname, mem_controller, &handle, &pid);
			cgroup_get_task_end(&handle);
			if (ret == ECGEOF) break;
			kill(pid, SIGKILL);
		}
	}
}

void cgroup_delete()
{
	struct cgroup *cg;
	cg = cgroup_new_cgroup(cgroupname);
	if (!cg) error(0,"cgroup_new_cgroup");

	if (cgroup_add_controller(cg, "cpu") == nullptr) error(0, "cgroup_add_controller cpu");
	if (!is_cgroup_v2) {
		if (cgroup_add_controller(cg, "cpuacct") == nullptr) error(0, "cgroup_add_controller cpuacct");
	}
	if ( cgroup_add_controller(cg, "memory")==nullptr ) error(0,"cgroup_add_controller memory");

	if ( cpuset!=nullptr && strlen(cpuset)>0 ) {
		if ( cgroup_add_controller(cg, "cpuset")==nullptr ) error(0,"cgroup_add_controller cpuset");
	}
	/* Clean up our cgroup */
	nanosleep(&cg_delete_delay,nullptr);
	int ret = cgroup_delete_cgroup_ext(cg, CGFLAG_DELETE_IGNORE_MIGRATION | CGFLAG_DELETE_RECURSIVE);
	// TODO: is this actually benign to ignore ECGOTHER here?
	if ( ret!=0 && ret!=ECGOTHER ) error(ret,"deleting cgroup");

	cgroup_free(&cg);

	verbose("deleted cgroup '%s'",cgroupname);
}

static void signal_pipe_handler(int sig)
{
	int saved_errno = errno;
	uint8_t s = static_cast<uint8_t>(sig);
	ssize_t r = write(signal_pipe[PIPE_IN], &s, sizeof(s));
	(void)r;
	errno = saved_errno;
}

void set_non_blocking(int fd)
{
	int flags = fcntl(fd, F_GETFL, 0);
	if ( flags == -1 ) error(errno, "fcntl F_GETFL on fd %d", fd);
	if ( fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1 ) {
		error(errno, "fcntl F_SETFL O_NONBLOCK on fd %d", fd);
	}
}

void setup_signal_pipe(bool install_term_alrm, bool restart_term_alrm)
{
	if ( pipe2(signal_pipe, O_CLOEXEC | O_NONBLOCK) != 0 ) {
		error(errno, "creating signal pipe");
	}

	sigset_t emptymask;
	if ( sigemptyset(&emptymask) != 0 ) error(errno, "creating empty signal mask");
	if ( sigprocmask(SIG_SETMASK, &emptymask, nullptr) != 0 ) {
		error(errno, "unmasking signals");
	}

	struct sigaction sigact{};
	sigact.sa_handler = signal_pipe_handler;
	sigact.sa_flags   = SA_RESTART;
	sigact.sa_mask    = emptymask;
	if ( sigaction(SIGCHLD, &sigact, nullptr) != 0 ) {
		error(errno, "installing SIGCHLD handler");
	}

	if ( install_term_alrm ) {
		sigact.sa_flags = restart_term_alrm ? SA_RESTART : 0;
		if ( sigaction(SIGTERM, &sigact, nullptr) != 0 ) {
			error(errno, "installing SIGTERM handler");
		}
		if ( use_walltime && sigaction(SIGALRM, &sigact, nullptr) != 0 ) {
			error(errno, "installing SIGALRM handler");
		}
	}
}

void kill_process_group(pid_t pgid, int first_sig, bool escalate_sigkill)
{
	if ( pgid <= 0 ) return;
	verbose("sending signal %d to pgid %d", first_sig, pgid);
	if ( kill(-pgid, first_sig) != 0 && errno != ESRCH ) {
		error(errno, "error sending signal %d to pgid %d", first_sig, pgid);
	}
	if ( escalate_sigkill ) {
		/* Prefer nanosleep over sleep because of higher resolution and
		   it does not interfere with signals. */
		nanosleep(&killdelay, nullptr);
		verbose("sending SIGKILL to pgid %d", pgid);
		if ( kill(-pgid, SIGKILL) != 0 && errno != ESRCH ) {
			error(errno, "error sending SIGKILL to pgid %d", pgid);
		}
		nanosleep(&killdelay, nullptr);
	}
}

void terminate_child(int sig)
{
	if ( sig == SIGALRM ) {
		walllimit_reached |= hard_timelimit;
		warning("timelimit exceeded (hard wall time): aborting command");
	} else {
		warning("received signal: aborting command");
	}
	received_signal = sig;
	kill_process_group(child_pid, SIGTERM, true);
}

void arm_walltime_timer()
{
	if ( !use_walltime ) return;
	double tmpd = 0.0;
	struct itimerval itimer{};
	itimer.it_value.tv_sec  = (int) walltimelimit[1];
	itimer.it_value.tv_usec = (int)(modf(walltimelimit[1], &tmpd) * 1E6);
	if ( setitimer(ITIMER_REAL, &itimer, nullptr) != 0 ) {
		error(errno, "setting timer");
	}
	verbose("setting hard wall-time limit to %.3f seconds", walltimelimit[1]);
}

void disarm_walltime_timer()
{
	if ( !use_walltime ) return;
	/* Disarm timer we set previously so if any of the
	 * clean-up steps below are slow we are not mistaking
	 * this for a wall-time timeout. */
	struct itimerval itimer{};
	if ( setitimer(ITIMER_REAL, &itimer, nullptr) != 0 ) {
		error(errno, "disarming timer");
	}
}

void setup_sandbox_environment()
{
	char str[256];
	char *ptr;
	if ( cpuset != nullptr && strlen(cpuset) > 0 ) {
		int cpu_id = strtol(cpuset, &ptr, 10);
		/* check if input is only a single integer */
		if ( *ptr == '\0' ) {
			/* check if we have enough cores available */
			int nprocs_conf = get_nprocs_conf();
			if ( cpu_id < 0 || cpu_id >= nprocs_conf ) {
				error(0, "processor ID %d given as cpuset, but only %d cores configured",
				      cpu_id, nprocs_conf);
			}
		}
		strncpy(str, cpuset, 16);
		str[16] = '\0';
	} else {
		str[0] = '\0';
	}

	/* Make libcgroup ready for use */
	int ret = cgroup_init();
	if ( ret != 0 ) {
		error(0, "libcgroup initialization failed: %s(%d)\n", cgroup_strerror(ret), ret);
	}
	/* Define the cgroup name that we will use and make sure it will
	 * be unique. Note: group names must have slashes!
	 */
	snprintf(cgroupname, sizeof(cgroupname), "domjudge/dj_cgroup_%d_%.16s_%d.%06d",
	         getpid(), str, (int)progstarttime.tv_sec, (int)progstarttime.tv_usec);
	cgroup_create();

	if ( unshare(CLONE_FILES|CLONE_FS|CLONE_NEWIPC|CLONE_NEWNET|CLONE_NEWNS|CLONE_NEWUTS|CLONE_SYSVSEM) != 0 ) {
		error(errno, "calling unshare");
	}

	/* Check if any Linux Out-Of-Memory killer adjustments have to
	 * be made. The oom_adj or oom_score_adj is inherited by child
	 * processes, and at least older versions of sshd seemed to set
	 * it, leading to processes getting a timelimit instead of memory
	 * exceeded, when running via SSH. */
	FILE *fp = nullptr;
	const char *oom_path = nullptr;
	if ( !fp && (fp = fopen(OOM_PATH_NEW, "r+")) ) oom_path = OOM_PATH_NEW;
	if ( !fp && (fp = fopen(OOM_PATH_OLD, "r+")) ) oom_path = OOM_PATH_OLD;
	if ( fp != nullptr ) {
		int oom_val = 0;
		if ( fscanf(fp, "%d", &oom_val) != 1 ) error(errno, "cannot read from `%s'", oom_path);
		if ( oom_val < 0 ) {
			verbose("resetting `%s' from %d to %d", oom_path, oom_val, OOM_RESET_VALUE);
			rewind(fp);
			if ( fprintf(fp, "%d\n", OOM_RESET_VALUE) <= 0 ) {
				error(errno, "cannot write to `%s'", oom_path);
			}
		}
		if ( fclose(fp) != 0 ) error(errno, "closing file `%s'", oom_path);
	}
}

int decode_child_status(int status, bool *hit_sigxfsz)
{
	if ( hit_sigxfsz != nullptr ) *hit_sigxfsz = false;
	if ( WIFEXITED(status) ) {
		return WEXITSTATUS(status);
	}
	if ( WIFSIGNALED(status) ) {
		int sig = WTERMSIG(status);
		if ( sig == SIGXCPU ) {
			cpulimit_reached |= hard_timelimit;
			warning("timelimit exceeded (hard cpu time)");
		} else if ( sig == SIGXFSZ ) {
			if ( hit_sigxfsz != nullptr ) *hit_sigxfsz = true;
			warning("output limit exceeded (SIGXFSZ)");
		} else {
			warning("command terminated with signal %d", sig);
		}
		return 128 + sig;
	}
	if ( WIFSTOPPED(status) ) {
		warning("command stopped with signal %d", WSTOPSIG(status));
		return 128 + WSTOPSIG(status);
	}
	error(0, "command exit status unknown: %d", status);
	return 1;
}

void finalize_cgroups_and_drop_root(double *cputime)
{
	check_remaining_procs();
	if ( is_cgroup_v2 ) {
		output_cgroup_stats_v2(cputime);
	} else {
		output_cgroup_stats_v1(cputime);
	}
	cgroup_kill();
	cgroup_delete();

	/* Drop root before writing to output file(s). */
	if ( setuid(getuid()) != 0 ) error(errno, "dropping root privileges");
}

int userid(char *name)
{
	errno = 0; /* per the linux GETPWNAM(3) man-page */

	struct passwd *pwd;
	pwd = getpwnam(name);

	if ( pwd==nullptr || errno ) return -1;

	return (int) pwd->pw_uid;
}

int groupid(char *name)
{
	struct group *grp;

	errno = 0; /* per the linux GETGRNAM(3) man-page */
	grp = getgrnam(name);

	if ( grp==nullptr || errno ) return -1;

	return (int) grp->gr_gid;
}

long read_optarg_int(const char *desc, long minval, long maxval)
{
	char *ptr;

	errno = 0;
	long arg = strtol(optarg,&ptr,10);
	if ( errno || *ptr!='\0' || arg<minval || arg>maxval ) {
		error(errno,"invalid %s specified: `%s'",desc,optarg);
	}

	return arg;
}

size_t read_optarg_kb(const char *desc, long minval, size_t overflow_val)
{
	size_t val = static_cast<size_t>(read_optarg_int(desc, minval, LONG_MAX));
	if ( val != (val * 1024) / 1024 ) {
		return overflow_val;
	}
	return val * 1024;
}

double read_optarg_nonneg_double(const char *desc)
{
	char *ptr;
	errno = 0;
	double val = strtod(optarg, &ptr);
	if ( errno || *ptr != '\0' || !finite(val) || val < 0.0 ) {
		error(errno, "invalid %s specified: `%s'", desc, optarg);
	}
	return val;
}

void read_optarg_time(const char *desc, double *times)
{
	char *optcopy;
	if ( (optcopy=strdup(optarg))==nullptr ) error(0,"strdup() failed");

	/* Check for soft:hard limit separator and cut string. */
	char *sep;
	if ( (sep=strchr(optcopy,':'))!=nullptr ) *sep = 0;

	char *ptr;
	errno = 0;
	times[0] = strtod(optcopy,&ptr);
	if ( errno || *ptr!='\0' || !finite(times[0]) || times[0]<=0 ) {
		error(errno,"invalid %s specified: `%s'",desc,optarg);
	}

	/* And repeat for hard limit if we found the ':' separator. */
	if ( sep!=nullptr ) {
		errno = 0;
		times[1] = strtod(sep+1,&ptr);
		if ( errno || *(sep+1)=='\0' || *ptr!='\0' || !finite(times[1]) || times[1]<=0 ) {
			error(errno,"invalid %s specified: `%s'",desc,optarg);
		}
		if ( times[1]<times[0] ) {
			error(0,"invalid %s specified: hard limit is lower than soft limit",desc);
		}
	} else {
		/* Set soft and hard limits equal. */
		times[1] = times[0];
	}

	free(optcopy);
}

void setrestrictions()
{
	/* Clear environment to prevent all kinds of security holes, save PATH */
	if ( !preserve_environment ) {
		char *path;
		path = getenv("PATH");
		environ[0] = nullptr;
		/* FIXME: Clean path before setting it again? */
		if ( path!=nullptr ) setenv("PATH",path,1);
	}

	/* Set additional environment variables. */
	for (const auto &tokens : environment_variables) {
		// Note that we explicitly *do not* free the string created by
		// strdup as putenv does not copy that string, but uses it as is.
		char *token = strtok(strdup(tokens.c_str()), ";");
		while (token != nullptr) {
			verbose("setting environment variable: %s", token);
			putenv(token);
			token = strtok(nullptr, ";");
		}
	}

	/* Set resource limits: must be root to raise hard limits.
	   Note that limits can thus be raised from the systems defaults! */

	/* First define shorthand macro function */
	struct rlimit lim;
#define setlim(type) \
	if ( setrlimit(RLIMIT_ ## type, &lim)!=0 ) { \
		if ( errno==EPERM ) { \
			warning("no permission to set resource RLIMIT_" #type); \
		} else { \
			error(errno,"setting resource RLIMIT_" #type); \
		} \
	}

	if ( use_cputime ) {
		/* The CPU-time resource limit can only be specified in
		   seconds, so round up: we can measure actual CPU time used
		   more accurately. Also set the real hard limit one second
		   higher: at the soft limit the kernel will send SIGXCPU at
		   the hard limit a SIGKILL. The SIGXCPU can be caught, but is
		   not by default and gives us a reliable way to detect if the
		   CPU-time limit was reached. */
		rlim_t cputime_limit = (rlim_t)ceil(cputimelimit[1]);
		verbose("setting hard CPU-time limit to %d(+1) seconds",(int)cputime_limit);
		lim.rlim_cur = cputime_limit;
		lim.rlim_max = cputime_limit+1;
		setlim(CPU);
	}

	/* Memory limits should be unlimited, since we use cgroups. */
	lim.rlim_cur = lim.rlim_max = RLIM_INFINITY;
	setlim(AS);
	setlim(DATA);

	/* Always set the stack size to be unlimited. */
	lim.rlim_cur = lim.rlim_max = RLIM_INFINITY;
	setlim(STACK);

	rlim_t effective_filesize = filesize;
	if ( limit_streamsize && (use_direct_fd[STDOUT_FILENO] || use_direct_fd[STDERR_FILENO]) ) {
		rlim_t sl = (rlim_t)streamsize;
		if ( effective_filesize == RLIM_INFINITY || sl < effective_filesize ) {
			effective_filesize = sl;
		}
	}
	if ( effective_filesize != RLIM_INFINITY ) {
		verbose("setting filesize limit to %lu bytes", (unsigned long)effective_filesize);
		lim.rlim_cur = lim.rlim_max = effective_filesize;
		setlim(FSIZE);
	}

	if ( nproc!=RLIM_INFINITY ) {
		verbose("setting process limit to %d",(int)nproc);
		lim.rlim_cur = lim.rlim_max = nproc;
		setlim(NPROC);
	}

#undef setlim

	if ( no_coredump ) {
		verbose("disabling core dumps");
		lim.rlim_cur = lim.rlim_max = 0;
		if ( setrlimit(RLIMIT_CORE,&lim)!=0 ) error(errno,"disabling core dumps");
	}

	/* Put the child process in the cgroup */
	if (is_cgroup_v2) {
		const char *controllers[] = { "memory", NULL };
		if (cgroup_change_cgroup_path(cgroupname, getpid(), controllers) != 0) {
			error(0, "Failed to move the process to the cgroup");
		}
	} else {
		cgroup_attach();
	}

	/* Run the command in a separate process group so that the command
	   and all its children can be killed off with one signal. */
	if ( setsid()==-1 ) error(errno,"setsid failed");

	/* Set root-directory and change directory to there. */
	if ( use_root ) {
		/* Small security issue: when running setuid-root, people can find
		   out which directories exist from error message. */
		if ( chdir(rootdir)!=0 ) error(errno,"cannot chdir to `%s'",rootdir);

		/* Get absolute pathname of rootdir, by reading it. */
		char  cwd[PATH_MAX+1];
		if ( getcwd(cwd,PATH_MAX)==nullptr ) error(errno,"cannot get directory");
		if ( cwd[strlen(cwd)-1]!='/' ) strcat(cwd,"/");

		/* Canonicalize CHROOT_PREFIX. */
		char *path;
		if ( (path = (char *) malloc(PATH_MAX+1))==nullptr ) {
			error(errno,"allocating memory");
		}
		if ( realpath(CHROOT_PREFIX,path)==nullptr ) {
			error(errno,"cannot canonicalize path '%s'",CHROOT_PREFIX);
		}

		/* Check that we are within prescribed path. */
		if ( strncmp(cwd,path,strlen(path))!=0 ) {
			error(0,"invalid root: must be within `%s'",path);
		}
		free(path);

		if ( chroot(".")!=0 ) error(errno,"cannot change root to `%s'",cwd);
		if ( chdir("/")!=0 ) error(errno,"cannot chdir to `/' in chroot");
		if ( rootchdir!=nullptr ) {
			if ( chdir(rootchdir)!=0 ) error(errno,"cannot chdir to `%s' in chroot", rootchdir);
		}
		verbose("using root-directory `%s'",cwd);
	}

	/* Set group-id (must be root for this, so before setting user). */
	if ( use_group ) {
		if ( setgid(rungid) ) error(errno,"cannot set group ID to `%d'",rungid);
		if ( setgroups(0, NULL) ) error(errno,"cannot clear auxiliary groups");

		verbose("using group ID `%d'",rungid);
	}
	/* Set user-id (must be root for this). */
	if ( use_user ) {
		if ( setuid(runuid) ) error(errno,"cannot set user ID to `%d'",runuid);
		verbose("using user ID `%d' for command",runuid);
	} else {
		/* Permanently reset effective uid to real uid, to prevent
		   child command from having root privileges.
		   Note that this means that the child runs as the same user
		   as the watchdog process and can thus manipulate it, e.g. by
		   sending SIGSTOP/SIGCONT! */
		if ( setuid(getuid()) ) error(errno,"cannot reset real user ID");
		verbose("reset user ID to `%d' for command",getuid());
	}
	if ( geteuid()==0 || getuid()==0 ) {
		error(0,"root privileges not dropped. Do not run judgedaemon as root.");
	}
}

void pump_pipe(int i, size_t data_read[], size_t data_passed[])
{
	char buf[BUF_SIZE];
	ssize_t nread, nwritten;
	size_t to_read, to_write;

	while ( child_pipefd[i][PIPE_OUT] != -1 ) {
		if ( limit_streamsize && data_passed[i] == streamsize ) {
			/* Throw away data if we're at the output limit, but
			   still count how much data we consumed  */
			nread = read(child_pipefd[i][PIPE_OUT], buf, BUF_SIZE);
		} else {
			/* Otherwise copy the output to a file */
			to_read = BUF_SIZE;
			if ( limit_streamsize ) {
				to_read = min(BUF_SIZE, streamsize - data_passed[i]);
			}

			if ( use_splice ) {
				nread = splice(child_pipefd[i][PIPE_OUT], nullptr,
				               child_redirfd[i], nullptr,
				               to_read, SPLICE_F_MOVE | SPLICE_F_NONBLOCK);

				if ( nread == -1 && errno == EINTR ) continue;
				if ( nread == -1 && errno == EINVAL ) {
					use_splice = 0;
					verbose("splice failed, switching to read/write");
					continue;
				}
				if ( nread == -1 && errno == EPIPE ) {
					/* This happens when the child process has
					   exited and the pipe is closed. */
					nread = 0;
					errno = 0;
				}
			} else {
				nread = read(child_pipefd[i][PIPE_OUT], buf, to_read);
				if ( nread > 0 ) {
					to_write = static_cast<size_t>(nread);
					size_t offset = 0;
					while ( to_write > 0 ) {
						nwritten = write(child_redirfd[i], buf + offset, to_write);
						if ( nwritten == -1 ) {
							if ( errno == EINTR ) continue;
							nread = -1;
							break;
						}
						offset += static_cast<size_t>(nwritten);
						to_write -= static_cast<size_t>(nwritten);
					}
				}
			}

			if ( nread > 0 ) data_passed[i] += static_cast<size_t>(nread);

			/* print message if we're at the streamsize limit */
			if ( limit_streamsize && data_passed[i] == streamsize ) {
				verbose("child fd %i limit reached", i);
			}
		}
		if ( nread == -1 ) {
			if ( errno == EINTR ) continue;
			if ( errno == EAGAIN || errno == EWOULDBLOCK ) return;
			error(errno, "copying data fd %d", i);
		}
		if ( nread == 0 ) {
			/* EOF detected: close fd and indicate this with -1 */
			if ( close(child_pipefd[i][PIPE_OUT]) != 0 ) {
				error(errno, "closing pipe for fd %d", i);
			}
			child_pipefd[i][PIPE_OUT] = -1;
			return;
		}
		data_read[i] += static_cast<size_t>(nread);
	}
}

void write_solution_meta(int exitcode, double cputime,
                         bool stdout_trunc, bool stderr_trunc,
                         size_t stdin_bytes, size_t stdout_bytes, size_t stderr_bytes)
{
	output_exit_time(exitcode, cputime);

	/* Check if the output stream was truncated. */
	if ( limit_streamsize ) {
		char trunc_str[32];
		trunc_str[0] = '\0';
		char *p = trunc_str;
		if ( stdout_trunc ) {
			p = stpcpy(p, "stdout");
		}
		if ( stderr_trunc ) {
			if ( p != trunc_str ) p = stpcpy(p, ",");
			p = stpcpy(p, "stderr");
		}
		write_meta("output-truncated", "%s", trunc_str);
	}

	write_meta("stdin-bytes",  "%zu", stdin_bytes);
	write_meta("stdout-bytes", "%zu", stdout_bytes);
	write_meta("stderr-bytes", "%zu", stderr_bytes);

	if ( outputmeta && fclose(metafile) != 0 ) {
		error(errno, "closing file `%s'", metafilename);
	}
}

bool cgroup_is_v2() {
	bool ret = false;
	FILE *fp = setmntent("/proc/mounts", "r");
	if (!fp) {
		perror("Error opening /proc/mounts");
		return false;
	}

	struct mntent *entry;
	while ((entry = getmntent(fp)) != nullptr) {
		if (strcmp(entry->mnt_dir, "/sys/fs/cgroup") == 0) {
			if (strcmp(entry->mnt_type, "cgroup2") == 0) {
				ret = true;
			}
			break;
		}
	}

	endmntent(fp);

	return ret;
}

void setup_direct_or_pipe_stream(int fd, bool redir, const char *filename, bool allow_pipe)
{
	child_pipefd[fd][PIPE_OUT] = child_pipefd[fd][PIPE_IN] = -1;
	child_redirfd[fd] = fd;
	use_direct_fd[fd] = false;
	direct_fd_start_size[fd] = 0;

	if ( redir ) {
		child_redirfd[fd] = open(filename, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
		                         S_IRUSR | S_IWUSR);
		if ( child_redirfd[fd] < 0 ) error(errno, "opening file '%s'", filename);
		use_direct_fd[fd] = true;
		return;
	}

	struct stat st;
	if ( fstat(fd, &st) == 0 && S_ISREG(st.st_mode) ) {
		use_direct_fd[fd] = true;
		direct_fd_start_size[fd] = st.st_size;
	} else if ( allow_pipe ) {
		if ( pipe(child_pipefd[fd]) != 0 ) error(errno, "creating pipe for fd %d", fd);
	}
}

size_t collect_direct_stream_bytes(int fd)
{
	size_t written = 0;
	if ( use_direct_fd[fd] ) {
		struct stat st;
		if ( fstat(child_redirfd[fd], &st) == 0 && st.st_size > direct_fd_start_size[fd] ) {
			written = static_cast<size_t>(st.st_size - direct_fd_start_size[fd]);
		}
		if ( child_redirfd[fd] != fd ) {
			if ( close(child_redirfd[fd]) != 0 ) error(errno, "closing output fd %d", fd);
			child_redirfd[fd] = -1;
		}
	}
	return written;
}

static void resize_pipe(int fd)
{
#if __gnu_linux__
	static int max_pipe_size = -1;
	if ( max_pipe_size == -2 ) return;
	if ( max_pipe_size == -1 ) {
		FILE *f = fopen("/proc/sys/fs/pipe-max-size", "r");
		if ( f == nullptr || fscanf(f, "%d", &max_pipe_size) != 1 ) {
			max_pipe_size = -2;
		}
		if ( f != nullptr ) fclose(f);
		if ( max_pipe_size == -2 ) return;
	}
	int new_size = fcntl(fd, F_SETPIPE_SZ, max_pipe_size);
	if ( new_size != -1 ) verbose("set pipe fd %d to size %d", fd, new_size);
#else
	(void)fd;
#endif
}

static bool write_all_pipe(int fd, const char *data, size_t size)
{
	size_t offset = 0;
	while ( offset < size ) {
		ssize_t n = write(fd, data + offset, size - offset);
		if ( n < 0 ) return false; /* Break on EPIPE/EINTR so signals aren't blocked. */
		offset += static_cast<size_t>(n);
	}
	return true;
}

static void close_if_open(int &fd)
{
	if ( fd >= 0 ) {
		close(fd);
		fd = -1;
	}
}

struct InteractivePipes {
	int val_stdin = -1, val_stdout = -1;
	int sol_stdin = -1, sol_stdout = -1;
	int val_to_proxy = -1, proxy_to_sol = -1;
	int sol_to_proxy = -1, proxy_to_val = -1;

	static void make_pipe(int fds[2])
	{
		if ( pipe2(fds, O_CLOEXEC) != 0 ) error(errno, "creating interactive pipe");
		resize_pipe(fds[0]);
		resize_pipe(fds[1]);
	}

	void setup_direct()
	{
		int p_v2s[2], p_s2v[2];
		make_pipe(p_v2s);
		make_pipe(p_s2v);
		val_stdout = p_v2s[1];
		sol_stdin  = p_v2s[0];
		sol_stdout = p_s2v[1];
		val_stdin  = p_s2v[0];
	}

	void setup_proxy()
	{
		int p1[2], p2[2], p3[2], p4[2];
		make_pipe(p1);
		make_pipe(p2);
		make_pipe(p3);
		make_pipe(p4);

		val_stdout   = p1[1];
		val_to_proxy = p1[0];
		set_non_blocking(val_to_proxy);

		proxy_to_sol = p2[1];
		sol_stdin    = p2[0];

		sol_stdout   = p3[1];
		sol_to_proxy = p3[0];
		set_non_blocking(sol_to_proxy);

		proxy_to_val = p4[1];
		val_stdin    = p4[0];
	}

	void close_child_ends()
	{
		close_if_open(val_stdin);
		close_if_open(val_stdout);
		close_if_open(sol_stdin);
		close_if_open(sol_stdout);
	}

	void close_all()
	{
		close_child_ends();
		close_if_open(val_to_proxy);
		close_if_open(proxy_to_sol);
		close_if_open(sol_to_proxy);
		close_if_open(proxy_to_val);
	}
};

static void runpipe_usage()
{
	printf("\
Usage: %s [OPTION]... COMMAND1 [ARGS...] = COMMAND2 [ARGS...]\n\
Run two commands with stdin/stdout bi-directionally connected.\n\
\n\
  -o, --outprog=FILE          write interaction transcript to FILE\n\
  -L, --logsize=SIZE          limit interaction log tail ring-buffer to SIZE kB\n\
  -s, --streamsize=SIZE       limit second program stdout to SIZE kB\n\
  -M, --outmeta=FILE          write metadata (runtime, exitcode, etc.) to FILE\n\
  -G, --validator-grace=TIME  seconds to wait for first command after second exits\n\
      --no-ebpf               disable eBPF pipe tap; always use userspace proxy\n\
      --require-ebpf          fail if eBPF pipe tap cannot be loaded/attached\n\
  -v, --verbose               display some extra warnings and information\n\
  -h, --help                  display this help and exit\n\
      --version               output version information and exit\n\
\n\
Arguments starting with a `=' must be escaped by prepending an extra `='.\n",
	       progname);
	exit(0);
}

static void parse_interactive_commands(int argc, char **argv, int start_optind,
                                       std::vector<std::string> storage[2],
                                       std::vector<char *> out_argv[2])
{
	size_t cur = 0;
	for (int i = start_optind; i < argc; i++) {
		std::string arg = argv[i];
		if ( arg == "=" ) {
			if ( ++cur >= 2 ) error(0, "too many commands specified for interactive mode");
			continue;
		}
		if ( arg.size() >= 2 && arg[0] == '=' && arg[1] == '=' ) arg = arg.substr(1);
		storage[cur].push_back(arg);
	}
	if ( storage[0].empty() || storage[1].empty() ) {
		error(0, "interactive mode requires two commands separated by '='");
	}
	for (size_t p = 0; p < 2; p++) {
		for (auto &s : storage[p]) out_argv[p].push_back(&s[0]);
		out_argv[p].push_back(nullptr);
	}
}

static pid_t spawn_validator(std::vector<char *> &val_argv, InteractivePipes &pipes, bool use_cgroups)
{
	pid_t pid = fork();
	if ( pid < 0 ) error(errno, "cannot fork validator");
	if ( pid != 0 ) return pid;

	signal(SIGCHLD, SIG_DFL);
	signal(SIGTERM, SIG_DFL);
	signal(SIGALRM, SIG_DFL);
	signal(SIGPIPE, SIG_DFL);

	if ( setsid() == -1 ) error(errno, "setsid failed in validator");

	if ( use_cgroups ) {
		if ( use_group ) {
			if ( setgid(rungid) ) error(errno, "cannot set validator group ID to `%d'", rungid);
			if ( setgroups(0, nullptr) ) error(errno, "cannot clear validator auxiliary groups");
		}
		if ( use_user ) {
			if ( setuid(runuid) ) error(errno, "cannot set validator user ID to `%d'", runuid);
		} else {
			if ( setuid(getuid()) ) error(errno, "cannot reset validator user ID");
		}
		if ( geteuid() == 0 || getuid() == 0 ) {
			error(0, "root privileges not dropped for validator. Do not run judgedaemon as root.");
		}
	}

	if ( dup2(pipes.val_stdin, STDIN_FILENO) < 0 ) error(errno, "redirecting validator stdin");
	if ( dup2(pipes.val_stdout, STDOUT_FILENO) < 0 ) error(errno, "redirecting validator stdout");
	pipes.close_all();
	if ( outputmeta && metafile != nullptr ) fclose(metafile);

	execvp(val_argv[0], val_argv.data());
	error(errno, "cannot start validator `%s'", val_argv[0]);
	return -1;
}

static pid_t spawn_solution(std::vector<char *> &sol_argv, InteractivePipes &pipes, bool use_cgroups)
{
	pid_t pid = fork();
	if ( pid < 0 ) error(errno, "cannot fork solution");
	if ( pid != 0 ) return pid;

	signal(SIGCHLD, SIG_DFL);
	signal(SIGTERM, SIG_DFL);
	signal(SIGALRM, SIG_DFL);
	signal(SIGPIPE, SIG_DFL);

	if ( use_cgroups ) {
		setrestrictions();
	} else {
		if ( setsid() == -1 ) error(errno, "setsid failed in solution");
	}

	if ( dup2(pipes.sol_stdin, STDIN_FILENO) < 0 ) error(errno, "redirecting solution stdin");
	if ( dup2(pipes.sol_stdout, STDOUT_FILENO) < 0 ) error(errno, "redirecting solution stdout");
	if ( use_direct_fd[STDERR_FILENO] && child_redirfd[STDERR_FILENO] != STDERR_FILENO ) {
		if ( dup2(child_redirfd[STDERR_FILENO], STDERR_FILENO) < 0 ) {
			error(errno, "redirecting solution stderr");
		}
		close(child_redirfd[STDERR_FILENO]);
	}
	pipes.close_all();
	if ( outputmeta && metafile != nullptr ) fclose(metafile);

	execvp(sol_argv[0], sol_argv.data());
	error(errno, "cannot start solution `%s'", sol_argv[0]);
	return -1;
}

static int run_interactive(int argc, char **argv, int start_optind, bool use_cgroups)
{
	std::vector<std::string> cmd_storage[2];
	std::vector<char *> proc_argv[2];
	parse_interactive_commands(argc, argv, start_optind, cmd_storage, proc_argv);

	auto total_start = std::chrono::steady_clock::now();

	if ( use_cgroups ) {
		setup_sandbox_environment();
	}

	/* Solution stderr connects directly to file (bounded by RLIMIT_FSIZE). */
	use_direct_fd[STDOUT_FILENO] = false;
	if ( redir_stderr || !is_runpipe_compat ) {
		setup_direct_or_pipe_stream(STDERR_FILENO, redir_stderr != 0, stderrfilename, false);
	}

	InteractionLog interaction_log;
	if ( !interaction_log_file.empty() &&
	     !interaction_log.open_file(interaction_log_file, interaction_logsize) ) {
		error(errno, "failed to create interaction log file at %s", interaction_log_file.c_str());
	}

	signal(SIGPIPE, SIG_IGN);
	setup_signal_pipe(true, false);

	bool val_exited = false, sol_exited = false;
	int val_status = 0, sol_status = 0;
	pid_t first_exited_pid = -1;
	bool timelimit_hit = false;
	bool sol_streamsize_exceeded = false;
	bool val_grace_armed = false;
	bool val_terminated_by_grace = false;
	std::chrono::steady_clock::time_point val_grace_deadline{};
	size_t total_bytes_transferred = 0;
	size_t sol_stdout_bytes = 0;

	if ( disable_ebpf && require_ebpf ) {
		error(0, "--no-ebpf and --require-ebpf are mutually exclusive");
	}

	bool want_tap = (!interaction_log_file.empty() || limit_streamsize);
	bool need_proxy = want_tap;
	bool using_ebpf = false;
	EbpfPipeTap ebpf_tap;
	InteractivePipes pipes;

	if ( want_tap && !disable_ebpf ) {
		std::string ebpf_err;
		pipes.setup_direct();
		bool ok = ebpf_tap.load(be_verbose != 0, &ebpf_err) &&
		          ebpf_tap.track_pipe(pipes.val_stdout, RUNGUARD_DIR_VALIDATOR_TO_SOL,
		                              !interaction_log_file.empty(), false, 0, 0, &ebpf_err) &&
		          ebpf_tap.track_pipe(pipes.sol_stdout, RUNGUARD_DIR_SOL_TO_VALIDATOR,
		                              !interaction_log_file.empty(), limit_streamsize != 0,
		                              streamsize, SIGXFSZ, &ebpf_err) &&
		          ebpf_tap.attach(
		              [&](const runguard_pipe_event_hdr &hdr, const char *payload) {
			              char dir_char = (hdr.dir == RUNGUARD_DIR_VALIDATOR_TO_SOL) ? '>' : '<';
			              char eof_char = (hdr.dir == RUNGUARD_DIR_VALIDATOR_TO_SOL) ? ']' : '[';
			              int64_t ms = ebpf_tap.elapsed_ms(hdr.ts_ns);
			              if ( hdr.kind == RUNGUARD_EVENT_DATA ) {
				              interaction_log.write_data(payload, hdr.len, dir_char, ms);
			              } else if ( hdr.kind == RUNGUARD_EVENT_EOF ) {
				              interaction_log.write_eof(eof_char, ms);
			              } else if ( hdr.kind == RUNGUARD_EVENT_LIMIT_EXCEEDED &&
			                          hdr.dir == RUNGUARD_DIR_SOL_TO_VALIDATOR &&
			                          !sol_streamsize_exceeded ) {
				              sol_streamsize_exceeded = true;
				              warning("output limit exceeded (streamsize)");
				              if ( !sol_exited && child_pid > 0 ) {
					              kill_process_group(child_pid, SIGXFSZ, true);
				              }
			              }
		              },
		              &ebpf_err);
		if ( ok ) {
			using_ebpf = true;
			need_proxy = false;
			verbose("using zero-hop eBPF interactive pipe tap");
		} else {
			pipes.close_all();
			ebpf_tap.reset();
			if ( require_ebpf ) {
				error(0, "eBPF interactive tap required but unavailable: %s", ebpf_err.c_str());
			}
			verbose("eBPF interactive pipe tap unavailable (%s); falling back to userspace proxy",
			        ebpf_err.c_str());
		}
	}

	if ( !using_ebpf ) {
		if ( need_proxy ) {
			pipes.setup_proxy();
		} else {
			pipes.setup_direct();
		}
	}

	validator_pid = spawn_validator(proc_argv[0], pipes, use_cgroups);
	child_pid     = spawn_solution(proc_argv[1], pipes, use_cgroups);
	verbose("validator pid = %d, solution pid = %d", validator_pid, child_pid);

	if ( use_cgroups && !use_user ) {
		if ( setuid(getuid()) != 0 ) error(errno, "setting watchdog uid");
	}

	if ( gettimeofday(&starttime, nullptr) ) error(errno, "getting time");
	if ( times(&startticks) == (clock_t)-1 ) error(errno, "getting start clock ticks");
	pipes.close_child_ends();
	arm_walltime_timer();

	int epoll_fd = epoll_create1(EPOLL_CLOEXEC);
	if ( epoll_fd < 0 ) error(errno, "creating epoll");

	auto epoll_add = [&](int fd) {
		struct epoll_event ev{};
		ev.events = EPOLLIN;
		ev.data.fd = fd;
		if ( epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, &ev) != 0 ) {
			error(errno, "adding fd %d to epoll", fd);
		}
	};
	epoll_add(signal_pipe[PIPE_OUT]);
	int ebpf_fd = using_ebpf ? ebpf_tap.epoll_fd() : -1;
	if ( ebpf_fd >= 0 ) {
		epoll_add(ebpf_fd);
	}
	if ( need_proxy ) {
		epoll_add(pipes.val_to_proxy);
		epoll_add(pipes.sol_to_proxy);
	}

	auto arm_validator_grace = [&]() {
		if ( !val_exited && !val_grace_armed && validator_grace > 0.0 ) {
			val_grace_armed = true;
			auto grace_ms = static_cast<long long>(validator_grace * 1000.0);
			val_grace_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(grace_ms);
		}
	};

	auto pump_interactive_pipe = [&](int from_idx) {
		int &read_fd  = (from_idx == 0) ? pipes.val_to_proxy : pipes.sol_to_proxy;
		int &write_fd = (from_idx == 0) ? pipes.proxy_to_sol : pipes.proxy_to_val;
		bool peer_exited = (from_idx == 0) ? sol_exited : val_exited;
		char dir_char = (from_idx == 0) ? '>' : '<';
		char eof_char = (from_idx == 0) ? ']' : '[';

		const size_t PUMP_BUF = 64 * 1024;
		char buf[PUMP_BUF];
		while ( read_fd >= 0 ) {
			ssize_t nread = read(read_fd, buf, PUMP_BUF);
			if ( nread == 0 ) {
				interaction_log.write_eof(eof_char);
				close_if_open(write_fd);
				close_if_open(read_fd);
				return;
			}
			if ( nread < 0 ) {
				if ( errno == EINTR ) continue;
				if ( errno == EAGAIN || errno == EWOULDBLOCK ) return;
				error(errno, "reading interactive pipe from #%d", from_idx);
			}

			size_t count = static_cast<size_t>(nread);
			total_bytes_transferred += count;

			if ( from_idx == 1 ) {
				size_t prev_bytes = sol_stdout_bytes;
				sol_stdout_bytes += count;
				if ( limit_streamsize && sol_stdout_bytes > streamsize ) {
					size_t allowed = (prev_bytes < streamsize) ? (streamsize - prev_bytes) : 0;
					if ( allowed > 0 && !peer_exited && write_fd >= 0 ) {
						write_all_pipe(write_fd, buf, allowed);
						interaction_log.write_data(buf, allowed, dir_char);
					}
					if ( !sol_streamsize_exceeded ) {
						sol_streamsize_exceeded = true;
						warning("output limit exceeded (streamsize)");
						close_if_open(read_fd);
						close_if_open(write_fd);
						close_if_open(pipes.proxy_to_sol);
						if ( !sol_exited ) kill_process_group(child_pid, SIGXFSZ, true);
					}
					return;
				}
			}

			if ( !peer_exited && write_fd >= 0 && !write_all_pipe(write_fd, buf, count) && errno == EPIPE ) {
				close_if_open(write_fd);
			}
			interaction_log.write_data(buf, count, dir_char);
		}
	};

	const int MAX_EVENTS = 8;
	struct epoll_event events[MAX_EVENTS];

	while ( !val_exited || !sol_exited ) {
		int timeout_ms = -1;
		if ( val_grace_armed && !val_exited && !val_terminated_by_grace ) {
			auto now = std::chrono::steady_clock::now();
			timeout_ms = (now >= val_grace_deadline)
			    ? 0
			    : max(1, static_cast<int>(
			                 std::chrono::duration_cast<std::chrono::milliseconds>(
			                     val_grace_deadline - now).count()));
		}

		int num_events = epoll_wait(epoll_fd, events, MAX_EVENTS, timeout_ms);
		if ( num_events == -1 ) {
			if ( errno == EINTR ) continue;
			error(errno, "waiting in interactive epoll");
		}
		if ( num_events == 0 && val_grace_armed && !val_exited && !val_terminated_by_grace ) {
			val_terminated_by_grace = true;
			warning("validator did not exit within %.3fs after solution; terminating", validator_grace);
			kill_process_group(validator_pid, SIGTERM, true);
			continue;
		}

		for (int e = 0; e < num_events; e++) {
			int fd = events[e].data.fd;
			if ( fd == signal_pipe[PIPE_OUT] ) {
				uint8_t sigbuf[32];
				ssize_t n;
				while ( (n = read(signal_pipe[PIPE_OUT], sigbuf, sizeof(sigbuf))) > 0 ) {
					for (ssize_t k = 0; k < n; k++) {
						int sig = sigbuf[k];
						if ( sig == SIGALRM && !timelimit_hit ) {
							timelimit_hit = true;
							walllimit_reached |= hard_timelimit;
							received_signal = SIGALRM;
							warning("timelimit exceeded (hard wall time): aborting command");
							if ( !sol_exited ) kill_process_group(child_pid, SIGTERM, true);
							arm_validator_grace();
						} else if ( sig == SIGTERM ) {
							received_signal = SIGTERM;
							if ( !val_exited ) kill_process_group(validator_pid, SIGTERM, !is_runpipe_compat);
							if ( !sol_exited ) kill_process_group(child_pid, SIGTERM, !is_runpipe_compat);
						}
					}
				}

				int st = 0;
				pid_t pid;
				while ( (pid = waitpid(-1, &st, WNOHANG)) > 0 ) {
					if ( first_exited_pid == -1 && !timelimit_hit ) first_exited_pid = pid;
					if ( pid == validator_pid ) {
						val_exited = true;
						val_status = st;
						if ( need_proxy ) {
							pump_interactive_pipe(0);
							pipes.close_all();
						}
					} else if ( pid == child_pid ) {
						sol_exited = true;
						sol_status = st;
						if ( need_proxy ) {
							pump_interactive_pipe(1);
							pipes.close_all();
						}
						arm_validator_grace();
					}
				}
				if ( pid == -1 && errno != ECHILD ) error(errno, "waiting on interactive child");
			} else if ( fd == pipes.val_to_proxy ) {
				pump_interactive_pipe(0);
			} else if ( fd == pipes.sol_to_proxy ) {
				pump_interactive_pipe(1);
			} else if ( using_ebpf && fd == ebpf_fd ) {
				ebpf_tap.consume();
			}
		}
	}

	if ( using_ebpf ) {
		ebpf_tap.detach();
		ebpf_tap.consume();
		runguard_ebpf_stats st{};
		if ( ebpf_tap.read_stats(&st) ) {
			total_bytes_transferred = static_cast<size_t>(
			    st.total_bytes[RUNGUARD_DIR_VALIDATOR_TO_SOL] +
			    st.total_bytes[RUNGUARD_DIR_SOL_TO_VALIDATOR]);
			sol_stdout_bytes = static_cast<size_t>(
			    st.total_bytes[RUNGUARD_DIR_SOL_TO_VALIDATOR]);
			if ( st.streamsize_exceeded[RUNGUARD_DIR_SOL_TO_VALIDATOR] ) {
				sol_streamsize_exceeded = true;
			}
			if ( st.dropped_bytes > 0 ) {
				interaction_log.note_kernel_dropped(static_cast<size_t>(st.dropped_bytes));
			}
		}
		ebpf_tap.reset();
	}

	pipes.close_all();
	close(epoll_fd);
	close(signal_pipe[PIPE_OUT]);
	close(signal_pipe[PIPE_IN]);

	if ( !interaction_log.close_file() ) error(errno, "failed to close interaction log file");
	disarm_walltime_timer();

	if ( times(&endticks) == (clock_t)-1 ) error(errno, "getting end clock ticks");
	if ( gettimeofday(&endtime, nullptr) ) error(errno, "getting time");

	size_t sol_stderr_bytes = collect_direct_stream_bytes(STDERR_FILENO);

	bool sol_hit_sigxfsz = false;
	int sol_exitcode = decode_child_status(sol_status, &sol_hit_sigxfsz);

	double cputime = 0.0;
	if ( use_cgroups ) {
		finalize_cgroups_and_drop_root(&cputime);
	}

	if ( outputmeta ) {
		bool stderr_trunc = (use_direct_fd[STDERR_FILENO] && sol_hit_sigxfsz &&
		                     sol_stderr_bytes >= streamsize);
		write_solution_meta(sol_exitcode, cputime, sol_streamsize_exceeded, stderr_trunc,
		                    0, sol_stdout_bytes, sol_stderr_bytes);
	}

	int val_exitcode = WIFEXITED(val_status) ? WEXITSTATUS(val_status) : -1;
	if ( !validator_meta_file.empty() ) {
		auto total_us = std::chrono::duration_cast<std::chrono::microseconds>(
		                    std::chrono::steady_clock::now() - total_start).count();
		std::ofstream vmeta(validator_meta_file);
		if ( vmeta.fail() ) {
			error(errno, "failed to open validator meta file at %s", validator_meta_file.c_str());
		}
		vmeta << "exitcode: " << val_exitcode << "\n"
		      << "bytes-transferred: " << total_bytes_transferred << "\n"
		      << "total-duration-us: " << total_us << "\n"
		      << "validator-exited-first: "
		      << (first_exited_pid == validator_pid ? "true" : "false") << "\n";
	}

	if ( val_exitcode != -1 ) return val_exitcode;
	error(0, "the first process crashed! exited with signal %d",
	      WIFSIGNALED(val_status) ? WTERMSIG(val_status) : 0);
	return 1;
}

static int parse_runpipe_compat(int argc, char **argv)
{
	struct option const runpipe_long_opts[] = {
		{"outprog",         required_argument, nullptr,       'o'},
		{"logsize",         required_argument, nullptr,       'L'},
		{"streamsize",      required_argument, nullptr,       's'},
		{"outmeta",         required_argument, nullptr,       'M'},
		{"validator-grace", required_argument, nullptr,       'G'},
		{"no-ebpf",         no_argument,       &disable_ebpf, 1  },
		{"require-ebpf",    no_argument,       &require_ebpf, 1  },
		{"verbose",         no_argument,       nullptr,       'v'},
		{"help",            no_argument,       &show_help,    1  },
		{"version",         no_argument,       &show_version, 1  },
		{ nullptr,          0,                 nullptr,       0  }
	};
	int opt;
	while ( (opt = getopt_long(argc, argv, "+o:L:s:M:G:vh", runpipe_long_opts, nullptr)) != -1 ) {
		switch ( opt ) {
		case 0: break;
		case 'o': interaction_log_file = optarg; break;
		case 'L': interaction_logsize = read_optarg_kb("interaction logsize", 0, (size_t)LONG_MAX); break;
		case 's': limit_streamsize = 1; streamsize = read_optarg_kb("streamsize limit", 0, (size_t)LONG_MAX); break;
		case 'M': validator_meta_file = optarg; break;
		case 'G': validator_grace = read_optarg_nonneg_double("validator grace"); break;
		case 'v': be_verbose = 1; break;
		case 'h': show_help = 1; break;
		case ':':
		case '?': error(0, "unknown option or missing argument `%c'", optopt); break;
		default:  error(0, "getopt returned character code `%c' ??", (char)opt);
		}
	}
	if ( show_help ) runpipe_usage();
	if ( show_version ) version("runpipe", VERSION);
	if ( argc <= optind ) error(0, "no command specified");

	bool use_cgroups = (geteuid() == 0);
	if ( use_cgroups ) is_cgroup_v2 = cgroup_is_v2();
	return run_interactive(argc, argv, optind, use_cgroups);
}

int main(int argc, char **argv)
{
	int   ret;
	regex_t userregex;
	int   opt;
	size_t data_read[3];
	size_t data_passed[3];

	progname = argv[0];

	if ( gettimeofday(&progstarttime,nullptr) ) error(errno,"getting time");

	/* Detect invocation via `runpipe` symlink for backwards compatibility. */
	const char *base = strrchr(progname, '/');
	base = (base != nullptr) ? (base + 1) : progname;
	if ( strcmp(base, "runpipe") == 0 ) {
		is_runpipe_compat = true;
		interactive_mode = true;
		validator_grace = 0.0;
	}

	/* Parse command-line options */
	use_root = use_walltime = use_cputime = use_user = no_coredump = 0;
	outputmeta = walllimit_reached = cpulimit_reached = 0;
	outputtimetype = CPU_TIME_TYPE;
	preserve_environment = 0;
	memsize = filesize = nproc = RLIM_INFINITY;
	redir_stdout = redir_stderr = limit_streamsize = 0;
	be_verbose = be_quiet = 0;
	show_help = show_version = 0;
	opterr = 0;

	if ( is_runpipe_compat ) {
		return parse_runpipe_compat(argc, argv);
	}

	char *ptr;
	while ( (opt = getopt_long(argc,argv,"+r:u:g:d:t:C:m:f:p:P:co:e:s:EV:M:IO:L:W:G:vq",long_opts,(int *) 0))!=-1 ) {
		switch ( opt ) {
		case 0:   /* long-only option */
			break;
		case 'r': /* rootdir option */
			use_root = 1;
			rootdir = (char *) malloc(strlen(optarg)+2);
			if ( rootdir==nullptr ) error(errno,"allocating memory");
			strcpy(rootdir,optarg);
			break;
		case 'u': /* user option: uid or string */
			use_user = 1;
			runuser = strdup(optarg);
			if ( runuser==NULL ) error(errno,"strdup() failed");
			errno = 0;
			runuid = strtol(optarg,&ptr,10);
			if ( errno || *ptr!='\0' ) {
				runuid = userid(optarg);
				if ( regcomp(&userregex,"^[A-Za-z][A-Za-z0-9\\._-]*$", REG_NOSUB)!=0 ) {
					error(0,"could not create username regex");
				}
				if ( regexec(&userregex, runuser, 0, nullptr, 0)!=0 ) {
					error(0,"username `%s' does not match POSIX pattern", runuser);
				}
			}
			if ( runuid<0 ) error(0,"invalid username or ID specified: `%s'",optarg);
			break;
		case 'g': /* group option: gid or string */
			use_group = 1;
			rungroup = strdup(optarg);
			if ( rungroup==NULL ) error(errno,"strdup() failed");
			errno = 0;
			rungid = strtol(optarg,&ptr,10);
			if ( errno || *ptr!='\0' ) rungid = groupid(optarg);
			if ( rungid<0 ) error(0,"invalid groupname or ID specified: `%s'",optarg);
			break;
		case 'd': /* chdir option */
			rootchdir = (char *) malloc(strlen(optarg)+2);
			if ( rootchdir==nullptr ) error(errno,"allocating memory");
			strcpy(rootchdir,optarg);
			break;
		case 't': /* wallclock time option */
			use_walltime = 1;
			outputtimetype = WALL_TIME_TYPE;
			read_optarg_time("walltime",walltimelimit);
			break;
		case 'C': /* CPU time option */
			use_cputime = 1;
			outputtimetype = CPU_TIME_TYPE;
			read_optarg_time("cputime",cputimelimit);
			break;
		case 'm': /* memsize option */
			memsize = (rlim_t) read_optarg_kb("memory limit", 1, (size_t)RLIM_INFINITY);
			break;
		case 'f': /* filesize option */
			filesize = (rlim_t) read_optarg_kb("filesize limit", 1, (size_t)RLIM_INFINITY);
			break;
		case 'p': /* nproc option */
			nproc = (rlim_t) read_optarg_int("process limit",1,LONG_MAX);
			break;
		case 'P': /* cpuset option */
			cpuset = optarg;
			break;
		case 'c': /* no-core option */
			no_coredump = 1;
			break;
		case 'o': /* stdout option */
			redir_stdout = 1;
			stdoutfilename = strdup(optarg);
			break;
		case 'e': /* stderr option */
			redir_stderr = 1;
			stderrfilename = strdup(optarg);
			break;
		case 's': /* streamsize option */
			limit_streamsize = 1;
			streamsize = read_optarg_kb("streamsize limit", 0, (size_t)LONG_MAX);
			break;
		case 'E': /* environment option */
			preserve_environment = 1;
			break;
		case 'V': /* set environment variable */
			environment_variables.push_back(std::string(optarg));
			break;
		case 'M': /* outputmeta option */
			outputmeta = 1;
			metafilename = strdup(optarg);
			break;
		case 'I': /* interactive mode */
			interactive_mode = true;
			break;
		case 'O': /* interaction log file */
			interaction_log_file = optarg;
			break;
		case 'L': /* interaction log size limit (kB) */
			interaction_logsize = read_optarg_kb("interaction logsize", 0, (size_t)LONG_MAX);
			break;
		case 'W': /* validator meta file */
			validator_meta_file = optarg;
			break;
		case 'G': /* validator grace period */
			validator_grace = read_optarg_nonneg_double("validator grace");
			break;
		case 'v': /* verbose option */
			be_verbose = 1;
			break;
		case 'q': /* quiet option */
			be_quiet = 1;
			break;
		case ':': /* getopt error */
		case '?':
			error(0,"unknown option or missing argument `%c'",optopt);
			break;
		default:
			error(0,"getopt returned character code `%c' ??",(char)opt);
		}
	}

	verbose("starting in verbose mode, PID = %d", getpid());

	/* Make sure that we change from group root if we change to an
	   unprivileged user to prevent unintended permissions. */
	if ( use_user && !use_group ) {
		verbose("using unprivileged user `%s' also as group",runuser);
		use_group = 1;
		rungroup = strdup(runuser);
		rungid = groupid(rungroup);
		if ( rungid<0 ) error(0,"invalid groupname or ID specified: `%s'",rungroup);
	}

	if ( show_help ) usage();
	if ( show_version ) version(PROGRAM,VERSION);

	if ( argc<=optind ) error(0,"no command specified");

	/* Command to be executed */
	cmdname = argv[optind];
	cmdargs = argv+optind;

	is_cgroup_v2 = cgroup_is_v2();

	if ( outputmeta && (metafile = fopen(metafilename,"w"))==nullptr ) {
		error(errno,"cannot open `%s'",metafilename);
	}

	/* Check that new uid is in list of valid uid's. When the new user
	   was given as a username string, then '*' matches an arbitrary
	   length string of valid POSIX username characters [A-Za-z0-9._-].
	   This check must be done before chroot for /etc/passwd lookup. */
	if ( use_user ) {
		char *valid_users = strdup(VALID_USERS);
		for(ptr=strtok(valid_users,","); ptr!=nullptr; ptr=strtok(nullptr,",")) {
			if ( runuid==userid(ptr) ) break;
			if ( runuser!=nullptr ) {
				ret = fnmatch(ptr,runuser,0);
				if ( ret==0 ) break;
				if ( ret!=FNM_NOMATCH ) {
					error(0,"matching username `%s' against `%s'",runuser,ptr);
				}
			}
		}
		if ( ptr==nullptr || runuid<=0 ) error(0,"illegal user specified: %d",runuid);
	}

	if ( interactive_mode ) {
		return run_interactive(argc, argv, optind, true);
	}

	/* Connect regular-file stdout/stderr directly (enforcing --streamsize via
	   RLIMIT_FSIZE); fall back to pipes only for non-regular fds. */
	setup_direct_or_pipe_stream(STDOUT_FILENO, redir_stdout != 0, stdoutfilename, true);
	setup_direct_or_pipe_stream(STDERR_FILENO, redir_stderr != 0, stderrfilename, true);

	setup_signal_pipe(true, true);
	setup_sandbox_environment();

	switch ( child_pid = fork() ) {
	case -1: /* error */
		error(errno,"cannot fork");
	case  0: /* run controlled command */
		signal(SIGCHLD, SIG_DFL);
		signal(SIGTERM, SIG_DFL);
		signal(SIGALRM, SIG_DFL);
		close(signal_pipe[PIPE_OUT]);
		close(signal_pipe[PIPE_IN]);

		/* Apply all restrictions for child process. */
		setrestrictions();
		verbose("setrestrictions() done");

		/* Connect pipes to command (stdin/)stdout/stderr and close
		 * unneeded fd's. Do this after setting restrictions to let
		 * any messages not go to command stderr pipe. */
		for(int i=1; i<=2; i++) {
			if ( use_direct_fd[i] ) {
				if ( child_redirfd[i] != i ) {
					if ( dup2(child_redirfd[i], i) < 0 ) error(errno, "redirecting child fd %d", i);
					if ( close(child_redirfd[i]) != 0 ) error(errno, "closing redirected fd %d", i);
				}
			} else {
				if ( dup2(child_pipefd[i][PIPE_IN],i)<0 ) {
					error(errno,"redirecting child fd %d",i);
				}
				if ( close(child_pipefd[i][PIPE_IN] )!=0 ||
				     close(child_pipefd[i][PIPE_OUT])!=0 ) {
					error(errno,"closing pipe for fd %d",i);
				}
			}
		}
		verbose("pipes closed in child");

		if ( outputmeta ) {
			if ( fclose(metafile)!=0 ) {
				error(errno,"closing file `%s'",metafilename);
			}
			verbose("metafile closed in child");
		}

		/* And execute child command. */
		execvp(cmdname,cmdargs);
		struct rlimit limit;
		getrlimit(RLIMIT_NPROC, &limit);
		error(errno,"cannot start `%s', limit: %ld/%ld | ",cmdname, limit.rlim_cur, limit.rlim_max);

	default: /* become watchdog */
		verbose("child pid = %d", child_pid);
		/* Shed privileges, only if not using a separate child uid,
		   because in that case we may need root privileges to kill
		   the child process. Do not use Linux specific setresuid()
		   call with saved set-user-ID. */
		if ( !use_user ) {
			if ( setuid(getuid())!=0 ) error(errno, "setting watchdog uid");
			verbose("watchdog using user ID `%d'",getuid());
		}

		if ( gettimeofday(&starttime,nullptr) ) error(errno,"getting time");

		/* Close unused file descriptors */
		data_read[0] = 0;
		for(int i=1; i<=2; i++) {
			data_read[i] = data_passed[i] = 0; /* Reset data counters */
			if ( !use_direct_fd[i] ) {
				if ( close(child_pipefd[i][PIPE_IN])!=0 ) {
					error(errno,"closing pipe for fd %i",i);
				}
				child_pipefd[i][PIPE_IN] = -1;
				set_non_blocking(child_pipefd[i][PIPE_OUT]);
			}
		}
		verbose("redirection done in parent");

		arm_walltime_timer();
		if ( times(&startticks)==(clock_t) -1 ) {
			error(errno,"getting start clock ticks");
		}

		int epoll_fd = epoll_create1(EPOLL_CLOEXEC);
		if ( epoll_fd < 0 ) error(errno, "creating epoll");

		auto epoll_add = [&](int fd) {
			struct epoll_event ev{};
			ev.events = EPOLLIN;
			ev.data.fd = fd;
			if ( epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, &ev) != 0 ) {
				error(errno, "adding fd %d to epoll", fd);
			}
		};
		epoll_add(signal_pipe[PIPE_OUT]);
		for (int i = 1; i <= 2; i++) {
			if ( !use_direct_fd[i] ) {
				epoll_add(child_pipefd[i][PIPE_OUT]);
			}
		}

		/* Wait for child data or exit.
		   Initialize status here to quelch clang++ warning about
		   uninitialized value; it is set by the wait() call. */
		int status = 0;
		bool child_exited = false;
		bool terminated = false;
		/* We start using splice() to copy data from child to parent
		   I/O file descriptors. If that fails (not all I/O
		   source - dest combinations support it), then we revert to
		   using read()/write(). */
		use_splice = 1;
		const int MAX_EVENTS = 8;
		struct epoll_event events[MAX_EVENTS];
		while ( !child_exited ) {
			int num_events = epoll_wait(epoll_fd, events, MAX_EVENTS, -1);
			if ( num_events == -1 ) {
				if ( errno == EINTR ) continue;
				error(errno,"waiting for child data");
			}

			for (int e = 0; e < num_events; e++) {
				int fd = events[e].data.fd;
				if ( fd == signal_pipe[PIPE_OUT] ) {
					uint8_t sigbuf[32];
					ssize_t n;
					while ( (n = read(signal_pipe[PIPE_OUT], sigbuf, sizeof(sigbuf))) > 0 ) {
						for (ssize_t k = 0; k < n; k++) {
							int sig = sigbuf[k];
							if ( (sig == SIGALRM || sig == SIGTERM) && !terminated ) {
								terminated = true;
								terminate_child(sig);
							}
						}
					}
					if ( n == -1 && errno != EAGAIN && errno != EWOULDBLOCK ) {
						error(errno, "reading signal pipe");
					}
					pid_t pid;
					while ( (pid = waitpid(-1, &status, WNOHANG)) > 0 ) {
						if ( pid == child_pid ) {
							child_exited = true;
							break;
						}
					}
					if ( pid == -1 && errno != ECHILD ) {
						error(errno, "waiting on child");
					}
					if ( child_exited ) break;
				} else {
					for (int i = 1; i <= 2; i++) {
						if ( fd == child_pipefd[i][PIPE_OUT] ) {
							pump_pipe(i, data_read, data_passed);
							break;
						}
					}
				}
			}
		}

		for (int i = 1; i <= 2; i++) {
			if ( child_pipefd[i][PIPE_OUT] >= 0 ) {
				pump_pipe(i, data_read, data_passed);
			}
		}

		close(epoll_fd);
		close(signal_pipe[PIPE_OUT]);
		close(signal_pipe[PIPE_IN]);

		/* Close the output files */
		for(int i=1; i<=2; i++) {
			if ( use_direct_fd[i] ) {
				data_read[i] = data_passed[i] = collect_direct_stream_bytes(i);
			}
		}

		if ( times(&endticks)==(clock_t) -1 ) {
			error(errno,"getting end clock ticks");
		}

		if ( gettimeofday(&endtime,nullptr) ) error(errno,"getting time");

		bool hit_sigxfsz = false;
		int exitcode = decode_child_status(status, &hit_sigxfsz);
		verbose("child exited with exit code %d", exitcode);

		disarm_walltime_timer();

		double cputime = -1;
		finalize_cgroups_and_drop_root(&cputime);

		bool stdout_trunc = (data_passed[1] < data_read[1]) ||
		                    (use_direct_fd[1] && hit_sigxfsz && data_read[1] >= streamsize);
		bool stderr_trunc = (data_passed[2] < data_read[2]) ||
		                    (use_direct_fd[2] && hit_sigxfsz && data_read[2] >= streamsize);
		write_solution_meta(exitcode, cputime, stdout_trunc, stderr_trunc,
		                    data_read[0], data_read[1], data_read[2]);

		/* Return the exitstatus of the command */
		return exitcode;
	}

	/* This should never be reached */
	error(0,"unexpected end of program");
}
