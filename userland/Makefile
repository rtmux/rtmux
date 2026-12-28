#
# Makefile for userland/ — user-space programs and toolbox applets.
#

.DEFAULT_GOAL := all

include ../mk/def.mk
include ../mk/recurse.mk
include lib/common.mk

ifeq ($(CONFIG_LKL_SERVERS),y)
CPPFLAGS += -DCONFIG_LKL_SERVERS=1
endif

CORE_DIRS = pipe waitfor
DRIVER_DIRS = dev-serial-8250 dev-serial-sifive dev-nvme romfs \
    $(if $(filter aarch64,$(ARCH)),dev-serial-pl011 ramblk)
# The syscall-conformance suite lives in tests/userland (built and installed by
# the top-level Makefile), not here.

SUBDIRS = $(CORE_DIRS) $(DRIVER_DIRS)
$(call RTMUX_RECURSE_DIRS,$(SUBDIRS))

USR_BUILD = $(OUT)/userland
TOOLBOX = $(USR_BUILD)/toolbox

TOOLBOX_SRCS = \
    utils/toolbox.c \
    utils/vi.c \
    utils/vi-save.c \
    utils/sh.c \
    utils/sh-parse.c \
    utils/sh-scan.c \
    utils/getty.c \
    utils/mount.c \
    utils/fstab.c \
    utils/vfslist.c \
    utils/dmesg.c
TOOLBOX_OBJS = $(TOOLBOX_SRCS:%.c=$(OBJDIR)/%.o)

# Each entry is the path under $(USR_BUILD) to a built binary; the install dst
# in $(INITRAMFS_DIR)/bin/ is just the basename, so no src:dst pairs needed.
INSTALL_BIN  = \
    toolbox \
    dev-serial-8250/dev-serial-8250 \
    dev-serial-sifive/dev-serial-sifive \
    dev-nvme/dev-nvme \
    romfs/romfs \
    pipe/pipe \
    waitfor/waitfor \
    $(if $(filter aarch64,$(ARCH)),dev-serial-pl011/dev-serial-pl011 ramblk/ramblk)
# The applets and where each goes come from the one list the toolbox's table is
# built from: name and where (BIN, BIN_COPY, SBIN, NET, INJECT) of every row.
TOOLBOX_APPLETS_DEF = utils/toolbox-applets.def
toolbox-applets = $(shell sed -En \
    's/^APPLET[A-Z_]*."([a-z0-9]+)", *[a-z_0-9]+, *$(1),.*/\1/p' \
    $(TOOLBOX_APPLETS_DEF))
TOOLBOX_BIN_APPLETS = $(call toolbox-applets,BIN)
# The network applets are always compiled into the toolbox binary (BusyBox
# style: one multi-call binary, all applets), so the binary is byte-identical
# regardless of CONFIG_LKL_SERVERS. Toggling the flag only decides whether they
# are exposed as /bin symlinks below — it does not change any compiled object,
# so no config-toggle rebuild stamp is needed and /sbin/getty (a toolbox copy)
# keeps one manifest hash across configs.
# A BIN_COPY or INJECT applet is a separate copy of the toolbox in /bin, because
# its boot-manifest grant (RTMUX_PRIV_CAP_INJECT for inject) is keyed by
# resolved path and a symlink would resolve to /bin/toolbox. INJECT ones are
# installed only on a CONFIG_DEBUG_INJECT kernel.
TOOLBOX_BIN_COPIES = $(call toolbox-applets,BIN_COPY)
ifeq ($(CONFIG_DEBUG_INJECT),y)
TOOLBOX_BIN_COPIES += $(call toolbox-applets,INJECT)
endif

ifeq ($(CONFIG_LKL_SERVERS),y)
TOOLBOX_BIN_APPLETS += $(call toolbox-applets,NET)
endif
TOOLBOX_SBIN_APPLETS = $(call toolbox-applets,SBIN)

all: build

build: $(SUBDIRS) $(TOOLBOX)

toolbox: $(TOOLBOX)

$(OBJDIR)/%.o: %.c
	$(rtmux-cc)

$(TOOLBOX): $(TOOLBOX_OBJS) $(CRT0_O) $(LIBC_SO)
	@mkdir -p $(@D)
	$(msg) LD $@
	$(Q)$(LD) -nostdlib -o $@ $(CRT0_O) $(TOOLBOX_OBJS) $(LIBC_SO)

install: build
	$(Q)mkdir -p $(INITRAMFS_DIR)/bin $(INITRAMFS_DIR)/sbin
	$(Q)ln -snf usr/conf $(INITRAMFS_DIR)/etc
	$(Q)for src in $(INSTALL_BIN); do \
		dst=$(INITRAMFS_DIR)/bin/$${src##*/}; \
		cp $(USR_BUILD)/$$src $$dst || exit 1; \
		$(STRIP) --strip-unneeded $$dst || exit 1; \
	done
	$(Q)for applet in $(TOOLBOX_BIN_APPLETS); do \
		ln -sf toolbox $(INITRAMFS_DIR)/bin/$$applet || exit 1; \
	done
	$(Q)for applet in $(TOOLBOX_BIN_COPIES); do \
		cp $(USR_BUILD)/toolbox $(INITRAMFS_DIR)/bin/$$applet || exit 1; \
		$(STRIP) --strip-unneeded $(INITRAMFS_DIR)/bin/$$applet || exit 1; \
	done
ifeq ($(CONFIG_LKL_SERVERS),y)
	$(Q)cp verify-lkl-net $(INITRAMFS_DIR)/bin/verify-lkl-net
	$(Q)chmod +x $(INITRAMFS_DIR)/bin/verify-lkl-net
endif
	$(Q)for applet in $(TOOLBOX_SBIN_APPLETS); do \
		cp $(USR_BUILD)/toolbox $(INITRAMFS_DIR)/sbin/$$applet || exit 1; \
		$(STRIP) --strip-unneeded $(INITRAMFS_DIR)/sbin/$$applet || exit 1; \
	done
	$(Q)cp $(if $(filter aarch64,$(ARCH)),init-pi3,init) $(INITRAMFS_DIR)/sbin/init
	$(Q)chmod +x $(INITRAMFS_DIR)/sbin/init

clean: $(addprefix clean-,$(SUBDIRS))
	$(Q)rm -f $(TOOLBOX) $(TOOLBOX_OBJS) $(TOOLBOX_OBJS:.o=.d) \
		$(USR_BUILD)/.cfg-lkl-on $(USR_BUILD)/.cfg-lkl-off

.PHONY: all build toolbox install clean

$(eval $(call dep-include,$(TOOLBOX_OBJS)))
