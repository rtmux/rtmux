#
# Makefile for userland/dev-serial-sifive — SiFive FU540/FU740 UART driver
#

include ../../mk/def.mk
include ../lib/common.mk

PROG = $(BUILD_BASE)/dev-serial-sifive
SRCS = main.c serial.c
vpath serial.c ../dev-serial-common

$(eval $(rtmux-prog))
