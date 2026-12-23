#
# Realtime validation probes.
#

include ../../../mk/def.mk
include ../../../userland/lib/common.mk

CPPFLAGS += -I../../../servers/pci/include

# Each probe is one source of its name, except irq-latency; rt-latency is built
# from latency.c.
PROBES = timer-jitter pi-inversion-xfail lkl-gate lkl-measure lkl-native-test \
         lkl-multi-test lkl-fsd-read-test lkl-supervisor \
         lkl-stale-handle-test lkl-contain-test lkl-runmask \
         lkl-backpressure-test lkl-netd-poll-test lkl-iommu-probe tracelogger \
         rcu-lookup-measure revoke-stress ipc-roundtrip ipc-priority-donation \
         mem-pressure irq-notify tickless-idle monotonic-time rr-fairness \
         sporadic-budget logger-restart preempt-latency mutex-wake \
         mutex-uncontended icount-gate ipc-contention ist-drain-load \
         teardown-span pte-span irq-latency gpio-latency
PROGS = $(BUILD_BASE)/rt-latency $(PROBES:%=$(BUILD_BASE)/%)
SRCS = latency.c $(PROBES:%=%.c)
OBJS = $(SRCS:%.c=$(OBJDIR)/%.o) $(OBJDIR)/inject-serve.o

all: $(PROGS)

$(OBJDIR)/%.o: %.c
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

$(OBJDIR)/inject-serve.o: ../inject-serve.c
	$(rtmux-cc)

$(BUILD_BASE)/irq-latency: $(OBJDIR)/inject-serve.o

clean:
	$(Q)rm -rf $(BUILD_BASE)

.PHONY: all clean

$(eval $(call dep-include,$(OBJS)))
