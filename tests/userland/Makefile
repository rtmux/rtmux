#
# Makefile for tests/userland — Syscall Conformance Test Suite
#

.DEFAULT_GOAL := all

include ../../mk/def.mk
include ../../mk/recurse.mk
include ../../userland/lib/common.mk

SRCS = main.c timers.c sync.c prio-loan.c printf-test.c stdio-exit.c setjmp-test.c signals-test.c time-test.c \
       strftime-test.c \
       notifications.c vfs.c loader-fd-baseline.c timer-overdue.c posix-options.c capgate.c debug-lifetime.c trace-negative.c \
       user-ptr-negative.c sync-gone.c serial-unblock.c leak.c native-io-boundaries.c io-reply-count.c \
       qsort-test.c report.c test-util.c getopt-test.c env-test.c sysconf-test.c malloc-stats-test.c \
       pte-partial.c pgrp-races.c exec-swap.c exec-signal.c kill-busy.c kill-slow-reap.c exit-unmap.c query-reap.c syschan-fail.c exit-reap.c reply-claim.c xfer-resume.c cap-step.c rcvid-reuse.c remote-ipc.c reply-fault.c shm-past-end.c sticky-reload.c object-release.c msync-fail.c write-undo.c dup-reopen.c loader-exit.c slot-chunk.c thread-exit.c conn-teardown.c tty-owner.c stack-guard.c stack-cache.c map-churn.c exec-path-max.c orphan-hup.c pipe-churn.c crash-storm.c rt-abuse.c shared-text.c soak.c memcap-contend.c yield-steal.c perm.c vi-save-shm.c spawn-signal.c \
       pci-owner.c name-owner.c readdir-errors.c
OBJS = $(SRCS:%.c=$(OBJDIR)/%.o)
# Single-file helper programs built by the rules below, outside the main binary.
PROBE_OBJS = $(addprefix $(OBJDIR)/, crypttest.o setuid-probe.o preload-probe.o \
                                     sync-ignore.o slow-server.o no-syschan.o \
                                     auxv-probe.o vi-save-reset.o own-malloc.o \
                                     stack-note.o sigdisp.o readdir-inject.o)
PROG = $(BUILD_BASE)/syscall_testing
CRYPTTEST = $(BUILD_BASE)/crypttest

# Recurse into rt-latency/ as a real phony prerequisite so the jobserver
# can schedule it in parallel with $(PROG).  The wildcard guard keeps a
# stale checkout that lacks the subdir from breaking `make` and `make clean`.
ifneq ($(wildcard rt-latency/Makefile),)
$(call RTMUX_RECURSE_DIRS,rt-latency)
RT_LATENCY_TARGETS = rt-latency
RT_LATENCY_CLEAN   = clean-rt-latency
endif
ifneq ($(wildcard lock-rank-stress/Makefile),)
$(call RTMUX_RECURSE_DIRS,lock-rank-stress)
LOCK_RANK_STRESS_TARGETS = lock-rank-stress
LOCK_RANK_STRESS_CLEAN   = clean-lock-rank-stress
endif
ifneq ($(wildcard namespace-roundtrip/Makefile),)
$(call RTMUX_RECURSE_DIRS,namespace-roundtrip)
NAMESPACE_ROUNDTRIP_TARGETS = namespace-roundtrip
NAMESPACE_ROUNDTRIP_CLEAN   = clean-namespace-roundtrip
endif

SYNC_IGNORE = $(BUILD_BASE)/sync-ignore
SLOW_SERVER = $(BUILD_BASE)/slow-server
NO_SYSCHAN = $(BUILD_BASE)/no-syschan
VI_SAVE_RESET = $(BUILD_BASE)/vi-save-reset
OWN_MALLOC = $(BUILD_BASE)/own-malloc
STACK_NOTE = $(BUILD_BASE)/stack-note
SIGDISP = $(BUILD_BASE)/sigdisp
AUXV_PROBE = $(BUILD_BASE)/auxv-probe
AUXV_PROBE_STATIC = $(BUILD_BASE)/auxv-probe-static

PROBE = $(BUILD_BASE)/setuid-probe
PROBE_PLAIN = $(BUILD_BASE)/setuid-probe-plain
PROBE_SETGID = $(BUILD_BASE)/setgid-probe
PRELOAD_PROBE = $(BUILD_BASE)/preload-probe.so
READDIR_INJECT = $(BUILD_BASE)/readdir-inject.so

all: $(PROG) $(CRYPTTEST) $(PROBE) $(PROBE_PLAIN) $(PROBE_SETGID) $(PRELOAD_PROBE) \
     $(READDIR_INJECT) \
     $(SYNC_IGNORE) $(SLOW_SERVER) $(NO_SYSCHAN) $(AUXV_PROBE) $(AUXV_PROBE_STATIC) \
     $(VI_SAVE_RESET) $(OWN_MALLOC) $(STACK_NOTE) $(SIGDISP) $(RT_LATENCY_TARGETS) \
     $(LOCK_RANK_STRESS_TARGETS) $(NAMESPACE_ROUNDTRIP_TARGETS)

$(OBJDIR)/%.o: %.c test.h test-util.h inject-reap.h
	$(rtmux-cc)

# The pci-server protocol headers (pci-serv.h, pci.h).
$(OBJDIR)/pci-owner.o: CPPFLAGS += -I../../servers/pci/include

$(PROG): $(OBJS) $(CRT0_O) $(LIBC_SO)
	@mkdir -p $(@D)
	$(msg) LD $@
	$(Q)$(LD) -nostdlib -o $@ $(CRT0_O) $(OBJS) $(LIBC_SO)

$(CRYPTTEST): $(OBJDIR)/crypttest.o $(CRT0_O) $(LIBC_SO)
	@mkdir -p $(@D)
	$(msg) LD $@
	$(Q)$(LD) -nostdlib -o $@ $(CRT0_O) $(OBJDIR)/crypttest.o $(LIBC_SO)

# One source, three binaries: the install step gives setuid-probe the set-uid
# bit, setgid-probe the set-gid bit, and the plain twin neither.
$(PROBE) $(PROBE_PLAIN) $(PROBE_SETGID): \
        $(OBJDIR)/setuid-probe.o $(CRT0_O) $(LIBC_SO)
	@mkdir -p $(@D)
	$(msg) LD $@
	$(Q)$(LD) -nostdlib -o $@ $(CRT0_O) $(OBJDIR)/setuid-probe.o $(LIBC_SO)

# Real LD_PRELOAD objects, linked with lld like libc.so.
$(OBJDIR)/preload-probe.o $(OBJDIR)/readdir-inject.o: $(OBJDIR)/%.o: %.c
	@mkdir -p $(@D)
	$(msg) CC $@
	$(Q)$(CC) $(CPPFLAGS) $(CFLAGS) -fPIC $(DEPFLAGS) -c -o $@ $<

$(PRELOAD_PROBE) $(READDIR_INJECT): $(BUILD_BASE)/%.so: $(OBJDIR)/%.o
	@mkdir -p $(@D)
	$(msg) LD $@
	$(Q)$(LDSHARED) -nostdlib -Wl,-soname,$(@F) -o $@ $<

$(SYNC_IGNORE): $(OBJDIR)/sync-ignore.o $(CRT0_O) $(LIBC_SO)
	@mkdir -p $(@D)
	$(msg) LD $@
	$(Q)$(LD) -nostdlib -o $@ $(CRT0_O) $(OBJDIR)/sync-ignore.o $(LIBC_SO)

$(SLOW_SERVER): $(OBJDIR)/slow-server.o $(CRT0_O) $(LIBC_SO)
	@mkdir -p $(@D)
	$(msg) LD $@
	$(Q)$(LD) -nostdlib -o $@ $(CRT0_O) $(OBJDIR)/slow-server.o $(LIBC_SO)

$(VI_SAVE_RESET): $(OBJDIR)/vi-save-reset.o $(CRT0_O) $(LIBC_SO)
	@mkdir -p $(@D)
	$(msg) LD $@
	$(Q)$(LD) -nostdlib -o $@ $(CRT0_O) $(OBJDIR)/vi-save-reset.o $(LIBC_SO)

$(OWN_MALLOC): $(OBJDIR)/own-malloc.o $(CRT0_O) $(LIBC_SO)
	@mkdir -p $(@D)
	$(msg) LD $@
	$(Q)$(LD) -nostdlib -o $@ $(CRT0_O) $(OBJDIR)/own-malloc.o $(LIBC_SO)

$(SIGDISP): $(OBJDIR)/sigdisp.o $(CRT0_O) $(LIBC_SO)
	@mkdir -p $(@D)
	$(msg) LD $@
	$(Q)$(LD) -nostdlib -o $@ $(CRT0_O) $(OBJDIR)/sigdisp.o $(LIBC_SO)

# The overflow of stack-guard.c on the stack its own note asks for.
$(STACK_NOTE): $(OBJDIR)/stack-note.o $(OBJDIR)/stack-guard.o $(CRT0_O) $(LIBC_SO)
	@mkdir -p $(@D)
	$(msg) LD $@
	$(Q)$(LD) -nostdlib -o $@ $(CRT0_O) $(OBJDIR)/stack-note.o $(OBJDIR)/stack-guard.o $(LIBC_SO)

# No crt0: the program has its own _start and never runs libc's start-up.
$(NO_SYSCHAN): $(OBJDIR)/no-syschan.o $(LIBC_SO)
	@mkdir -p $(@D)
	$(msg) LD $@
	$(Q)$(LD) -nostdlib -o $@ $(OBJDIR)/no-syschan.o $(LIBC_SO)

# One source, two images: one with the dynamic linker, one with no interpreter.
$(AUXV_PROBE): $(OBJDIR)/auxv-probe.o $(CRT0_O) $(LIBC_SO)
	@mkdir -p $(@D)
	$(msg) LD $@
	$(Q)$(LD) -nostdlib -o $@ $(CRT0_O) $(OBJDIR)/auxv-probe.o $(LIBC_SO)

$(AUXV_PROBE_STATIC): $(OBJDIR)/auxv-probe.o $(CRT0_O) $(LIBC_A)
	@mkdir -p $(@D)
	$(msg) LD $@
	$(Q)$(LD) -nostdlib -static -e auxv_probe_static_start -o $@ $(CRT0_O) \
	    $(OBJDIR)/auxv-probe.o \
	    --start-group $(LIBC_A) --end-group

# Each entry is a path under $(BUILD_BASE) to a built binary; the install dst in
# $(INITRAMFS_DIR)/bin/ is just the basename. crypttest is built but not shipped.
INSTALL_BIN = syscall_testing \
              setuid-probe \
              setuid-probe-plain \
              setgid-probe \
              sync-ignore \
              slow-server \
              no-syschan \
              vi-save-reset \
              own-malloc \
              stack-note \
              sigdisp \
              auxv-probe \
              auxv-probe-static \
              rt-latency/rt-latency \
              rt-latency/timer-jitter \
              rt-latency/pi-inversion-xfail \
              rt-latency/lkl-gate \
              rt-latency/lkl-measure \
              rt-latency/lkl-native-test \
              rt-latency/lkl-multi-test \
              rt-latency/lkl-fsd-read-test \
              rt-latency/lkl-fsd-whole-io-test \
              rt-latency/lkl-fsd-append-test \
              rt-latency/lkl-fsd-sync-test \
              rt-latency/lkl-supervisor \
              rt-latency/lkl-stale-handle-test \
              rt-latency/lkl-contain-test \
              rt-latency/lkl-runmask \
              rt-latency/lkl-backpressure-test \
              rt-latency/lkl-netd-poll-test \
              rt-latency/lkl-netd-block-test \
              rt-latency/lkl-netd-close-test \
              rt-latency/lkl-iommu-probe \
              rt-latency/rcu-lookup-measure \
              rt-latency/revoke-stress \
              rt-latency/tracelogger \
              rt-latency/ipc-roundtrip \
              rt-latency/ipc-priority-donation \
              rt-latency/mem-pressure \
              rt-latency/irq-notify \
              rt-latency/irq-latency \
              rt-latency/gpio-latency \
              rt-latency/tickless-idle \
              rt-latency/monotonic-time \
              rt-latency/rr-fairness \
              rt-latency/sporadic-budget \
              rt-latency/logger-restart \
              rt-latency/preempt-latency \
              rt-latency/mutex-wake \
              rt-latency/mutex-uncontended \
              rt-latency/icount-gate \
              rt-latency/timer-coupling \
              rt-latency/ipc-contention \
              rt-latency/ist-drain-load \
              rt-latency/teardown-span \
              rt-latency/pte-span \
              rt-latency/spawn-bss-0 \
              rt-latency/spawn-bss-8m \
              lock-rank-stress/lock-rank-stress \
              namespace-roundtrip/namespace-roundtrip

install: all
	$(Q)mkdir -p $(INITRAMFS_DIR)/bin
	$(Q)for src in $(INSTALL_BIN); do \
		dst=$(INITRAMFS_DIR)/bin/$${src##*/}; \
		cp $(BUILD_BASE)/$$src $$dst || exit 1; \
		$(STRIP) --strip-unneeded $$dst || exit 1; \
	done
	$(Q)chmod 4755 $(INITRAMFS_DIR)/bin/setuid-probe
	$(Q)chmod 2755 $(INITRAMFS_DIR)/bin/setgid-probe
	$(Q)mkdir -p $(INITRAMFS_DIR)/lib
	$(Q)cp $(PRELOAD_PROBE) $(INITRAMFS_DIR)/lib/preload-probe.so
	$(Q)$(STRIP) --strip-unneeded $(INITRAMFS_DIR)/lib/preload-probe.so
	$(Q)cp $(READDIR_INJECT) $(INITRAMFS_DIR)/lib/readdir-inject.so
	$(Q)$(STRIP) --strip-unneeded $(INITRAMFS_DIR)/lib/readdir-inject.so
	$(Q)cp sh-posix/test.sh $(INITRAMFS_DIR)/bin/sh-posix-test
	$(Q)cp sh-posix/quote-run.sh $(INITRAMFS_DIR)/bin/sh-posix-quote-run
	$(Q)cp sh-posix/quote-cases.dat $(INITRAMFS_DIR)/bin/sh-posix-quote-cases
	$(Q)cp sh-posix/gaps.sh $(INITRAMFS_DIR)/bin/sh-posix-gaps
	$(Q)cp toolbox/test.sh $(INITRAMFS_DIR)/bin/toolbox-test

clean: $(RT_LATENCY_CLEAN) $(LOCK_RANK_STRESS_CLEAN) $(NAMESPACE_ROUNDTRIP_CLEAN)
	$(Q)rm -rf $(BUILD_BASE)

.PHONY: all install clean

$(eval $(call dep-include,$(OBJS) $(PROBE_OBJS)))
