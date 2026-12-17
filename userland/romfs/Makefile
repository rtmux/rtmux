#
# Makefile for romfs - Unix filesystem I/O service (RTMux)
#

include ../../mk/def.mk
include ../lib/common.mk

SRCS   = main.c fs.c bio.c
OBJS   = $(SRCS:%.c=$(OBJDIR)/%.o)
TARGET = $(BUILD_BASE)/romfs

all: $(TARGET)

$(OBJDIR)/%.o: %.c
	@mkdir -p $(@D)
	$(msg) CC $@
	$(Q)$(CC) $(CPPFLAGS) $(CFLAGS) $(DEPFLAGS) -c -o $@ $<

$(TARGET): $(OBJS) $(CRT0_O) $(LIBC_SO)
	@mkdir -p $(@D)
	$(msg) LD $@
	$(Q)$(LD) -nostdlib -o $@ $(CRT0_O) $(OBJS) $(LIBC_SO)

clean:
	$(Q)rm -rf $(BUILD_BASE)

.PHONY: all clean

$(eval $(call dep-include,$(OBJS)))
