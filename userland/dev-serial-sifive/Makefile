#
# Makefile for userland/dev-serial-sifive — SiFive FU540/FU740 UART driver
#

include ../../mk/def.mk
include ../lib/common.mk

PROG = $(BUILD_BASE)/dev-serial-sifive

all: $(PROG)

$(PROG): $(OBJDIR)/main.o $(CRT0_O) $(LIBC_SO)
	@mkdir -p $(@D)
	$(msg) LD $@
	$(Q)$(LD) -nostdlib -o $@ $(CRT0_O) $(OBJDIR)/main.o $(LIBC_SO)

$(OBJDIR)/main.o: main.c
	@mkdir -p $(@D)
	$(msg) CC $@
	$(Q)$(CC) $(CPPFLAGS) $(CFLAGS) $(DEPFLAGS) -c -o $@ $<

clean:
	$(Q)rm -rf $(BUILD_BASE)

.PHONY: all clean

$(eval $(call dep-include,$(OBJDIR)/main.o))
