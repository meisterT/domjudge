ifndef TOPDIR
TOPDIR=../..
endif
include $(TOPDIR)/Makefile.global

TESTCASES = J_closes_stdout J_returns_42 J_returns_43 S_exits_early J_exits_early S_closes_stdin S_doesnt_write J_doesnt_write sigterm timeout_with_traffic
RUNPIPES = runpipe

TESTCASES_JUDGE = $(TESTCASES:=/judge)
TESTCASES_SOLUTION = $(TESTCASES:=/solution)
TESTCASES_OUTPUTS = $(TESTCASES:=/output.txt) $(TESTCASES:=/stderr.txt)

TESTCASES_TARGETS = $(TESTCASES:%=testcase/%)

test: test_interaction_log_run test_ebpf_object_run test_interactive_features $(TESTCASES_TARGETS)

test_interaction_log: test_interaction_log.cc ../interaction_log.h
	$(CXX) $(CXXFLAGS) -I.. -o $@ $<

test_interaction_log_run: test_interaction_log
	@printf "========================\n"
	@printf "\033[32;1mRunning InteractionLog unit tests\033[0m\n"
	@printf "========================\n"
	./test_interaction_log

../runguard_ebpf.o:
	$(MAKE) -C .. runguard_ebpf.o

test_ebpf_object: test_ebpf_object.cc ../runguard_ebpf.h ../runguard_ebpf_shared.h ../runguard_ebpf.o
	$(CXX) $(CXXFLAGS) -I.. -o $@ test_ebpf_object.cc ../runguard_ebpf.o $(LIBBPF)

test_ebpf_object_run: test_ebpf_object
	@printf "========================\n"
	@printf "\033[32;1mRunning eBPF ELF object verification\033[0m\n"
	@printf "========================\n"
	./test_ebpf_object

test_interactive_features:
	@printf "========================\n"
	@printf "\033[32;1mRunning interactive feature tests\033[0m\n"
	@printf "========================\n"
	./test_interactive_features.sh ../runpipe

testcase/%: TESTCASE = $*
testcase/%: %/judge %/solution
	@printf "========================\n"
	@printf "\033[32;1mTesting %s\033[0m\n" $(TESTCASE)
	@printf "========================\n"
	for runpipe in $(RUNPIPES); do \
		$(MAKE) test/$$runpipe TESTCASE=$(TESTCASE); \
	done

test/%: RUNPIPE = $*
test/%:
	$(info Testing $(TESTCASE) with $(RUNPIPE))
	cd $(TESTCASE) && ./run.sh ../../$(RUNPIPE)


%/judge: %/judge.c
	$(CC) $(CFLAGS) -o $@ $<

%/solution: %/solution.c
	$(CC) $(CFLAGS) -o $@ $<

clean-l:
	-rm -f test_interaction_log test_ebpf_object $(TESTCASES_JUDGE) $(TESTCASES_SOLUTION) $(TESTCASES_OUTPUTS)

.PHONY: test test_interaction_log_run test_ebpf_object_run test_interactive_features
