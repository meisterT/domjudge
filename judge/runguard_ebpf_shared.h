/*
 * runguard_ebpf_shared.h -- Shared types between runguard eBPF program and
 *                           userspace consumer.
 *
 * Part of the DOMjudge Programming Contest Jury System and licensed
 * under the GNU GPL. See README and COPYING for details.
 */

#ifndef RUNGUARD_EBPF_SHARED_H
#define RUNGUARD_EBPF_SHARED_H

#ifdef __BPF__
typedef unsigned char      rg_u8;
typedef unsigned short     rg_u16;
typedef unsigned int       rg_u32;
typedef unsigned long long rg_u64;
#else
#include <cstdint>
typedef uint8_t  rg_u8;
typedef uint16_t rg_u16;
typedef uint32_t rg_u32;
typedef uint64_t rg_u64;
#endif

/* Maximum payload bytes per ring-buffer event chunk (power of 2 for verifier). */
#define RUNGUARD_BPF_CHUNK_SIZE 16384U

/* Direction indices matching interactive process indices. */
#define RUNGUARD_DIR_VALIDATOR_TO_SOL 0U /* '>' */
#define RUNGUARD_DIR_SOL_TO_VALIDATOR 1U /* '<' */

/* Ring-buffer event kinds. */
#define RUNGUARD_EVENT_DATA           0U
#define RUNGUARD_EVENT_EOF            1U
#define RUNGUARD_EVENT_LIMIT_EXCEEDED 2U

/* Per-pipe tracking configuration keyed by pipefs inode number (st_ino). */
struct runguard_pipe_cfg {
	rg_u64 streamsize;     /* Max allowed bytes when enforce_limit != 0 */
	rg_u64 bytes_written;  /* Atomic running total of written bytes */
	rg_u32 limit_signal;   /* Signal to send on overflow (e.g. SIGXFSZ) */
	rg_u8  dir;            /* RUNGUARD_DIR_* */
	rg_u8  enforce_limit;  /* Non-zero to enforce streamsize via signal */
	rg_u8  capture_data;   /* Non-zero to copy payload bytes into ringbuf */
	rg_u8  limit_hit;      /* Set to 1 once overflow triggers */
};

/* Global stats map entry (index 0). */
struct runguard_ebpf_stats {
	rg_u64 total_bytes[2];
	rg_u64 dropped_events;
	rg_u64 dropped_bytes;
	rg_u8  streamsize_exceeded[2];
	rg_u8  pad[6];
};

/* Fixed header prepended to every event emitted into the BPF ring buffer. */
struct runguard_pipe_event_hdr {
	rg_u64 ts_ns; /* Kernel monotonic timestamp (bpf_ktime_get_ns) at write entry */
	rg_u32 len;   /* Payload bytes immediately following this header */
	rg_u8  dir;   /* RUNGUARD_DIR_* */
	rg_u8  kind;  /* RUNGUARD_EVENT_* */
	rg_u8  pad[2];
};

/* Scratch buffer layout used in per-CPU array map. */
struct runguard_pipe_event {
	struct runguard_pipe_event_hdr hdr;
	rg_u8 data[RUNGUARD_BPF_CHUNK_SIZE];
};

#endif /* RUNGUARD_EBPF_SHARED_H */
