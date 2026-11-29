/*
 * runguard_ebpf.h -- Userspace libbpf loader and ring-buffer consumer for
 *                    runguard's zero-hop interactive eBPF pipe tap.
 *
 * Part of the DOMjudge Programming Contest Jury System and licensed
 * under the GNU GPL. See README and COPYING for details.
 */

#ifndef RUNGUARD_EBPF_H
#define RUNGUARD_EBPF_H

#include "runguard_ebpf_shared.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

struct bpf_object;
struct bpf_link;
struct ring_buffer;

class EbpfPipeTap {
public:
	using EventCallback = std::function<void(const runguard_pipe_event_hdr &hdr,
	                                         const char *payload)>;

	EbpfPipeTap() = default;
	~EbpfPipeTap();

	EbpfPipeTap(const EbpfPipeTap &) = delete;
	EbpfPipeTap &operator=(const EbpfPipeTap &) = delete;

	// Open and load the embedded CO-RE BPF object into the kernel.
	// Returns false (with reason in err_out) if CAP_BPF/BTF is unavailable.
	bool load(bool verbose_logs = false, std::string *err_out = nullptr);

	// Register a pipe fd (matched by its pipefs inode st_ino) for tapping.
	bool track_pipe(int pipe_fd, uint8_t dir, bool capture_data,
	                bool enforce_limit, uint64_t streamsize, int limit_signal,
	                std::string *err_out = nullptr);

	// Attach BPF programs and initialize the pollable ring buffer.
	bool attach(EventCallback cb, std::string *err_out = nullptr);

	// Pollable fd suitable for epoll_ctl(EPOLL_CTL_ADD, ..., EPOLLIN).
	int epoll_fd() const;

	// Drain all currently available events from the kernel ring buffer.
	int consume();

	// Detach all BPF links (stopping new events before final consume()).
	void detach();

	// Read global byte-count and drop statistics from the BPF stats map.
	bool read_stats(runguard_ebpf_stats *out) const;

	// Convert a kernel bpf_ktime_get_ns() timestamp to ms since load().
	int64_t elapsed_ms(uint64_t ts_ns) const;

	bool is_active() const { return active_; }

	// Release all libbpf resources.
	void reset();

	// Verify embedded BPF ELF structure in userspace (requires no privileges).
	static bool verify_embedded_object(std::string *err_out = nullptr);

private:
	static int ringbuf_sample_cb(void *ctx, void *data, size_t size);
	bool open_and_load_once(bool enable_fexit, std::string *err_out);

	bpf_object *obj_ = nullptr;
	ring_buffer *rb_ = nullptr;
	std::vector<bpf_link *> links_;
	int tracked_pipes_fd_ = -1;
	int stats_fd_ = -1;
	int events_fd_ = -1;
	uint64_t start_ktime_ns_ = 0;
	bool active_ = false;
	EventCallback callback_;
};

#endif /* RUNGUARD_EBPF_H */
