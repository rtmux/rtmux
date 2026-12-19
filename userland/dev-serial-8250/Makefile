#
# Makefile for userland/dev-serial-8250 — 16550a UART serial driver
#

include ../../mk/def.mk
include ../lib/common.mk

PROG = $(BUILD_BASE)/dev-serial-8250
SRCS = main.c serial.c
vpath serial.c ../dev-serial-common

$(eval $(rtmux-prog))
