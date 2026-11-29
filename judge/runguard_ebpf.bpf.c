/*
 * runguard_ebpf.bpf.c -- CO-RE eBPF passive pipe tap for zero-hop interactive
 *                        judging in DOMjudge runguard.
 *
 * Matches the two interactive pipes by their pipefs inode number (st_ino),
 * allowing tracking across fork/exec/runguard/threads with zero interference
 * between concurrent judgehosts.
 *
 * Streams write/writev payloads asynchronously into a BPF_MAP_TYPE_RINGBUF
 * and enforces --streamsize on solution stdout via bpf_send_signal(SIGXFSZ).
 *
 * Part of the DOMjudge Programming Contest Jury System and licensed
 * under the GNU GPL. See README and COPYING for details.
 */

#define __BPF__ 1

#include <linux/bpf.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_core_read.h>
#include <bpf/bpf_tracing.h>

#include "runguard_ebpf_shared.h"

char LICENSE[] SEC("license") = "GPL";

/*
 * Minimal CO-RE kernel struct declarations using preserve_access_index so this
 * program compiles without requiring /sys/kernel/btf/vmlinux at build time.
 * libbpf relocates all field offsets against the target kernel BTF at load time.
 */
struct pipe_inode_info {
	unsigned int writers;
} __attribute__((preserve_access_index));

struct inode {
	unsigned long i_ino;
	struct pipe_inode_info *i_pipe;
} __attribute__((preserve_access_index));

struct file {
	struct inode *f_inode;
} __attribute__((preserve_access_index));

struct fdtable {
	unsigned int max_fds;
	struct file **fd;
} __attribute__((preserve_access_index));

struct files_struct {
	struct fdtable *fdt;
} __attribute__((preserve_access_index));

struct task_struct {
	struct files_struct *files;
} __attribute__((preserve_access_index));

struct user_iovec {
	unsigned long iov_base;
	unsigned long iov_len;
};

/* Stable Linux syscall tracepoint layouts (64-bit). */
struct tp_sys_enter_write {
	unsigned long long unused;
	int syscall_nr;
	int pad;
	unsigned long fd;
	unsigned long buf;
	unsigned long count;
};

struct tp_sys_enter_writev {
	unsigned long long unused;
	int syscall_nr;
	int pad;
	unsigned long fd;
	unsigned long vec;
	unsigned long vlen;
};

struct tp_sys_exit_rw {
	unsigned long long unused;
	int syscall_nr;
	int pad;
	long ret;
};

struct inflight_write {
	rg_u64 ino;
	rg_u64 buf_addr;
	rg_u64 enter_ts_ns;
	rg_u32 vlen; /* 0 => write(), >0 => writev() */
	rg_u8  dir;
	rg_u8  pad[3];
};

/* Tracked pipe inodes populated by userspace after pipe2()+fstat(). */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 16);
	__type(key, rg_u64);
	__type(value, struct runguard_pipe_cfg);
} tracked_pipes SEC(".maps");

/* In-flight write/writev calls keyed by pid_tgid. */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 1024);
	__type(key, rg_u64);
	__type(value, struct inflight_write);
} inflight_writes SEC(".maps");

/* Shared ordered ring buffer polled by runguard's epoll loop. */
struct {
	__uint(type, BPF_MAP_TYPE_RINGBUF);
	__uint(max_entries, 4 * 1024 * 1024);
} events SEC(".maps");

/* Per-CPU scratch buffer for copying chunked user data into ringbuf. */
struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(max_entries, 1);
	__type(key, rg_u32);
	__type(value, struct runguard_pipe_event);
} scratch SEC(".maps");

/* Single-element stats array (key = 0). */
struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, 1);
	__type(key, rg_u32);
	__type(value, struct runguard_ebpf_stats);
} stats SEC(".maps");

static __always_inline rg_u64 lookup_fd_inode(unsigned long fd)
{
	struct task_struct *task = (struct task_struct *)bpf_get_current_task();
	if (!task)
		return 0;

	struct files_struct *files = BPF_CORE_READ(task, files);
	if (!files)
		return 0;

	struct fdtable *fdt = BPF_CORE_READ(files, fdt);
	if (!fdt)
		return 0;

	unsigned int max_fds = BPF_CORE_READ(fdt, max_fds);
	if (fd >= max_fds)
		return 0;

	struct file **fd_array = BPF_CORE_READ(fdt, fd);
	if (!fd_array)
		return 0;

	struct file *f = (struct file *)0;
	if (bpf_probe_read_kernel(&f, sizeof(f), fd_array + fd) != 0 || !f)
		return 0;

	struct inode *ino_ptr = BPF_CORE_READ(f, f_inode);
	if (!ino_ptr)
		return 0;

	return (rg_u64)BPF_CORE_READ(ino_ptr, i_ino);
}

static __always_inline void emit_control_event(rg_u64 ts_ns, rg_u8 dir, rg_u8 kind)
{
	struct runguard_pipe_event_hdr *hdr =
		bpf_ringbuf_reserve(&events, sizeof(*hdr), 0);
	if (!hdr) {
		rg_u32 zero = 0;
		struct runguard_ebpf_stats *st = bpf_map_lookup_elem(&stats, &zero);
		if (st)
			__sync_fetch_and_add(&st->dropped_events, 1);
		return;
	}
	hdr->ts_ns = ts_ns;
	hdr->len   = 0;
	hdr->dir   = dir;
	hdr->kind  = kind;
	hdr->pad[0] = 0;
	hdr->pad[1] = 0;
	bpf_ringbuf_submit(hdr, 0);
}

static __always_inline void emit_user_buffer(rg_u64 user_addr, rg_u64 total_len,
                                             rg_u64 ts_ns, rg_u8 dir,
                                             struct runguard_ebpf_stats *st)
{
	rg_u32 zero = 0;
	struct runguard_pipe_event *ev = bpf_map_lookup_elem(&scratch, &zero);
	if (!ev)
		return;

	rg_u64 offset = 0;
	/* Bounded loop (up to 64 * 16 KiB = 1 MiB per write syscall). */
	for (int i = 0; i < 64; i++) {
		if (offset >= total_len)
			break;

		rg_u64 rem = total_len - offset;
		rg_u32 chunk = rem > RUNGUARD_BPF_CHUNK_SIZE ? RUNGUARD_BPF_CHUNK_SIZE : (rg_u32)rem;
		if (chunk == 0 || chunk > RUNGUARD_BPF_CHUNK_SIZE)
			break;

		ev->hdr.ts_ns = ts_ns;
		ev->hdr.len   = chunk;
		ev->hdr.dir   = dir;
		ev->hdr.kind  = RUNGUARD_EVENT_DATA;
		ev->hdr.pad[0] = 0;
		ev->hdr.pad[1] = 0;

		if (bpf_probe_read_user(ev->data, chunk, (const void *)(user_addr + offset)) != 0) {
			if (st) {
				__sync_fetch_and_add(&st->dropped_events, 1);
				__sync_fetch_and_add(&st->dropped_bytes, rem);
			}
			break;
		}

		rg_u32 out_sz = sizeof(ev->hdr) + chunk;
		if (out_sz > sizeof(*ev))
			out_sz = sizeof(*ev);

		if (bpf_ringbuf_output(&events, ev, out_sz, 0) != 0) {
			if (st) {
				__sync_fetch_and_add(&st->dropped_events, 1);
				__sync_fetch_and_add(&st->dropped_bytes, chunk);
			}
		}
		offset += chunk;
	}

	if (offset < total_len && st) {
		__sync_fetch_and_add(&st->dropped_bytes, total_len - offset);
	}
}

static __always_inline void handle_write_enter(unsigned long fd, rg_u64 buf_addr, rg_u32 vlen)
{
	rg_u64 ino = lookup_fd_inode(fd);
	if (ino == 0)
		return;

	struct runguard_pipe_cfg *cfg = bpf_map_lookup_elem(&tracked_pipes, &ino);
	if (!cfg)
		return;

	struct inflight_write info = {
		.ino         = ino,
		.buf_addr    = buf_addr,
		.enter_ts_ns = bpf_ktime_get_ns(),
		.vlen        = vlen,
		.dir         = cfg->dir,
	};
	rg_u64 tid = bpf_get_current_pid_tgid();
	bpf_map_update_elem(&inflight_writes, &tid, &info, BPF_ANY);
}

static __always_inline void handle_write_exit(long ret)
{
	rg_u64 tid = bpf_get_current_pid_tgid();
	struct inflight_write *info = bpf_map_lookup_elem(&inflight_writes, &tid);
	if (!info)
		return;

	/* Copy needed fields to stack before deleting map entry. */
	struct inflight_write saved = *info;
	bpf_map_delete_elem(&inflight_writes, &tid);

	if (ret <= 0)
		return;

	rg_u64 ino = saved.ino;
	struct runguard_pipe_cfg *cfg = bpf_map_lookup_elem(&tracked_pipes, &ino);
	if (!cfg)
		return;

	rg_u64 nwritten = (rg_u64)ret;
	rg_u8 dir = saved.dir & 1U;

	rg_u32 zero = 0;
	struct runguard_ebpf_stats *st = bpf_map_lookup_elem(&stats, &zero);
	if (st)
		__sync_fetch_and_add(&st->total_bytes[dir], nwritten);

	rg_u64 new_total = __sync_add_and_fetch(&cfg->bytes_written, nwritten);

	rg_u64 capture_len = nwritten;
	if (cfg->enforce_limit && new_total > cfg->streamsize) {
		rg_u64 prev_total = new_total - nwritten;
		capture_len = prev_total < cfg->streamsize ? (cfg->streamsize - prev_total) : 0;

		if (st)
			st->streamsize_exceeded[dir] = 1;
		if (!cfg->limit_hit) {
			cfg->limit_hit = 1;
			if (cfg->limit_signal > 0)
				bpf_send_signal(cfg->limit_signal);
			emit_control_event(saved.enter_ts_ns, dir, RUNGUARD_EVENT_LIMIT_EXCEEDED);
		}
	}

	if (!cfg->capture_data || capture_len == 0)
		return;

	if (saved.vlen == 0) {
		emit_user_buffer(saved.buf_addr, capture_len, saved.enter_ts_ns, dir, st);
	} else {
		rg_u64 rem = capture_len;
		rg_u32 max_iov = saved.vlen > 16 ? 16 : saved.vlen;
		for (rg_u32 i = 0; i < 16; i++) {
			if (i >= max_iov || rem == 0)
				break;
			struct user_iovec iov = {};
			if (bpf_probe_read_user(&iov, sizeof(iov),
			                        (const void *)(saved.buf_addr + (rg_u64)i * sizeof(iov))) != 0) {
				if (st) {
					__sync_fetch_and_add(&st->dropped_events, 1);
					__sync_fetch_and_add(&st->dropped_bytes, rem);
				}
				break;
			}
			if (iov.iov_len == 0)
				continue;
			rg_u64 take = iov.iov_len > rem ? rem : iov.iov_len;
			emit_user_buffer(iov.iov_base, take, saved.enter_ts_ns, dir, st);
			rem -= take;
		}
		if (rem > 0 && st)
			__sync_fetch_and_add(&st->dropped_bytes, rem);
	}
}

SEC("tracepoint/syscalls/sys_enter_write")
int on_sys_enter_write(struct tp_sys_enter_write *ctx)
{
	handle_write_enter(ctx->fd, ctx->buf, 0);
	return 0;
}

SEC("tracepoint/syscalls/sys_exit_write")
int on_sys_exit_write(struct tp_sys_exit_rw *ctx)
{
	handle_write_exit(ctx->ret);
	return 0;
}

SEC("tracepoint/syscalls/sys_enter_writev")
int on_sys_enter_writev(struct tp_sys_enter_writev *ctx)
{
	handle_write_enter(ctx->fd, ctx->vec, (rg_u32)ctx->vlen);
	return 0;
}

SEC("tracepoint/syscalls/sys_exit_writev")
int on_sys_exit_writev(struct tp_sys_exit_rw *ctx)
{
	handle_write_exit(ctx->ret);
	return 0;
}

SEC("fexit/pipe_release")
int BPF_PROG(on_pipe_release, struct inode *inode, struct file *file, int ret)
{
	(void)file;
	(void)ret;

	if (!inode)
		return 0;

	rg_u64 ino = (rg_u64)BPF_CORE_READ(inode, i_ino);
	struct runguard_pipe_cfg *cfg = bpf_map_lookup_elem(&tracked_pipes, &ino);
	if (!cfg)
		return 0;

	struct pipe_inode_info *pipe = BPF_CORE_READ(inode, i_pipe);
	if (!pipe)
		return 0;

	unsigned int writers = BPF_CORE_READ(pipe, writers);
	if (writers == 0) {
		emit_control_event(bpf_ktime_get_ns(), cfg->dir & 1U, RUNGUARD_EVENT_EOF);
	}
	return 0;
}
