ifndef TOPDIR
TOPDIR=..
endif
include $(TOPDIR)/Makefile.global

TARGETS = runguard runpipe evict

SUBST_FILES = judgedaemon chroot-startstop.sh create_cgroups \
              create-cgroups.service domjudge-judgedaemon@.service

judgehost: $(TARGETS) $(SUBST_FILES)

$(SUBST_FILES): %: %.in $(TOPDIR)/paths.mk
	$(substconfigvars)

evict: evict.c $(LIBHEADERS) $(LIBSOURCES)
	$(CC) $(CFLAGS) -o $@ $< $(LIBSOURCES)

runguard_ebpf.bpf.o: runguard_ebpf.bpf.c runguard_ebpf_shared.h
	$(CLANG) $(BPF_CFLAGS) -c -o $@ $<

runguard_ebpf.bpf.h: runguard_ebpf.bpf.o
	{ \
		echo "/* Auto-generated from $< -- do not edit */"; \
		echo "static const unsigned char runguard_ebpf_bpf_o[] = {"; \
		od -An -tx1 -v $< | awk '{for (i = 1; i <= NF; i++) printf "0x%s,", $$i; printf "\n"}'; \
		echo "};"; \
		printf "static const size_t runguard_ebpf_bpf_o_len = %s;\n" "$$(wc -c < $<)"; \
	} > $@.tmp && mv $@.tmp $@

runguard_ebpf.o: runguard_ebpf.cc runguard_ebpf.h runguard_ebpf_shared.h runguard_ebpf.bpf.h
	$(CXX) $(CXXFLAGS) -c -o $@ $<

runguard: runguard.cc interaction_log.h runguard_ebpf.h runguard_ebpf_shared.h runguard_ebpf.o $(LIBHEADERS) $(LIBSOURCES) $(TOPDIR)/etc/runguard-config.h
	$(CXX) $(CXXFLAGS) -o $@ $< runguard_ebpf.o $(LIBSOURCES) $(LIBCGROUP) $(LIBBPF)

runpipe: runguard
	ln -sf runguard $@

install-judgehost:
	$(INSTALL_PROG) -t $(DESTDIR)$(judgehost_libjudgedir) \
		compile.sh build_executable.sh testcase_run.sh chroot-startstop.sh \
		check_diff.sh evict version_check.sh
	$(INSTALL_DATA) -t $(DESTDIR)$(judgehost_libjudgedir) \
		judgedaemon.main.php run-interactive.sh
	$(INSTALL_PROG) -t $(DESTDIR)$(judgehost_bindir) \
		judgedaemon runguard create_cgroups
	ln -sf runguard $(DESTDIR)$(judgehost_bindir)/runpipe

clean-l:
	-rm -f $(TARGETS) $(TARGETS:%=%$(OBJEXT)) runguard_ebpf.bpf.o runguard_ebpf.bpf.h runguard_ebpf.bpf.h.tmp runguard_ebpf$(OBJEXT)

distclean-l:
	-rm -f $(SUBST_FILES)
