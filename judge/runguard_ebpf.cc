/*
 * runguard_ebpf.cc -- Userspace libbpf loader and ring-buffer consumer for
 *                     runguard's zero-hop interactive eBPF pipe tap.
 *
 * Part of the DOMjudge Programming Contest Jury System and licensed
 * under the GNU GPL. See README and COPYING for details.
 */

#include "runguard_ebpf.h"
#include "runguard_ebpf.bpf.h"

#include <bpf/bpf.h>
#include <bpf/libbpf.h>

#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <sys/stat.h>
#include <utility>

namespace {

int libbpf_quiet_print(enum libbpf_print_level /*level*/, const char * /*fmt*/, va_list /*args*/)
{
	return 0;
}

int libbpf_verbose_print(enum libbpf_print_level level, const char *fmt, va_list args)
{
	if (level == LIBBPF_DEBUG) {
		return 0;
	}
	return std::vfprintf(stderr, fmt, args);
}

uint64_t monotonic_ns()
{
	struct timespec ts{};
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		return 0;
	}
	return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL +
	       static_cast<uint64_t>(ts.tv_nsec);
}

std::string format_libbpf_err(const char *action, int err)
{
	int e = err < 0 ? -err : err;
	char buf[256];
	std::snprintf(buf, sizeof(buf), "%s: %s (%d)", action, std::strerror(e), e);
	return std::string(buf);
}

} // namespace

EbpfPipeTap::~EbpfPipeTap()
{
	reset();
}

void EbpfPipeTap::reset()
{
	detach();
	if (rb_ != nullptr) {
		ring_buffer__free(rb_);
		rb_ = nullptr;
	}
	if (obj_ != nullptr) {
		bpf_object__close(obj_);
		obj_ = nullptr;
	}
	tracked_pipes_fd_ = -1;
	stats_fd_ = -1;
	events_fd_ = -1;
	active_ = false;
	callback_ = nullptr;
}

bool EbpfPipeTap::open_and_load_once(bool enable_fexit, std::string *err_out)
{
	struct bpf_object_open_opts opts{};
	opts.sz = sizeof(opts);
	opts.object_name = "runguard_ebpf";

	obj_ = bpf_object__open_mem(runguard_ebpf_bpf_o, runguard_ebpf_bpf_o_len, &opts);
	int err = libbpf_get_error(obj_);
	if (err != 0 || obj_ == nullptr) {
		obj_ = nullptr;
		if (err_out) *err_out = format_libbpf_err("bpf_object__open_mem failed", err ? err : EINVAL);
		return false;
	}

	struct bpf_program *pipe_rel = bpf_object__find_program_by_name(obj_, "on_pipe_release");
	if (pipe_rel != nullptr) {
		bpf_program__set_autoload(pipe_rel, enable_fexit);
	}

	err = bpf_object__load(obj_);
	if (err != 0) {
		if (err_out) *err_out = format_libbpf_err("bpf_object__load failed", err);
		bpf_object__close(obj_);
		obj_ = nullptr;
		return false;
	}

	tracked_pipes_fd_ = bpf_object__find_map_fd_by_name(obj_, "tracked_pipes");
	stats_fd_         = bpf_object__find_map_fd_by_name(obj_, "stats");
	events_fd_        = bpf_object__find_map_fd_by_name(obj_, "events");

	if (tracked_pipes_fd_ < 0 || stats_fd_ < 0 || events_fd_ < 0) {
		if (err_out) *err_out = "required BPF maps not found in loaded object";
		bpf_object__close(obj_);
		obj_ = nullptr;
		return false;
	}

	return true;
}

bool EbpfPipeTap::load(bool verbose_logs, std::string *err_out)
{
	reset();
	libbpf_set_print(verbose_logs ? libbpf_verbose_print : libbpf_quiet_print);

	// First attempt with fexit/pipe_release enabled; if the kernel supports
	// tracepoints+BTF but not BPF trampolines, retry without fexit.
	std::string first_err;
	if (!open_and_load_once(true, &first_err)) {
		std::string second_err;
		if (!open_and_load_once(false, &second_err)) {
			if (err_out) *err_out = first_err;
			return false;
		}
	}

	start_ktime_ns_ = monotonic_ns();
	return true;
}

bool EbpfPipeTap::track_pipe(int pipe_fd, uint8_t dir, bool capture_data,
                             bool enforce_limit, uint64_t streamsize,
                             int limit_signal, std::string *err_out)
{
	if (tracked_pipes_fd_ < 0) {
		if (err_out) *err_out = "eBPF object not loaded";
		return false;
	}

	struct stat st{};
	if (fstat(pipe_fd, &st) != 0) {
		if (err_out) *err_out = format_libbpf_err("fstat on pipe failed", errno);
		return false;
	}

	rg_u64 key = static_cast<rg_u64>(st.st_ino);
	struct runguard_pipe_cfg cfg{};
	cfg.streamsize    = static_cast<rg_u64>(streamsize);
	cfg.bytes_written = 0;
	cfg.limit_signal  = static_cast<rg_u32>(limit_signal > 0 ? limit_signal : 0);
	cfg.dir           = dir;
	cfg.enforce_limit = enforce_limit ? 1 : 0;
	cfg.capture_data  = capture_data ? 1 : 0;
	cfg.limit_hit     = 0;

	int err = bpf_map_update_elem(tracked_pipes_fd_, &key, &cfg, BPF_ANY);
	if (err != 0) {
		if (err_out) *err_out = format_libbpf_err("bpf_map_update_elem(tracked_pipes) failed", errno);
		return false;
	}
	return true;
}

int EbpfPipeTap::ringbuf_sample_cb(void *ctx, void *data, size_t size)
{
	auto *self = static_cast<EbpfPipeTap *>(ctx);
	if (!self || !self->callback_ || size < sizeof(runguard_pipe_event_hdr)) {
		return 0;
	}
	runguard_pipe_event_hdr hdr{};
	std::memcpy(&hdr, data, sizeof(hdr));
	const char *payload = static_cast<const char *>(data) + sizeof(hdr);
	size_t avail = size - sizeof(hdr);
	if (hdr.len > avail) {
		hdr.len = static_cast<rg_u32>(avail);
	}
	self->callback_(hdr, payload);
	return 0;
}

bool EbpfPipeTap::attach(EventCallback cb, std::string *err_out)
{
	if (obj_ == nullptr || events_fd_ < 0) {
		if (err_out) *err_out = "eBPF object not loaded";
		return false;
	}

	callback_ = std::move(cb);
	rb_ = ring_buffer__new(events_fd_, ringbuf_sample_cb, this, nullptr);
	if (rb_ == nullptr) {
		if (err_out) *err_out = format_libbpf_err("ring_buffer__new failed", errno);
		reset();
		return false;
	}

	struct bpf_program *prog = nullptr;
	bpf_object__for_each_program(prog, obj_) {
		if (!bpf_program__autoload(prog)) {
			continue;
		}
		struct bpf_link *link = bpf_program__attach(prog);
		int err = libbpf_get_error(link);
		if (err != 0 || link == nullptr) {
			const char *name = bpf_program__name(prog);
			// fexit/pipe_release is optional; tracepoints are required.
			if (name != nullptr && std::strcmp(name, "on_pipe_release") == 0) {
				continue;
			}
			if (err_out) {
				*err_out = format_libbpf_err(
				    name ? name : "bpf_program__attach failed", err ? err : EINVAL);
			}
			reset();
			return false;
		}
		links_.push_back(link);
	}

	active_ = true;
	return true;
}

int EbpfPipeTap::epoll_fd() const
{
	return rb_ != nullptr ? ring_buffer__epoll_fd(rb_) : -1;
}

int EbpfPipeTap::consume()
{
	return rb_ != nullptr ? ring_buffer__consume(rb_) : 0;
}

void EbpfPipeTap::detach()
{
	for (auto *link : links_) {
		if (link != nullptr) {
			bpf_link__destroy(link);
		}
	}
	links_.clear();
	active_ = false;
}

bool EbpfPipeTap::read_stats(runguard_ebpf_stats *out) const
{
	if (stats_fd_ < 0 || out == nullptr) {
		return false;
	}
	rg_u32 zero = 0;
	std::memset(out, 0, sizeof(*out));
	return bpf_map_lookup_elem(stats_fd_, &zero, out) == 0;
}

int64_t EbpfPipeTap::elapsed_ms(uint64_t ts_ns) const
{
	if (ts_ns <= start_ktime_ns_) {
		return 0;
	}
	return static_cast<int64_t>((ts_ns - start_ktime_ns_) / 1000000ULL);
}

bool EbpfPipeTap::verify_embedded_object(std::string *err_out)
{
	libbpf_set_print(libbpf_quiet_print);

	struct bpf_object_open_opts opts{};
	opts.sz = sizeof(opts);
	opts.object_name = "runguard_ebpf_verify";

	struct bpf_object *obj =
	    bpf_object__open_mem(runguard_ebpf_bpf_o, runguard_ebpf_bpf_o_len, &opts);
	int err = libbpf_get_error(obj);
	if (err != 0 || obj == nullptr) {
		if (err_out) *err_out = format_libbpf_err("bpf_object__open_mem failed", err ? err : EINVAL);
		return false;
	}

	const char *required_maps[] = {
		"tracked_pipes", "inflight_writes", "events", "scratch", "stats"
	};
	for (const char *m : required_maps) {
		if (bpf_object__find_map_by_name(obj, m) == nullptr) {
			if (err_out) *err_out = std::string("missing BPF map: ") + m;
			bpf_object__close(obj);
			return false;
		}
	}

	const char *required_progs[] = {
		"on_sys_enter_write", "on_sys_exit_write",
		"on_sys_enter_writev", "on_sys_exit_writev",
		"on_pipe_release"
	};
	for (const char *p : required_progs) {
		if (bpf_object__find_program_by_name(obj, p) == nullptr) {
			if (err_out) *err_out = std::string("missing BPF program: ") + p;
			bpf_object__close(obj);
			return false;
		}
	}

	bpf_object__close(obj);
	return true;
}
