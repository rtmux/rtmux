#
# Makefile for servers/pci — PCI configuration server (RTMux)
#
# Uses ECAM (Enhanced Configuration Access Mechanism) for PCIe config space.
# Primary target: SiFive Unmatched (FU740, PCIe Gen3 x8).
#
# SPDX-License-Identifier: Apache-2.0
#

include ../../mk/def.mk
include ../../userland/lib/common.mk

CPPFLAGS += -I. -Iinclude

PROG = $(BUILD_BASE)/pci-server
SRCS = args.c hwres-client.c globals.c config.c scan.c enum.c resource.c \
       bridge.c client.c attach.c main.c ecam.c \
       dwmsi.c dw-atu.c

$(eval $(rtmux-prog))
