#
# Shared userland build settings.
#

USERLAND_DIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/..)
RTMUX_TOPDIR   := $(abspath $(USERLAND_DIR)/..)

INCDIR     = $(RTMUX_TOPDIR)/include
ARCHINCDIR = $(RTMUX_TOPDIR)/arch/$(ARCH)/include
LIBCDIR    = $(RTMUX_TOPDIR)/lib/libc
LIBC_INTERNALDIR = $(LIBCDIR)/internal
UL_INCDIR  = $(USERLAND_DIR)/include

CPPFLAGS += -I$(UL_INCDIR) -I$(INCDIR) -I$(ARCHINCDIR) -I$(LIBCDIR) \
            -I$(LIBC_INTERNALDIR) -include $(LIBCDIR)/rtmux-libc-local.h
CFLAGS   += -std=gnu17 -g

# Recipe that compiles one C source into an object with the flags above.
define rtmux-cc
	@mkdir -p $(@D)
	$(msg) CC $@
	$(Q)$(CC) $(CPPFLAGS) $(CFLAGS) $(DEPFLAGS) -c -o $@ $<
endef

# Rules for a Makefile that builds one program linked against crt0 and libc.so.
# Set PROG and SRCS (sources found in the current directory or on vpath), or
# OBJS for objects with their own rules, then end the Makefile with
#     $(eval $(rtmux-prog))
# The rules provide all, the link, the object compile, clean and dep-include.
define rtmux-prog
OBJS ?= $$(SRCS:%.c=$$(OBJDIR)/%.o)

all: $$(PROG)

$$(PROG): $$(OBJS) $$(CRT0_O) $$(LIBC_SO)
	@mkdir -p $$(@D)
	$$(msg) LD $$@
	$$(Q)$$(LD) -nostdlib -o $$@ $$(CRT0_O) $$(OBJS) $$(LIBC_SO)

$$(OBJDIR)/%.o: %.c
	$$(rtmux-cc)

clean:
	$$(Q)rm -rf $$(BUILD_BASE)

.PHONY: all clean

$$(eval $$(call dep-include,$$(OBJS)))
endef
