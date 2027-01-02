#
# Makefile for tools/host/ - utilities that run on the build host.
#
# Compiled with the HOST compiler (cc), not the cross-compiler.
# Pull in mk/build.mk directly (skip toolchain.mk) so we don't inherit
# the cross-compile -nostdinc / -ffreestanding flags.
#

TOPDIR := ../..
include $(TOPDIR)/mk/build.mk

MODDIR := tools/host

# Quiet by default; V=1 enables full command echo.
ifeq ($(V),1)
  Q :=
  msg = @:
else
  Q := @
  msg = @printf '  %-8s %s\n'
endif

HOST_CC      ?= cc
PYTHON       ?= python3
ROMFS_DIR     = ../../userland/romfs
TEST_DIR      = ../../tests/host
HOST_CFLAGS   = -Wall -Wextra -O2
HOST_CPPFLAGS = -I$(ROMFS_DIR) -I../../servers/roottask/include -I../../kernel/include
LDSO_CPPFLAGS = -I../../lib/common -I../../lib/ldso -I../../lib/ldso/riscv \
                -I../../lib/ldso/machine


PATH_NORMALIZE = ../../servers/roottask/path/normalize.c

# One table describes every tool and test built with one compile-and-link
# command. For a NAME in HOST_TOOLS or HOST_TESTS the rule is
#
#   $(HOST_CC) NAME_FLAGS -o $@ NAME_MAIN NAME_SRCS NAME_LIBS
#
# NAME_MAIN defaults to $(TEST_DIR)/test-NAME.c with the -test suffix dropped;
# NAME_DEPS names the other files the program is rebuilt for (sources it
# includes, headers outside HOST_HDRS). host-tests builds HOST_TESTS, then runs
# each in table order as NAME_RUN (default: the program itself). A program
# with its own recipe below leaves NAME_MAIN, NAME_SRCS and NAME_FLAGS unset.
HOST_TOOLS = mkasmoff mkromfs treeromfs

mkasmoff_MAIN = mkasmoff.c
mkasmoff_FLAGS = $(HOST_CFLAGS)

mkromfs_MAIN = mkromfs.c
mkromfs_DEPS = $(ROMFS_DIR)/fs.h
mkromfs_FLAGS = $(HOST_CPPFLAGS) $(HOST_CFLAGS)

treeromfs_MAIN = treeromfs.c
treeromfs_DEPS = $(ROMFS_DIR)/fs.h
treeromfs_FLAGS = $(HOST_CPPFLAGS) $(HOST_CFLAGS)

HOST_TESTS += path-normalize-test
path-normalize-test_SRCS = $(PATH_NORMALIZE)
path-normalize-test_DEPS = ../../servers/roottask/include/path-normalize.h
path-normalize-test_FLAGS = $(HOST_CPPFLAGS) $(HOST_CFLAGS)

# Build the allocator against the host mmap ABI and the directory client
# against RTMux's on-wire ABI. Only the client's allocators are redirected.
HOST_TESTS += iodir-test
iodir-test_DEPS = $(TEST_DIR)/test-iodir.c ../../lib/libc/posix/iodir.c \
                  $(BUILD_BASE)/iodir-alloc.o ../../lib/libc/internal/connect.h

# The bound on a service's I/O count, and the clients built on it: the loader's
# shims and _readx, each compiled against the RTMux headers and stub sends.
HOST_TESTS += io-count-test
io-count-test_DEPS = ../../lib/libc/internal/io-count.h
io-count-test_FLAGS = -I../../lib/libc/internal $(HOST_CFLAGS)

# Only the three shims the test calls are kept: the others need _vopen and the
# close helper, which the test does not provide.
HOST_TESTS += ldso-fd-test
ldso-fd-test_SRCS = ../../lib/ldso/fd.c
ldso-fd-test_DEPS = ../../lib/libc/internal/io-count.h ../../lib/libc/internal/close-fd.h
ldso-fd-test_FLAGS = $(IODIR_FLAGS) $(LDSO_CPPFLAGS) -ffunction-sections \
                     -Wl,--gc-sections

HOST_TESTS += readx-test
readx-test_SRCS = ../../lib/libc/support/readx.c
readx-test_DEPS = ../../lib/libc/internal/io-count.h ../../lib/libc/rtmux-libc-local.h
readx-test_FLAGS = $(IODIR_FLAGS) -include ../../lib/libc/rtmux-libc-local.h

HOST_TESTS += cap-table-test
cap-table-test_SRCS = ../../kernel/cap/table.c
cap-table-test_DEPS = ../../kernel/include/cap-table.h
cap-table-test_FLAGS = $(HOST_CPPFLAGS) $(HOST_CFLAGS) -pthread \
                       -DCAP_TABLE_HOST_TEST

HOST_TESTS += bootstrap-manifest-test
bootstrap-manifest-test_SRCS = ../../servers/roottask/sys/bootstrap-manifest.c
bootstrap-manifest-test_DEPS = ../../servers/roottask/include/bootstrap-manifest.h
bootstrap-manifest-test_FLAGS = $(HOST_CPPFLAGS) $(HOST_CFLAGS) \
                                -DRTMUX_BOOTSTRAP_MANIFEST_TEST -I../../servers/roottask/include

HOST_TESTS += elf-range-test
elf-range-test_DEPS = ../../lib/common/elf-range.h
elf-range-test_FLAGS = $(HOST_CPPFLAGS) -I../../lib/common $(HOST_CFLAGS)

HOST_TESTS += timebase-test
timebase-test_DEPS = ../../kernel/include/core/timebase.h
timebase-test_FLAGS = $(HOST_CPPFLAGS) $(HOST_CFLAGS)

HOST_TESTS += ldso-hash-test
ldso-hash-test_SRCS = ../../lib/ldso/hash.c
ldso-hash-test_DEPS = ../../lib/ldso/hash.h
ldso-hash-test_FLAGS = $(LDSO_CPPFLAGS) $(HOST_CFLAGS)

HOST_TESTS += ldso-page-test
ldso-page-test_DEPS = ../../lib/ldso/page.h ../../lib/common/align.h
ldso-page-test_FLAGS = $(LDSO_CPPFLAGS) $(HOST_CFLAGS)

HOST_TESTS += ldso-parse-test
ldso-parse-test_SRCS = ../../lib/ldso/parse.c
ldso-parse-test_DEPS = ../../lib/ldso/parse.h
ldso-parse-test_FLAGS = $(LDSO_CPPFLAGS) $(HOST_CFLAGS)

HOST_TESTS += ldso-path-test
ldso-path-test_SRCS = ../../lib/ldso/path.c
ldso-path-test_DEPS = ../../lib/ldso/ldso-path.h
ldso-path-test_FLAGS = $(LDSO_CPPFLAGS) $(HOST_CFLAGS)

HOST_TESTS += cpio-parser-test
cpio-parser-test_SRCS = ../../kernel/startup/lib/cpio.c ../../servers/roottask/path/cpio-index.c
cpio-parser-test_DEPS = ../../internal/include/sys/cpio.h ../../servers/roottask/include/cpio-index.h
cpio-parser-test_FLAGS = $(HOST_CFLAGS) -I../../servers/roottask/include -idirafter ../../include -idirafter ../../internal/include

HOST_TESTS += startup-strtoul-test
startup-strtoul-test_DEPS = ../../kernel/startup/lib/strtoul.c
startup-strtoul-test_FLAGS = $(HOST_CFLAGS) -I../../kernel/include

# Built against the tree's <termios.h> (the host's has no VERASE2), like
# serial-reply-test.
HOST_TESTS += tty-ldisc-test
tty-ldisc-test_SRCS = ../../lib/libc/ioserv/tty-ldisc.c
tty-ldisc-test_DEPS = ../../internal/include/sys/ioserv-ldisc.h ../../include/termios.h
tty-ldisc-test_FLAGS = -I../../include -I../../internal/include $(HOST_CFLAGS) \
                       -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0

HOST_TESTS += spawn-search-test
spawn-search-test_DEPS = ../../lib/libc/spawn/posix-spawnp.c ../../internal/include/exec-path.h \
                         ../../lib/libc/internal/exec-path-default.h
spawn-search-test_FLAGS = $(HOST_CFLAGS) -D__hidden= -I../../lib/libc/internal \
                          -idirafter ../../internal/include

# select()/pselect() past one poll wait, with the wait limit lowered to 100 ms
# and a fake poll that lets the time it was asked for pass.
HOST_TESTS += select-deadline-test
select-deadline-test_DEPS = ../../lib/libc/posix/select.c
select-deadline-test_FLAGS = $(HOST_CFLAGS) -Wno-clobbered -pthread -I../../lib/libc/internal

# The first pollfd batch of the libc _IO_NOTIFY handler against a receive
# buffer that still holds an earlier, longer notify; IPC and lookup stubbed.
HOST_TESTS += notify-batch-test
notify-batch-test_DEPS = ../../lib/libc/ioserv/notify-handler.c
notify-batch-test_FLAGS = -I../../include -I../../internal/include -I../../lib/libc/internal \
                          -I../../lib/libc/ioserv $(HOST_CFLAGS) -U_FORTIFY_SOURCE \
                          -D_FORTIFY_SOURCE=0

# The range check kext_pa_pq_op and kext_pa_free_info apply to a quantum
# pointer from roottask.
HOST_TESTS += pa-pq-range-test
pa-pq-range-test_DEPS = ../../kernel/include/private/pa-pq-op.h
pa-pq-range-test_FLAGS = -I../../kernel/include $(HOST_CFLAGS)

HOST_TESTS += ticket-lock-test
ticket-lock-test_MAIN = ../../tests/userland/lock-rank-stress/tickets.c
ticket-lock-test_DEPS = ../../arch/riscv/include/ticket-lock.h \
                        ../../internal/include/sys/spinlock.h
ticket-lock-test_FLAGS = $(HOST_CFLAGS) -DTICKET_HOST_TEST -idirafter ../../internal/include \
                         -I../../arch/riscv/include -pthread

HOST_TESTS += spawn-fd-policy-test
spawn-fd-policy-test_DEPS = ../../servers/roottask/include/spawn-fd-policy.h
spawn-fd-policy-test_FLAGS = $(HOST_CPPFLAGS) -I../../internal/include -I../../include \
                             $(HOST_CFLAGS)

HOST_TESTS += loader-end-test
loader-end-test_DEPS = ../../servers/roottask/include/loader-end.h
loader-end-test_FLAGS = -I../../servers/roottask/include $(HOST_CFLAGS)

HOST_TESTS += pgrp-table-test
pgrp-table-test_SRCS = ../../servers/roottask/proc/pgrp-table.c
pgrp-table-test_DEPS = ../../servers/roottask/include/pgrp-table.h
pgrp-table-test_FLAGS = $(HOST_CPPFLAGS) -I../../servers/roottask/include $(HOST_CFLAGS)

HOST_TESTS += process-slot-test
process-slot-test_DEPS = ../../servers/roottask/sys/root-process.c \
                         ../../servers/roottask/include/root-table.h \
                         ../../servers/roottask/include/root-mutex.h
process-slot-test_FLAGS = -I../../servers/roottask/include $(HOST_CFLAGS) -pthread

# romfs's path lookup, with the block cache stood in for.
HOST_TESTS += romfs-lookup-test
romfs-lookup-test_SRCS = $(ROMFS_DIR)/fs.c
romfs-lookup-test_DEPS = $(ROMFS_DIR)/fs.h $(ROMFS_DIR)/bio.h
romfs-lookup-test_FLAGS = $(HOST_CPPFLAGS) $(HOST_CFLAGS)

# roottask's /sys OCB pool, from several threads at once.
HOST_TESTS += sysfs-ocb-test
sysfs-ocb-test_SRCS = ../../servers/roottask/path/sysfs-ocb.c
sysfs-ocb-test_DEPS = ../../servers/roottask/include/root-mutex.h \
                      ../../servers/roottask/path/sysfs-ocb.h
sysfs-ocb-test_FLAGS = -I../../servers/roottask/path -I../../servers/roottask/include \
                       -idirafter ../../internal/include \
                       -DCONFIG_SERVER_POOL_CANARY $(HOST_CFLAGS) -pthread

# roottask's mapped-file cleaner protocol, through every failure of its calls.
HOST_TESTS += vm-fd-cleaner-test
vm-fd-cleaner-test_SRCS = ../../servers/roottask/mem/vm-fd-cleaner.c
vm-fd-cleaner-test_DEPS = ../../servers/roottask/mem/vm-fd-cleaner.h
vm-fd-cleaner-test_FLAGS = -I../../servers/roottask/mem $(HOST_CFLAGS)

# roottask's mapped-file open holds, including failing openers, on threads.
HOST_TESTS += vm-fd-hold-test
vm-fd-hold-test_SRCS = ../../servers/roottask/mem/vm-fd-hold.c
vm-fd-hold-test_DEPS = ../../servers/roottask/mem/vm-fd-hold.h
vm-fd-hold-test_FLAGS = -I../../servers/roottask/mem $(HOST_CFLAGS) -pthread

HOST_TESTS += fdmem-index-test
fdmem-index-test_DEPS = ../../servers/roottask/include/fdmem-index.h \
                        ../../servers/roottask/include/fdmem-key.h \
                        ../../servers/roottask/include/vector-limit.h
fdmem-index-test_FLAGS = -I../../servers/roottask/include $(HOST_CFLAGS)

# The shared serial service is compiled against the tree's own headers with the
# IPC calls stubbed (the host libc has no ssp/string.h, so fortify is off).
SERIAL_DIR = ../../userland/dev-serial-common
HOST_TESTS += serial-reply-test
serial-reply-test_SRCS = ../../lib/libc/ioserv/notify-list.c ../../lib/libc/ioserv/tty-ldisc.c
serial-reply-test_DEPS = $(SERIAL_DIR)/serial.c ../../internal/include/sys/ioserv-tty.h \
                         ../../internal/include/sys/ioserv-ldisc.h ../../include/termios.h
serial-reply-test_FLAGS = -I$(SERIAL_DIR) -I../../include -I../../internal/include \
                          $(HOST_CFLAGS) -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0

# The serial service's raw RX ring. The TSan build is a skip script where the
# host compiler has no ThreadSanitizer; its run also needs the control built
# over a copy of the header with every acquire and release made relaxed to get
# a race report (run-serial-rx-ring-tsan.sh).
HOST_TESTS += serial-rx-ring-test serial-rx-ring-tsan-test
serial-rx-ring-test_DEPS = $(SERIAL_DIR)/rx-ring.h
serial-rx-ring-test_FLAGS = -I$(SERIAL_DIR) $(HOST_CFLAGS) -pthread
serial-rx-ring-tsan-test_RUN = sh $(TEST_DIR)/run-serial-rx-ring-tsan.sh \
                               $(BUILD_BASE)/serial-rx-ring-tsan-test \
                               $(BUILD_BASE)/serial-rx-ring-relaxed-test

# libc confstr() against a stubbed roottask whose reply holds a few bytes, so a
# value needs many continuation requests.
HOST_TESTS += confstr-test
confstr-test_SRCS = ../../lib/libc/posix/confstr.c ../../lib/libc/support/_conf-get.c
confstr-test_DEPS = ../../internal/include/sys/sysmsg.h
confstr-test_FLAGS = -I../../include -I../../internal/include $(HOST_CFLAGS) \
                     -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -Wno-stringop-truncation

# The goldfish RTC conversion and the boot time it feeds, for a date past 2106.
HOST_TESTS += rtc-boot-time-test
rtc-boot-time-test_DEPS = ../../kernel/include/startup-api.h \
                          ../../internal/include/sys/syspage.h
rtc-boot-time-test_FLAGS = -I../../kernel/include -I../../arch/riscv/include -I../../include \
                           -I../../internal/include \
                           $(HOST_CFLAGS) -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0

IOSERV_DIR = ../../lib/libc/ioserv
HOST_TESTS += open-bind-test
open-bind-test_SRCS = $(IOSERV_DIR)/open-bind.c
open-bind-test_DEPS = $(IOSERV_DIR)/api.h $(IOSERV_DIR)/internal.h
open-bind-test_FLAGS = -I$(IOSERV_DIR) -I../../lib/libc/internal -I../../include \
                       -I../../internal/include $(HOST_CFLAGS) -Dcalloc=fail_binding_alloc

HOST_TESTS += io-perm-test
io-perm-test_SRCS = $(IOSERV_DIR)/io-perm.c
io-perm-test_FLAGS = -I../../include -I../../internal/include \
                     -I../../arch/riscv/include $(HOST_CFLAGS)

HOST_TESTS += vi-save-test
vi-save-test_DEPS = ../../userland/utils/vi-save.c ../../userland/utils/vi-save.h
vi-save-test_FLAGS = $(HOST_CFLAGS)

HOST_TESTS += login-check-test
login-check-test_DEPS = ../../userland/utils/login-check.c ../../userland/utils/login-check.h
login-check-test_FLAGS = $(HOST_CFLAGS)

# Outcome accounting (pass/fail/gap/skip) shared with the guest suite.
HOST_TESTS += outcomes-test
outcomes-test_FLAGS = -I../../tests/userland $(HOST_CFLAGS)
outcomes-test_RUN = $(BUILD_BASE)/outcomes-test >/dev/null

# Sv39 leaf walk and superpage address arithmetic, from the kernel's header
# (lookup); the loop behind cpu_pte_manipulate: error mapping and the progress it
# leaves (manip); the freed-table check every walker makes under
# CONFIG_DEBUG_POISON_FREE (poison).
SV39_DEPS = ../../internal/include/pte-op.h ../../arch/riscv/include/sv39-lookup.h \
            ../../arch/riscv/include/cpu-paging.h
SV39_FLAGS = -I../../arch/riscv/include -iquote ../../internal/include $(HOST_CFLAGS)
HOST_TESTS += sv39-lookup-test sv39-manip-test sv39-poison-test
sv39-lookup-test_DEPS = $(SV39_DEPS)
sv39-lookup-test_FLAGS = $(SV39_FLAGS)
sv39-manip-test_DEPS = $(SV39_DEPS)
sv39-manip-test_FLAGS = $(SV39_FLAGS) -pthread
sv39-poison-test_DEPS = $(SV39_DEPS)
sv39-poison-test_FLAGS = $(SV39_FLAGS)

# New bytes merged into a page that is being stored to (kext_kpage_merge).
HOST_TESTS += page-merge-test
page-merge-test_DEPS = ../../kernel/include/page-merge.h
page-merge-test_FLAGS = $(HOST_CPPFLAGS) $(HOST_CFLAGS) -pthread

# The page clear of kext_kpage_zero, at every alignment and length.
HOST_TESTS += page-zero-test
page-zero-test_DEPS = ../../kernel/include/page-zero.h
page-zero-test_FLAGS = $(HOST_CPPFLAGS) $(HOST_CFLAGS)

# libc strftime against the host headers, renamed so the host copy is never
# called. When the host compiler supports AddressSanitizer a second build runs
# with it, so a byte touched outside the arguments fails host-tests.
STRFTIME_SRCS = ../../lib/libc/posix/strftime.c ../../lib/libc/posix/time-conv.c
STRFTIME_FLAGS = -I../../lib/libc/internal -I../../tests/userland -Dstrftime=rtmux_strftime
STRFTIME_DEPS = $(TEST_DIR)/test-strftime.c $(STRFTIME_SRCS) \
                ../../lib/libc/internal/time-conv.h ../../tests/userland/strftime-cases.h
HOST_TESTS += strftime-test strftime-asan-test
strftime-test_SRCS = $(STRFTIME_SRCS)
strftime-test_DEPS = $(STRFTIME_DEPS)
strftime-test_FLAGS = $(STRFTIME_FLAGS) $(HOST_CFLAGS)

# The toolbox shell's quote and substitution scanner, against a table of quoting
# cases whose fields were made by a reference shell (gen-sh-quote-cases.py).
SH_DIR = ../../userland/utils
HOST_TESTS += sh-scan-test
sh-scan-test_SRCS = $(SH_DIR)/sh-scan.c
sh-scan-test_DEPS = $(SH_DIR)/sh-scan.h $(TEST_DIR)/sh-quote-cases.h
sh-scan-test_FLAGS = -I$(SH_DIR) -I$(TEST_DIR) $(HOST_CFLAGS)

# The shell itself as a host program, built with the hook that lets a test send
# it a signal at the one moment a read could lose it (tests/host/sh-host-shim.c).
# Subshells run this same binary. The format-truncation warning is about the
# line editor's path buffers, which the target compiler does not report.
HOST_TESTS += sh-host
sh-host_MAIN = $(TEST_DIR)/sh-host-shim.c
sh-host_SRCS = $(SH_DIR)/sh.c $(SH_DIR)/sh-scan.c $(SH_DIR)/sh-parse.c
sh-host_DEPS = $(SH_DIR)/sh-scan.h $(SH_DIR)/sh-parse.h ../../userland/include/toolbox.h
sh-host_FLAGS = -std=gnu11 -D_GNU_SOURCE -DEOK=0 \
                -DSH_TEST_AWAIT_WINDOW=sh_test_await_window \
                '-DSH_SELF_PATH="$(abspath $@)"' -I../../userland/include -I$(SH_DIR) \
                $(HOST_CFLAGS) -Wno-format-truncation
sh-host_RUN = $(PYTHON) $(TEST_DIR)/test-sh-host.py $(abspath $(BUILD_BASE)/sh-host) \
              $(abspath ../../tests/userland/sh-posix/gaps.sh)

# libc localtime, mktime and the TZif reader against the host libc as reference
# (Europe/Berlin over 10^5 times, plus fixture zone files). The time functions
# are renamed, in one translation unit each, so the host copies are never
# called; with AddressSanitizer a second build also traps stray accesses.
HOST_TESTS += tz-test tz-asan-test
tz-test_RUN = RTMUX_TZDIR=$(abspath $(TZ_ZONES))/ $(BUILD_BASE)/tz-test
tz-asan-test_RUN = RTMUX_TZDIR=$(abspath $(TZ_ZONES))/ $(BUILD_BASE)/tz-asan-test

# The allocator's counters, with the real malloc-core.c linked in. The same source
# without the counters (MALLOC_NO_STATS) is the baseline of host-bench-malloc.
MALLOC_FLAGS = -I../../lib/common -I../../lib/libc/alloc -idirafter ../../include \
               -D__hidden= -DMALLOC_HOST_TEST -pthread
HOST_TESTS += malloc-stats-test
malloc-stats-test_SRCS = ../../lib/libc/alloc/malloc-core.c
malloc-stats-test_DEPS = ../../lib/libc/alloc/malloc-core.h ../../include/sys/mallocstats.h
malloc-stats-test_FLAGS = $(MALLOC_FLAGS) $(HOST_CFLAGS)

malloc-nostats-bench_MAIN = $(TEST_DIR)/test-malloc-stats.c
malloc-nostats-bench_SRCS = $(malloc-stats-test_SRCS)
malloc-nostats-bench_DEPS = $(malloc-stats-test_DEPS)
malloc-nostats-bench_FLAGS = $(MALLOC_FLAGS) -DMALLOC_NO_STATS $(HOST_CFLAGS)

# Roottask's malloc arena (servers/roottask/sys/heap.c) under the real allocator.
HOST_TESTS += heap-arena-test
heap-arena-test_SRCS = ../../lib/libc/alloc/malloc-core.c ../../servers/roottask/sys/heap.c
heap-arena-test_DEPS = ../../servers/roottask/include/heap-stats.h \
                       ../../servers/roottask/include/root-mutex.h
heap-arena-test_FLAGS = $(MALLOC_FLAGS) -I../../servers/roottask/include \
                        -DCONFIG_ROOTTASK_HEAP_SIZE=4194304 $(HOST_CFLAGS) \
                        -Wl,--wrap=pthread_mutex_lock

# Kernel objects and helpers, built as C11 against their own sources.
HOST_TESTS += kernel-alloc-test
kernel-alloc-test_DEPS = ../../kernel/object/alloc.c
kernel-alloc-test_FLAGS = $(HOST_CFLAGS) -std=c11

HOST_TESTS += kernel-vector-test
kernel-vector-test_DEPS = ../../kernel/object/vector.c
kernel-vector-test_FLAGS = $(HOST_CFLAGS) -std=c11

# The kernel's memmove and memcpy, built without builtins as the kernel is.
HOST_TESTS += kernel-copy-test
kernel-copy-test_DEPS = ../../kernel/startup/lib/mem.c
kernel-copy-test_FLAGS = $(HOST_CFLAGS) -std=c11 -fno-builtin -U_FORTIFY_SOURCE \
                         -D_FORTIFY_SOURCE=0

HOST_TESTS += request-current-test
request-current-test_DEPS = ../../kernel/ipc/request-current.h ../../internal/include/sys/calls.h
request-current-test_FLAGS = $(HOST_CFLAGS) -std=c11 -idirafter ../../internal/include

HOST_TESTS += channel-gate-test
channel-gate-test_DEPS = ../../kernel/ipc/channel-gate.c ../../kernel/include/channel-gate.h
channel-gate-test_FLAGS = $(HOST_CFLAGS) -std=c11 -I../../kernel/include

HOST_TESTS += interrupt-owner-test
interrupt-owner-test_DEPS = ../../kernel/irq/owner.c
interrupt-owner-test_FLAGS = $(HOST_CFLAGS) -std=c11
interrupt-owner-test_LIBS = -pthread

HOST_TESTS += tod-deadline-test
tod-deadline-test_DEPS = ../../kernel/time/tod-deadline.h
tod-deadline-test_FLAGS = $(HOST_CFLAGS) -std=c11

HOST_TESTS += load-stats-test
load-stats-test_DEPS = ../../kernel/ext/load-stats.c
load-stats-test_FLAGS = $(HOST_CFLAGS) -std=c11
load-stats-test_LIBS = -pthread

# romfs's block reads from a driver that returns less than it was asked for. The
# test defines pread itself, which a fortified call would go past.
HOST_TESTS += romfs-bio-test
romfs-bio-test_SRCS = $(ROMFS_DIR)/bio.c
romfs-bio-test_DEPS = $(ROMFS_DIR)/bio.h $(ROMFS_DIR)/fs.h
romfs-bio-test_FLAGS = $(HOST_CPPFLAGS) $(HOST_CFLAGS) -U_FORTIFY_SOURCE

# dev-nvme's queue code against a software controller, which runs when the
# driver sleeps.
NVME_DIR = ../../userland/dev-nvme
HOST_TESTS += nvme-flush-test
nvme-flush-test_SRCS = $(TEST_DIR)/nvme-model.c $(NVME_DIR)/nvme-ctrl.c \
                       $(NVME_DIR)/nvme-admin.c $(NVME_DIR)/nvme-io.c
nvme-flush-test_DEPS = $(TEST_DIR)/nvme-model.h $(NVME_DIR)/nvme.h \
                       $(wildcard $(TEST_DIR)/nvme-shim/*.h $(TEST_DIR)/nvme-shim/*/*.h)
nvme-flush-test_FLAGS = $(HOST_CFLAGS) -D_GNU_SOURCE -Dnanosleep=nvme_model_nanosleep \
                        -I$(TEST_DIR)/nvme-shim -I$(NVME_DIR) -idirafter ../../arch/riscv/include
nvme-flush-test_LIBS = -lpthread

HOST_TESTS += lkl-blk-flush-test
lkl-blk-flush-test_DEPS = ../../servers/lkl/blk-flush.h
lkl-blk-flush-test_FLAGS = $(HOST_CFLAGS) -D_GNU_SOURCE -I../../servers/lkl

# The PCI server's command line, with the libc getopt_long it runs on the guest.
HOST_TESTS += pci-args-test
pci-args-test_SRCS = ../../servers/pci/args.c ../../lib/libc/stdlib/getopt.c
pci-args-test_DEPS = ../../servers/pci/args.h
pci-args-test_FLAGS = -I../../servers/pci -idirafter ../../internal/include \
                      -idirafter ../../lib/libc/internal -D_GNU_SOURCE -DLIBC_HOST_TEST \
                      -pthread $(HOST_CFLAGS)

# The guest libc suites with no system dependency, linked against the RTMux
# sources, whose definitions take precedence over the host libc's. _GNU_SOURCE
# makes the host <stdlib.h> declare qsort_r, which glibc gives the POSIX.1-2024
# signature. libc-host-shim.h routes their allocations through a counting
# allocator; the host headers mark the getenv family nonnull, which the RTMux
# NULL checks would otherwise warn about. Environment strings and vectors are
# never freed by design, so the sanitizer run suppresses leaks from getenv.c
# alone (libc-algorithms.lsan).
LIBC_ALGO_SRCS = ../../tests/userland/report.c ../../tests/userland/qsort-test.c \
                 ../../lib/libc/stdlib/qsort.c ../../tests/userland/getopt-test.c \
                 ../../lib/libc/stdlib/getopt.c ../../tests/userland/env-test.c \
                 ../../lib/libc/stdlib/getenv.c
LIBC_ALGO_FLAGS = -I../../tests/userland -I$(TEST_DIR) -idirafter ../../internal/include \
                  -idirafter ../../lib/libc/internal -D_GNU_SOURCE -DLIBC_HOST_TEST \
                  -include $(TEST_DIR)/libc-host-shim.h -pthread -Wno-nonnull-compare
HOST_TESTS += libc-algorithms-test
libc-algorithms-test_SRCS = $(LIBC_ALGO_SRCS)
libc-algorithms-test_DEPS = ../../tests/userland/test.h $(TEST_DIR)/libc-host-shim.h \
                            ../../lib/libc/internal/env-lock.h \
                            ../../lib/libc/internal/pi-lock.h
libc-algorithms-test_FLAGS = $(LIBC_ALGO_FLAGS) $(HOST_CFLAGS)
libc-algorithms-test_RUN = out=$$($(BUILD_BASE)/libc-algorithms-test) || \
                           { printf '%s\n' "$$out"; exit 1; }

# Built for host-tests only: sh-host is the test-sh-host.py subject, and the
# ASan builds become a skip script without sanitizer support.
HOST_TEST_ONLY = sh-host strftime-asan-test tz-asan-test serial-rx-ring-tsan-test \
                 serial-rx-ring-relaxed-test
PROGS = $(addprefix $(BUILD_BASE)/,$(HOST_TOOLS) $(filter-out $(HOST_TEST_ONLY),$(HOST_TESTS)))

# Each tool compiles and links its sources in one command, so -MMD cannot give a
# per-tool dependency file (with several sources it writes one named after each
# source, into the source directory). These tools are cheap to build, so every
# one depends on every header in the trees they include from: a header edit
# rebuilds them, and no header can be forgotten from a hand-written list.
HOST_HDRS = $(wildcard $(TOPDIR)/include/*.h $(TOPDIR)/include/*/*.h \
                       $(TOPDIR)/internal/include/*.h $(TOPDIR)/internal/include/*/*.h \
                       $(TOPDIR)/kernel/include/*.h $(TOPDIR)/kernel/include/*/*.h \
                       $(TOPDIR)/servers/roottask/include/*.h \
                       $(TOPDIR)/lib/common/*.h $(TOPDIR)/lib/ldso/*.h \
                       $(TOPDIR)/lib/ldso/*/*.h $(TOPDIR)/userland/romfs/*.h \
                       $(TOPDIR)/userland/dev-serial-common/*.h \
                       $(TOPDIR)/tests/userland/outcome.h)

all: $(PROGS)

host-main = $(or $($(1)_MAIN),$(TEST_DIR)/test-$(1:-test=).c)

# $(1): a table entry with NAME_FLAGS set.
define host-program
$$(BUILD_BASE)/$(1): $$(call host-main,$(1)) $$($(1)_SRCS) $$($(1)_DEPS)
	@mkdir -p $$(@D)
	$$(msg) HOSTCC $$(notdir $$@)
	$$(Q)$$(HOST_CC) $$($(1)_FLAGS) -o $$@ $$(call host-main,$(1)) $$($(1)_SRCS) $$($(1)_LIBS)
endef
$(foreach p,$(HOST_TOOLS) $(HOST_TESTS) malloc-nostats-bench,\
    $(if $($(p)_FLAGS),$(eval $(call host-program,$(p)))))

$(BUILD_BASE)/iodir-alloc.o: ../../lib/libc/alloc/malloc-core.c ../../lib/libc/alloc/malloc-core.h
	@mkdir -p $(@D)
	$(Q)$(HOST_CC) $(MALLOC_FLAGS) $(HOST_CFLAGS) -c $< -o $@

IODIR_FLAGS = -I../../lib/libc/internal -I../../lib/libc/alloc -I../../include \
              -I../../internal/include -I../../lib/common $(HOST_CFLAGS) -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0
$(BUILD_BASE)/iodir-test: $(iodir-test_DEPS)
	@mkdir -p $(@D)
	$(msg) HOSTCC $(notdir $@)
	$(Q)$(HOST_CC) $(IODIR_FLAGS) -include ../../lib/libc/rtmux-libc-local.h \
	    -Dmalloc=__crt_malloc -Dcalloc=__crt_calloc -Dfree=__crt_free \
	    -Dstrdup=dir_test_strdup -c ../../lib/libc/posix/iodir.c -o $@.o
	$(Q)$(HOST_CC) $(IODIR_FLAGS) -o $@ $< $@.o $(BUILD_BASE)/iodir-alloc.o -pthread

$(BUILD_BASE)/strftime-asan-test: $(STRFTIME_DEPS)
	@mkdir -p $(@D)
	$(msg) HOSTCC $(notdir $@)
	$(Q)if echo 'int main(void){return 0;}' | \
	    $(HOST_CC) $(SAN_FLAGS) -x c - -o $@.probe 2>/dev/null; then ok=1; else ok=0; fi; \
	rm -f $@.probe; \
	if [ $$ok = 1 ]; then \
	    $(HOST_CC) $(STRFTIME_FLAGS) $(HOST_CFLAGS) $(SAN_FLAGS) -o $@ \
	        $(TEST_DIR)/test-strftime.c $(STRFTIME_SRCS); \
	else \
	    printf '#!/bin/sh\necho "strftime-test: SKIP ASan (unsupported)"\n' > $@; \
	    chmod +x $@; \
	fi

TSAN_FLAGS = -g -O1 -fsanitize=thread -pthread
RX_RING_RELAXED = $(BUILD_BASE)/rx-ring-relaxed
# The compiler command of the TSan builds and their probe. The stamp records it
# with the compiler it resolves to and that compiler's version, and changes only
# when one of them does, so a switch of compiler or flags rebuilds both builds,
# skip scripts included, and nothing else.
RX_RING_TSAN_CC = $(HOST_CC) $(HOST_CFLAGS) $(TSAN_FLAGS)
RX_RING_TSAN_STAMP = $(BUILD_BASE)/rx-ring-tsan.cc
$(RX_RING_TSAN_STAMP): rx-ring-tsan-cc
	@mkdir -p $(@D)
	$(Q){ printf '%s\n' '$(subst ','\'',$(RX_RING_TSAN_CC))'; \
	  cc=$$(command -v $(firstword $(HOST_CC))) && readlink -f "$$cc"; \
	  $(HOST_CC) --version 2>&1 | head -1; } > $@.tmp; \
	if cmp -s $@.tmp $@; then rm -f $@.tmp; else mv $@.tmp $@; fi
.PHONY: rx-ring-tsan-cc
# $(1): include directory holding the rx-ring.h to build against, searched
# first. The probe uses the build's own flags, so the ABI it accepts is the one
# built. The
# skip script removes itself when run, so the next build probes again.
define build-rx-ring-tsan
	@mkdir -p $(@D)
	$(msg) HOSTCC $(notdir $@)
	$(Q)if echo 'int main(void){return 0;}' | \
	    $(RX_RING_TSAN_CC) -x c - -o $@.probe 2>/dev/null; then ok=1; else ok=0; fi; \
	rm -f $@.probe; \
	if [ $$ok = 1 ]; then \
	    $(HOST_CC) -I$(1) $(HOST_CFLAGS) $(TSAN_FLAGS) -o $@ $(TEST_DIR)/test-serial-rx-ring.c; \
	else \
	    printf '#!/bin/sh\necho "$(notdir $@): ThreadSanitizer unsupported"\nrm -f "$$0"\nexit 77\n' > $@; \
	    chmod +x $@; \
	fi
endef
# Its run also needs the control, so building it builds the control.
$(BUILD_BASE)/serial-rx-ring-tsan-test: $(TEST_DIR)/test-serial-rx-ring.c $(SERIAL_DIR)/rx-ring.h \
                                        $(RX_RING_TSAN_STAMP) \
                                        | $(BUILD_BASE)/serial-rx-ring-relaxed-test
	$(call build-rx-ring-tsan,$(SERIAL_DIR))

# The control: no ordering left on either index, so the slot accesses race.
$(RX_RING_RELAXED)/rx-ring.h: $(SERIAL_DIR)/rx-ring.h
	@mkdir -p $(@D)
	$(Q)sed -e 's/__ATOMIC_ACQUIRE/__ATOMIC_RELAXED/g' \
	    -e 's/__ATOMIC_RELEASE/__ATOMIC_RELAXED/g' $< > $@.tmp
	$(Q)if ! grep -q __ATOMIC_RELAXED $@.tmp || \
	    grep -qE '__ATOMIC_(ACQUIRE|RELEASE|ACQ_REL|SEQ_CST|CONSUME)' $@.tmp; then \
	    echo "$@: the header's orderings could not all be made relaxed" >&2; \
	    rm -f $@.tmp; exit 1; fi
	$(Q)mv $@.tmp $@
$(BUILD_BASE)/serial-rx-ring-relaxed-test: $(TEST_DIR)/test-serial-rx-ring.c $(RX_RING_RELAXED)/rx-ring.h \
                                           $(RX_RING_TSAN_STAMP)
	$(call build-rx-ring-tsan,$(RX_RING_RELAXED))

TZ_DIR_SRC = ../../lib/libc/posix
TZ_RENAME = -Dgmtime_r=rtmux_gmtime_r -Dgmtime=rtmux_gmtime \
            -Dlocaltime_r=rtmux_localtime_r -Dlocaltime=rtmux_localtime \
            -Dmktime=rtmux_mktime -Dtimegm=rtmux_timegm -Dtzset=rtmux_tzset \
            -Dtzname=rtmux_tzname -Dtimezone=rtmux_timezone \
            -Ddaylight=rtmux_daylight -Ddifftime=rtmux_difftime \
            -Dasctime_r=rtmux_asctime_r -Dasctime=rtmux_asctime \
            -Dctime_r=rtmux_ctime_r -Dctime=rtmux_ctime
TZ_CFLAGS = -I../../lib/libc/internal -D__hidden= -DLIBC_HOST_TEST
TZ_DEPS = $(TEST_DIR)/test-tz.c $(TZ_DIR_SRC)/localtime.c $(TZ_DIR_SRC)/tzfile.c \
          $(TZ_DIR_SRC)/time-conv.c ../../lib/libc/internal/tzfile.h \
          ../../lib/libc/internal/time-conv.h ../../lib/libc/internal/pi-lock.h
# $(1): sanitizer flags, $(2): output.
define build-tz-test
	$(Q)$(HOST_CC) $(TZ_CFLAGS) $(TZ_RENAME) $(HOST_CFLAGS) $(1) -c \
	    $(TZ_DIR_SRC)/localtime.c -o $(2).localtime.o
	$(Q)$(HOST_CC) $(TZ_CFLAGS) $(HOST_CFLAGS) $(1) -c \
	    $(TZ_DIR_SRC)/tzfile.c -o $(2).tzfile.o
	$(Q)$(HOST_CC) $(TZ_CFLAGS) $(HOST_CFLAGS) $(1) -c \
	    $(TZ_DIR_SRC)/time-conv.c -o $(2).time-conv.o
	$(Q)$(HOST_CC) $(HOST_CFLAGS) $(1) -o $(2) $(TEST_DIR)/test-tz.c \
	    $(2).localtime.o $(2).tzfile.o $(2).time-conv.o
	$(Q)rm -f $(2).localtime.o $(2).tzfile.o $(2).time-conv.o
endef
# The zone files the image ships, compiled once for the tests to read.
TZ_ZONES = $(BUILD_BASE)/zoneinfo
$(TZ_ZONES)/.stamp: ../../scripts/gen-zoneinfo.sh ../../scripts/zoneinfo-2025b.zi
	@mkdir -p $(@D)
	$(msg) ZONEINFO $(notdir $(TZ_ZONES))
	$(Q)../../scripts/gen-zoneinfo.sh $(TZ_ZONES) && touch $@

$(BUILD_BASE)/tz-test: $(TZ_DEPS)
	@mkdir -p $(@D)
	$(msg) HOSTCC $(notdir $@)
	$(call build-tz-test,,$@)

# Without sanitizer support the "binary" is a script that reports the skip.
$(BUILD_BASE)/tz-asan-test: $(TZ_DEPS)
	@mkdir -p $(@D)
	$(msg) HOSTCC $(notdir $@)
	$(Q)if echo 'int main(void){return 0;}' | \
	    $(HOST_CC) $(SAN_FLAGS) -x c - -o $@.probe 2>/dev/null; then \
	    rm -f $@.probe; $(MAKE) --no-print-directory tz-asan-real; \
	else \
	    rm -f $@.probe; \
	    printf '#!/bin/sh\necho "tz-test: SKIP ASan (unsupported)"\n' > $@; \
	    chmod +x $@; \
	fi

.PHONY: tz-asan-real
tz-asan-real:
	$(call build-tz-test,$(SAN_FLAGS),$(BUILD_BASE)/tz-asan-test)

# Alternating runs of the two builds, each the best of 7 passes of 2e6 malloc/free
# pairs, and a verdict against the noise of the samples (scripts/bench-malloc.sh).
host-bench-malloc: $(BUILD_BASE)/malloc-stats-test $(BUILD_BASE)/malloc-nostats-bench
	@../../scripts/bench-malloc.sh $(BUILD_BASE)/malloc-stats-test \
	    $(BUILD_BASE)/malloc-nostats-bench
.PHONY: host-bench-malloc

cap-table-test: $(BUILD_BASE)/cap-table-test
	$(Q)$<

define newline


endef

# Every table test in order, then the checks that are scripts.
host-tests: $(addprefix $(BUILD_BASE)/,$(HOST_TESTS)) $(TZ_ZONES)/.stamp
	$(foreach t,$(HOST_TESTS),$(Q)$(or $($(t)_RUN),$(BUILD_BASE)/$(t))$(newline))
	$(Q)HOST_CC="$(HOST_CC)" sh $(TEST_DIR)/check-serial-rx-ring-size.sh
	$(Q)HOST_CC="$(HOST_CC)" PYTHON="$(PYTHON)" $(TEST_DIR)/check-fdmem-setname.sh
	$(Q)HOST_CC="$(HOST_CC)" $(PYTHON) $(TEST_DIR)/check-fdmem-segments.py
	$(Q)HOST_CC="$(HOST_CC)" $(PYTHON) $(TEST_DIR)/check-leak-settle.py
	$(Q)PYTHON="$(PYTHON)" sh $(TEST_DIR)/check-fdmem-index-mutation.sh $(HOST_CC)
	$(Q)if command -v dash >/dev/null; then \
	    $(PYTHON) $(TEST_DIR)/gen-sh-quote-cases.py --check; fi
	$(Q)if command -v dash >/dev/null; then \
	    SH=dash dash ../../tests/userland/sh-posix/gaps.sh >/dev/null; fi
	$(Q)$(PYTHON) $(TEST_DIR)/test-capability-namespace-doc.py
	$(Q)$(PYTHON) $(TEST_DIR)/test-management-ipc-lock.py
	$(Q)HOST_CC="$(HOST_CC)" $(PYTHON) -I $(TEST_DIR)/test-lkl-iommu-contract.py
	$(Q)! find ../../kernel/include -path '*+*' | grep .

# Standalone cross-assembly check of the LKL virtio fence helpers (fence w,o /
# fence o,o). Deliberately not part of host-tests, which must run without a
# RISC-V compiler. RISCV_CC has no default and the target fails if it is unset or
# the compiler fails, e.g.:
#   make host-lkl-fence-asm RISCV_CC='riscv-none-elf-gcc -march=rv64g -mabi=lp64d'
host-lkl-fence-asm:
	$(Q)RISCV_CC="$(RISCV_CC)" $(PYTHON) -I $(TEST_DIR)/test-lkl-iommu-contract.py --riscv-asm
.PHONY: host-lkl-fence-asm

# Fuzz and sanitizer targets over the pure parsers reachable from untrusted input
# (the boot initramfs CPIO, client paths, and the on-disk GPT). They are optional:
# host-tests stays portable under plain cc, while these light up only when clang
# is present (for host-sanitize) and the libFuzzer runtime links (for host-fuzz),
# and skip cleanly otherwise. Each harness links either the standalone driver (for
# corpus replay under the sanitizers) or libFuzzer, never both.
CLANG        ?= clang
FUZZ_DIR      = $(TEST_DIR)/fuzz
FUZZ_CORPUS   = $(FUZZ_DIR)/corpus
FUZZ_SECONDS ?= 10
FUZZ_OUT      = $(BUILD_BASE)/fuzz
SAN_FLAGS     = -g -O1 -fno-omit-frame-pointer -fsanitize=address,undefined \
                -fno-sanitize-recover=all
FUZZ_FLAGS    = -g -O1 -fsanitize=fuzzer,address,undefined \
                -fno-sanitize-recover=all

CPIO_SRC = ../../kernel/startup/lib/cpio.c
CPIO_INC = -idirafter ../../include -idirafter ../../internal/include
PATH_SRC = ../../servers/roottask/path/normalize.c
PATH_INC = -I../../servers/roottask/include
GPT_SRC  = ../../userland/dev-nvme/gpt.c
GPT_INC  = -I../../userland/dev-nvme
XFER_SRC = ../../kernel/xfer/check.c
XFER_INC = -I../../tests/host/fuzz/xfer-stubs
# xferlen builds with NDEBUG so its debug-only address-space assertion, which
# reaches into per-thread and per-CPU state, drops out and only the length-sum
# path under test remains against the stub.
XFERLEN_SRC = ../../kernel/xfer/length.c
XFERLEN_INC = -I../../tests/host/fuzz/xfer-stubs -DNDEBUG
# elf-validate.c is the paging-free half of the initramfs ELF loader, so it
# builds host-side against the real kernel and public headers with no stubs; the
# harness supplies the single cpu_elf_machine_valid external.
ELF_SRC = ../../kernel/module/elf-validate.c
# elf-stubs holds a sys/platform.h that shadows the RTMux LP64 typedefs with host
# stdint plus a sys/elf.h shim that force-includes the real RTMux header (glibc
# ships its own sys/elf.h that -idirafter would otherwise let win). The real
# kernel and public headers then come in via -idirafter so host libc still wins
# for everything the stubs do not cover.
# -fno-sanitize=alignment: the validator reads Elf64 fields at image-supplied
# file offsets, so a fuzzed e_shoff yields unaligned but in-bounds loads (a
# loader-wide property the RV64 target defines and emulates); alignment UB is
# orthogonal to the bounds logic and AddressSanitizer still catches real OOB.
ELF_INC = -I../../tests/host/fuzz/elf-stubs \
          -idirafter ../../kernel/include -idirafter ../../include \
          -idirafter ../../internal/include -idirafter ../../lib/common \
          -fno-sanitize=alignment
# romfs fs.c is a self-contained userland decoder over plain host headers; the
# harness supplies its one I/O seam (bread/brelse/bio_init), so only the romfs
# source directory is on the include path.
ROMFS_SRC = ../../userland/romfs/fs.c
ROMFS_INC = -I../../userland/romfs
# build_lkl_path was split into its own pure-libc leaf so it builds host-side
# against plain headers; the harness supplies the mount prefix.
BUILDPATH_SRC = ../../servers/lkl-fsd/pathbuild.c
BUILDPATH_INC = -I../../servers/lkl-fsd
# connectpath.c reads only struct _io_connect; the connectpath-stubs sys/iomsg.h
# mirrors that layout on host types so the leaf builds without the RTMux message
# headers.
CONNECTPATH_SRC = ../../servers/lkl/connectpath.c
CONNECTPATH_INC = -I../../tests/host/fuzz/connectpath-stubs

# The libc pure parsers build against the host standard headers (the harness
# links the RTMux implementation under test, so the host libc copy is never
# pulled in), hence no include flags.
FNMATCH_SRC   = ../../lib/libc/stdlib/fnmatch.c
STRTOX_SRC    = ../../lib/libc/stdlib/strtoul.c ../../lib/libc/stdlib/strtol.c
GETSUBOPT_SRC = ../../lib/libc/stdlib/getsubopt.c

# __vfprintf pulls in the RTMux FILE layout and its stdio internals, which
# collide with the host stdio headers, so its three sources build in a pure
# RTMux header world (-nostdinc plus the RTMux include dirs and the libc build
# prelude) and link against the host-world harness by plain vsnprintf prototype.
# The vfprintf target is therefore built on its own below, not through the shared
# tuple loop. STDIO_DEBUG turns on vfprintf's queued-buffer assertion.
VFP_STDIO   = ../../lib/libc/stdio/vfprintf.c ../../lib/libc/stdio/vsnprintf.c \
              ../../lib/libc/stdio/fvwrite.c
VFP_BUILTIN := $(shell $(CLANG) -print-file-name=include)
VFP_NS      = -nostdinc -isystem $(VFP_BUILTIN) -DSTDIO_DEBUG \
              -include ../../lib/libc/rtmux-libc-local.h \
              -I../../include -I../../internal/include -I../../lib/libc/stdio

# One "name incflags src" tuple per parser. The quotes survive make expansion,
# so each recipe re-splits a tuple back into a name plus its argument words.
FUZZ_TARGETS = "cpio $(CPIO_INC) $(CPIO_SRC)" \
               "path $(PATH_INC) $(PATH_SRC)" \
               "gpt $(GPT_INC) $(GPT_SRC)" \
               "xfer $(XFER_INC) $(XFER_SRC)" \
               "xferlen $(XFERLEN_INC) $(XFERLEN_SRC)" \
               "elf $(ELF_INC) $(ELF_SRC)" \
               "romfs $(ROMFS_INC) $(ROMFS_SRC)" \
               "buildpath $(BUILDPATH_INC) $(BUILDPATH_SRC)" \
               "connectpath $(CONNECTPATH_INC) $(CONNECTPATH_SRC)" \
               "fnmatch $(FNMATCH_SRC)" \
               "strtox $(STRTOX_SRC)" \
               "getsubopt $(GETSUBOPT_SRC)"

host-sanitize:
	@if ! command -v $(CLANG) >/dev/null 2>&1; then \
	    printf '  %-8s %s\n' SKIP "host-sanitize (no $(CLANG))"; exit 0; fi; \
	set -e; mkdir -p $(FUZZ_OUT); \
	for t in $(FUZZ_TARGETS); do \
	    set -- $$t; name=$$1; shift; \
	    printf '  %-8s %s\n' SANITIZE $$name; \
	    $(CLANG) $(SAN_FLAGS) $$@ -o $(FUZZ_OUT)/san-$$name \
	        $(FUZZ_DIR)/fuzz-$$name.c $(FUZZ_DIR)/standalone-main.c; \
	    $(FUZZ_OUT)/san-$$name $(FUZZ_CORPUS)/$$name/*; \
	done; \
	printf '  %-8s %s\n' SANITIZE vfprintf; \
	for s in $(VFP_STDIO); do \
	    $(CLANG) $(SAN_FLAGS) $(VFP_NS) -c $$s \
	        -o $(FUZZ_OUT)/vfp-san-`basename $$s .c`.o; \
	done; \
	$(CLANG) $(SAN_FLAGS) -o $(FUZZ_OUT)/san-vfprintf \
	    $(FUZZ_DIR)/fuzz-vfprintf.c $(FUZZ_DIR)/standalone-main.c \
	    $(FUZZ_OUT)/vfp-san-*.o; \
	$(FUZZ_OUT)/san-vfprintf $(FUZZ_CORPUS)/vfprintf/*; \
	printf '  %-8s %s\n' SANITIZE libc-algorithms; \
	$(CLANG) $(SAN_FLAGS) $(LIBC_ALGO_FLAGS) -o $(FUZZ_OUT)/san-libc-algorithms \
	    $(TEST_DIR)/test-libc-algorithms.c $(LIBC_ALGO_SRCS); \
	LSAN_OPTIONS=suppressions=$(TEST_DIR)/libc-algorithms.lsan \
	    $(FUZZ_OUT)/san-libc-algorithms >/dev/null; \
	printf '  %-8s %s\n' SANITIZE oob-selftest; \
	$(CLANG) $(SAN_FLAGS) -o $(FUZZ_OUT)/san-oob \
	    $(FUZZ_DIR)/fuzz-oob-selftest.c $(FUZZ_DIR)/standalone-main.c; \
	if $(FUZZ_OUT)/san-oob $(FUZZ_CORPUS)/path/plain >/dev/null 2>&1; then \
	    echo "host-sanitize: planted OOB was not caught by the sanitizer" >&2; \
	    exit 1; \
	fi; \
	printf '  %-8s %s\n' OK "planted OOB trapped by the sanitizer"

host-fuzz:
	@if ! command -v $(CLANG) >/dev/null 2>&1; then \
	    printf '  %-8s %s\n' SKIP "host-fuzz (no $(CLANG))"; exit 0; fi; \
	mkdir -p $(FUZZ_OUT); \
	printf 'int LLVMFuzzerTestOneInput(const unsigned char*d,unsigned long s){return 0;}\n' \
	    > $(FUZZ_OUT)/fzprobe.c; \
	if ! $(CLANG) -fsanitize=fuzzer -o $(FUZZ_OUT)/fzprobe $(FUZZ_OUT)/fzprobe.c \
	     >/dev/null 2>&1; then \
	    printf '  %-8s %s\n' SKIP "host-fuzz (no libFuzzer runtime)"; exit 0; fi; \
	set -e; \
	for t in $(FUZZ_TARGETS); do \
	    set -- $$t; name=$$1; shift; \
	    printf '  %-8s %s\n' FUZZ "$$name ($(FUZZ_SECONDS)s)"; \
	    $(CLANG) $(FUZZ_FLAGS) $$@ -o $(FUZZ_OUT)/fuzz-$$name \
	        $(FUZZ_DIR)/fuzz-$$name.c; \
	    $(FUZZ_OUT)/fuzz-$$name -max_total_time=$(FUZZ_SECONDS) \
	        -print_final_stats=1 $(FUZZ_CORPUS)/$$name; \
	done; \
	printf '  %-8s %s\n' FUZZ "vfprintf ($(FUZZ_SECONDS)s)"; \
	for s in $(VFP_STDIO); do \
	    $(CLANG) $(FUZZ_FLAGS) $(VFP_NS) -c $$s \
	        -o $(FUZZ_OUT)/vfp-fz-`basename $$s .c`.o; \
	done; \
	$(CLANG) $(FUZZ_FLAGS) -o $(FUZZ_OUT)/fuzz-vfprintf \
	    $(FUZZ_DIR)/fuzz-vfprintf.c $(FUZZ_OUT)/vfp-fz-*.o; \
	$(FUZZ_OUT)/fuzz-vfprintf -max_total_time=$(FUZZ_SECONDS) \
	    -print_final_stats=1 $(FUZZ_CORPUS)/vfprintf

clean:
	$(Q)rm -f $(PROGS) $(addprefix $(BUILD_BASE)/,$(HOST_TEST_ONLY) malloc-nostats-bench)
	$(Q)rm -rf $(TZ_ZONES)
	$(Q)rm -rf $(RX_RING_RELAXED) $(RX_RING_TSAN_STAMP)
	$(Q)rm -rf $(FUZZ_OUT)

.PHONY: all clean host-tests cap-table-test host-sanitize host-fuzz

# After every recipe rule, so these extra prerequisites follow the sources and $< in
# the recipes above still names the first source file.
$(PROGS): $(HOST_HDRS)
