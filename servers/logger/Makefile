#
# Makefile for servers/logger — system event logger (RTMux)
#
# Provides /dev/slog — circular buffer for system log messages.
# Drivers write slog event records directly to /dev/slog.
#
# SPDX-License-Identifier: Apache-2.0
#

include ../../mk/def.mk
include ../../userland/lib/common.mk

PROG = $(BUILD_BASE)/logger
SRCS = main.c logger.c externs.c \
       io-read.c io-write.c io-notify.c io-unblock.c io-msg.c

$(eval $(rtmux-prog))
