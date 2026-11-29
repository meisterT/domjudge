/*
 * Unit test verifying the embedded CO-RE eBPF ELF object via libbpf
 * (requires no kernel privileges).
 */

#include "runguard_ebpf.h"

#include <cstdio>
#include <cstdlib>
#include <string>

int main()
{
	std::string err;
	if (!EbpfPipeTap::verify_embedded_object(&err)) {
		std::fprintf(stderr, "FAIL: EbpfPipeTap::verify_embedded_object: %s\n", err.c_str());
		return 1;
	}
	std::printf("PASS: EbpfPipeTap::verify_embedded_object\n");
	return 0;
}
