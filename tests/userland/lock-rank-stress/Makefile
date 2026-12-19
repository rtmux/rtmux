#
# SMP lock-order stress probe, the allocator lock across backing requests, and
# timed receives that fault.
#

include ../../../mk/def.mk
include ../../../userland/lib/common.mk

PROG = $(BUILD_BASE)/lock-rank-stress
SRCS = stress.c tickets.c malloc.c notify.c
CPPFLAGS += -I../../../arch/riscv/include

$(eval $(rtmux-prog))
