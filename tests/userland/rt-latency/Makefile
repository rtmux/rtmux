#
# Realtime validation probes.
#

include ../../../mk/def.mk
include ../../../userland/lib/common.mk

CPPFLAGS += -I../../../servers/pci/include

# Each probe is one source of its name, linked alone; rt-latency is built
# from latency.c.
PROBES = timer-jitter pi-inversion-xfail lkl-gate lkl-measure lkl-native-test \
         lkl-multi-test lkl-fsd-read-test lkl-fsd-whole-io-test lkl-fsd-append-test lkl-fsd-sync-test \
         lkl-supervisor \
         lkl-stale-handle-test lkl-contain-test lkl-runmask \
         lkl-backpressure-test lkl-netd-poll-test lkl-netd-block-test lkl-netd-close-test \
         lkl-iommu-probe tracelogger \
         rcu-lookup-measure revoke-stress ipc-roundtrip ipc-priority-donation \
         mem-pressure irq-notify tickless-idle monotonic-time rr-fairness \
         sporadic-budget logger-restart preempt-latency mutex-wake \
         mutex-uncontended icount-gate ipc-contention ist-drain-load \
         teardown-span pte-span irq-latency gpio-latency timer-coupling
# icount-gate's spawn fixtures: one source built with no bss pad and with 8
# MiB of it, so the two programs differ in untouched bss alone.
SPAWN_BSS = spawn-bss-0 spawn-bss-8m
PROGS = $(BUILD_BASE)/rt-latency $(PROBES:%=$(BUILD_BASE)/%) \
        $(SPAWN_BSS:%=$(BUILD_BASE)/%)
SRCS = latency.c $(PROBES:%=%.c)
OBJS = $(SRCS:%.c=$(OBJDIR)/%.o) $(SPAWN_BSS:%=$(OBJDIR)/%.o) $(OBJDIR)/inject-serve.o

all: $(PROGS)

$(OBJDIR)/%.o: %.c
	$(rtmux-cc)

$(OBJDIR)/spawn-bss-0.o: CPPFLAGS += -DBSS_PAD_BYTES=0
$(OBJDIR)/spawn-bss-8m.o: CPPFLAGS += -DBSS_PAD_BYTES=8388608
$(SPAWN_BSS:%=$(OBJDIR)/%.o): $(OBJDIR)/%.o: spawn-bss.c
	$(rtmux-cc)

define probe-ld
	@mkdir -p $(@D)
	$(msg) LD $@
	$(Q)$(LD) -nostdlib -o $@ $(CRT0_O) $(filter $(OBJDIR)/%.o,$^) $(LIBC_SO)
endef

$(BUILD_BASE)/rt-latency: $(OBJDIR)/latency.o $(CRT0_O) $(LIBC_SO)
	$(probe-ld)

$(PROBES:%=$(BUILD_BASE)/%): $(BUILD_BASE)/%: $(OBJDIR)/%.o $(CRT0_O) $(LIBC_SO)
	$(probe-ld)

$(SPAWN_BSS:%=$(BUILD_BASE)/%): $(BUILD_BASE)/%: $(OBJDIR)/%.o $(CRT0_O) $(LIBC_SO)
	$(probe-ld)

$(OBJDIR)/inject-serve.o: ../inject-serve.c
	$(rtmux-cc)

$(BUILD_BASE)/irq-latency: $(OBJDIR)/inject-serve.o

clean:
	$(Q)rm -rf $(BUILD_BASE)

.PHONY: all clean

$(eval $(call dep-include,$(OBJS)))
