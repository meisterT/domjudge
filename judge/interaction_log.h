/*
 * interaction_log.h -- Timestamped interaction transcript writer with single-syscall
 *                      writev streaming and optional bounded tail ring-buffer.
 *
 * Part of the DOMjudge Programming Contest Jury System and licensed
 * under the GNU GPL. See README and COPYING for details.
 */

#ifndef INTERACTION_LOG_H
#define INTERACTION_LOG_H

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>
#include <vector>

class InteractionLog {
public:
	InteractionLog() = default;

	InteractionLog(const InteractionLog &) = delete;
	InteractionLog &operator=(const InteractionLog &) = delete;

	~InteractionLog() {
		close_file();
	}

	// Open the output log file. If path is empty, logging is disabled (no-op).
	// If max_bytes > 0, records are buffered in an in-memory circular tail buffer
	// of size max_bytes and written out once on flush()/close_file().
	bool open_file(const std::string &path, size_t max_bytes = 0) {
		close_file();
		path_ = path;
		max_bytes_ = max_bytes;
		dropped_bytes_ = 0;
		kernel_dropped_bytes_ = 0;
		flushed_ = false;

		if (path_.empty()) {
			return true;
		}

		start_ = std::chrono::steady_clock::now();
		fd_ = ::open(path_.c_str(), O_CREAT | O_CLOEXEC | O_WRONLY | O_TRUNC,
		             S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP);
		if (fd_ < 0) {
			return false;
		}

		if (max_bytes_ > 0) {
			ring_.assign(max_bytes_, '\0');
			ring_write_pos_ = 0;
			ring_used_ = 0;
		}
		return true;
	}

	bool is_open() const { return fd_ >= 0; }

	size_t dropped_bytes() const { return dropped_bytes_ + kernel_dropped_bytes_; }

	void note_kernel_dropped(size_t bytes) {
		kernel_dropped_bytes_ += bytes;
	}

	void write_data(const char *data, size_t size, char direction, int64_t elapsed_ms = -1) {
		if (fd_ < 0 || size == 0) {
			return;
		}
		int64_t ms = elapsed_ms >= 0 ? elapsed_ms : current_elapsed_ms();
		int time_sec = static_cast<int>(ms / 1000);
		int time_millis = static_cast<int>(ms % 1000);

		char header[64];
		int header_len = std::snprintf(header, sizeof(header), "[%3d.%03ds/%zu]%c: ",
		                               time_sec, time_millis, size, direction);
		if (header_len <= 0 || static_cast<size_t>(header_len) >= sizeof(header)) {
			return;
		}

		static char nl = '\n';
		if (max_bytes_ == 0) {
			struct iovec iov[3] = {
				{ header, static_cast<size_t>(header_len) },
				{ const_cast<char *>(data), size },
				{ &nl, 1 }
			};
			writev_all_fd(fd_, iov, 3);
		} else {
			append_ring(header, static_cast<size_t>(header_len));
			append_ring(data, size);
			append_ring(&nl, 1);
		}
	}

	void write_eof(char direction, int64_t elapsed_ms = -1) {
		if (fd_ < 0) {
			return;
		}
		int64_t ms = elapsed_ms >= 0 ? elapsed_ms : current_elapsed_ms();
		int time_sec = static_cast<int>(ms / 1000);
		int time_millis = static_cast<int>(ms % 1000);

		char eofbuf[64];
		int len = std::snprintf(eofbuf, sizeof(eofbuf), "[%3d.%03ds/0]%c",
		                        time_sec, time_millis, direction);
		if (len <= 0 || static_cast<size_t>(len) >= sizeof(eofbuf)) {
			return;
		}
		if (max_bytes_ == 0) {
			write_all_fd(fd_, eofbuf, static_cast<size_t>(len));
		} else {
			append_ring(eofbuf, static_cast<size_t>(len));
		}
	}

	void flush() {
		if (fd_ < 0 || flushed_) {
			return;
		}
		flushed_ = true;

		if (max_bytes_ > 0) {
			size_t total_dropped = dropped_bytes_ + kernel_dropped_bytes_;
			if (total_dropped > 0) {
				char notice[96];
				int n = std::snprintf(notice, sizeof(notice),
				                      "[... truncated %zu bytes ...]\n", total_dropped);
				if (n > 0) {
					write_all_fd(fd_, notice, static_cast<size_t>(n));
				}
			}
			if (ring_used_ > 0) {
				if (ring_used_ < max_bytes_) {
					write_all_fd(fd_, ring_.data(), ring_used_);
				} else {
					struct iovec iov[2];
					int iovcnt = 0;
					size_t tail_len = max_bytes_ - ring_write_pos_;
					if (tail_len > 0) {
						iov[iovcnt++] = { ring_.data() + ring_write_pos_, tail_len };
					}
					if (ring_write_pos_ > 0) {
						iov[iovcnt++] = { ring_.data(), ring_write_pos_ };
					}
					if (iovcnt > 0) {
						writev_all_fd(fd_, iov, iovcnt);
					}
				}
			}
		} else if (kernel_dropped_bytes_ > 0) {
			char notice[96];
			int n = std::snprintf(notice, sizeof(notice),
			                      "\n[... kernel ringbuf dropped %zu bytes ...]\n",
			                      kernel_dropped_bytes_);
			if (n > 0) {
				write_all_fd(fd_, notice, static_cast<size_t>(n));
			}
		}
	}

	bool close_file() {
		if (fd_ < 0) {
			return true;
		}
		flush();
		int rc = ::close(fd_);
		fd_ = -1;
		return rc == 0;
	}

private:
	static void write_all_fd(int fd, const char *data, size_t size) {
		size_t offset = 0;
		while (offset < size) {
			ssize_t n = ::write(fd, data + offset, size - offset);
			if (n < 0) {
				if (errno == EINTR) continue;
				break;
			}
			offset += static_cast<size_t>(n);
		}
	}

	static void writev_all_fd(int fd, struct iovec *iov, int iovcnt) {
		int idx = 0;
		while (idx < iovcnt) {
			ssize_t n = ::writev(fd, iov + idx, iovcnt - idx);
			if (n < 0) {
				if (errno == EINTR) continue;
				break;
			}
			size_t written = static_cast<size_t>(n);
			while (idx < iovcnt && written >= iov[idx].iov_len) {
				written -= iov[idx].iov_len;
				idx++;
			}
			if (idx < iovcnt && written > 0) {
				iov[idx].iov_base = static_cast<char *>(iov[idx].iov_base) + written;
				iov[idx].iov_len -= written;
			}
		}
	}

	int64_t current_elapsed_ms() const {
		auto dur = std::chrono::steady_clock::now() - start_;
		auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(dur).count();
		return ms < 0 ? 0 : ms;
	}

	void append_ring(const char *data, size_t size) {
		if (size == 0) {
			return;
		}
		if (size >= max_bytes_) {
			dropped_bytes_ += ring_used_ + (size - max_bytes_);
			std::memcpy(ring_.data(), data + (size - max_bytes_), max_bytes_);
			ring_write_pos_ = 0;
			ring_used_ = max_bytes_;
			return;
		}

		if (ring_used_ + size > max_bytes_) {
			dropped_bytes_ += (ring_used_ + size) - max_bytes_;
		}

		size_t first = std::min(size, max_bytes_ - ring_write_pos_);
		std::memcpy(ring_.data() + ring_write_pos_, data, first);
		size_t second = size - first;
		if (second > 0) {
			std::memcpy(ring_.data(), data + first, second);
		}
		ring_write_pos_ = (ring_write_pos_ + size) % max_bytes_;
		ring_used_ = std::min(max_bytes_, ring_used_ + size);
	}

	int fd_ = -1;
	std::string path_;
	size_t max_bytes_ = 0;
	size_t dropped_bytes_ = 0;
	size_t kernel_dropped_bytes_ = 0;
	bool flushed_ = false;
	std::chrono::time_point<std::chrono::steady_clock> start_{};

	std::vector<char> ring_;
	size_t ring_write_pos_ = 0;
	size_t ring_used_ = 0;
};

#endif /* INTERACTION_LOG_H */
