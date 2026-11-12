#
# Makefile for userland/dev-serial-pl011 — PL011 UART serial driver
#

include ../../mk/def.mk
include ../lib/common.mk

PROG = $(BUILD_BASE)/dev-serial-pl011
SRCS = main.c serial.c
vpath serial.c ../dev-serial-common

$(eval $(rtmux-prog))
