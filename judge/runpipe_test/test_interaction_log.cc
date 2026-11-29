/*
 * Unit tests for InteractionLog (writev streaming and bounded tail ring-buffer).
 */

#include "../../judge/interaction_log.h"

#include <cassert>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <unistd.h>

static std::string read_file(const std::string &path)
{
	std::ifstream ifs(path, std::ios::binary);
	std::ostringstream oss;
	oss << ifs.rdbuf();
	return oss.str();
}

static std::string make_temp_path()
{
	char tmpl[] = "/tmp/dj_ilog_test_XXXXXX";
	int fd = mkstemp(tmpl);
	assert(fd >= 0);
	close(fd);
	return std::string(tmpl);
}

static void test_unlimited_writev()
{
	std::string path = make_temp_path();
	{
		InteractionLog log;
		assert(log.open_file(path, 0));
		log.write_data("hello", 5, '>', 123);
		log.write_data("world", 5, '<', 456);
		log.write_eof(']', 789);
		assert(log.close_file());
	}

	std::string out = read_file(path);
	unlink(path.c_str());

	std::string expected =
	    "[  0.123s/5]>: hello\n"
	    "[  0.456s/5]<: world\n"
	    "[  0.789s/0]]";
	assert(out == expected);
}

static void test_tail_ringbuf()
{
	std::string path = make_temp_path();
	{
		InteractionLog log;
		assert(log.open_file(path, 64));
		for (int i = 0; i < 20; i++) {
			std::string msg = "msg_" + std::to_string(i);
			log.write_data(msg.data(), msg.size(), (i % 2 == 0) ? '>' : '<', i * 10);
		}
		assert(log.dropped_bytes() > 0);
		assert(log.close_file());
	}

	std::string out = read_file(path);
	unlink(path.c_str());

	assert(out.find("[... truncated ") == 0);
	assert(out.find("msg_19\n") != std::string::npos);
	assert(out.find("msg_0\n") == std::string::npos);
}

static void test_oversized_write_and_kernel_drops()
{
	std::string path = make_temp_path();
	{
		InteractionLog log;
		assert(log.open_file(path, 32));
		std::string big(200, 'A');
		big += "TAIL_MARKER";
		log.write_data(big.data(), big.size(), '<', 5);
		log.note_kernel_dropped(42);
		assert(log.close_file());
	}

	std::string out = read_file(path);
	unlink(path.c_str());

	assert(out.find("[... truncated ") == 0);
	assert(out.find("TAIL_MARKER\n") != std::string::npos);
}

int main()
{
	test_unlimited_writev();
	test_tail_ringbuf();
	test_oversized_write_and_kernel_drops();
	std::cout << "InteractionLog unit tests passed.\n";
	return 0;
}
