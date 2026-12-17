/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _STARTUP_H
#define _STARTUP_H

#include <stddef.h>
#include <stdarg.h>
#include <inttypes.h>
#include <string.h>
#include <stdbool.h>
#include <endian.h>

#include <sys/stat.h>
#include <sys/types.h>
#include <sys/syspage.h>
#include <sys/elf.h>

#include <hw/sysinfo.h>

#include <macros.h>
#include <config.h>

#include <confname.h>

/* LOGF_* (kernel/log.h): E/W/I always print, D with -v, T with -vv. */
#include <log.h>

/* Address space attributes */
#define AS_ATTR_NONE 0
#define AS_ATTR_RAM (AS_ATTR_READABLE | AS_ATTR_WRITABLE | AS_ATTR_CACHABLE)
#define AS_ATTR_ROM (AS_ATTR_READABLE | AS_ATTR_CACHABLE)
#define AS_ATTR_DEV (AS_ATTR_READABLE | AS_ATTR_WRITABLE)
#define AS_OVERLAY_IO 0x80000000

/* Page protection bits */
#define PROT_READ 0x00000100    /* pages can be read      */
#define PROT_WRITE 0x00000200   /* pages can be written   */
#define PROT_EXEC 0x00000400    /* pages can be executed  */
#define PROT_NOCACHE 0x00000800 /* pages are not cached   */

#define __SC(ch, pos) ((uint64_t) (ch) << ((pos) * 8))
#define __STACK_SIG                                              \
    (__SC('d', 0) + __SC('d', 1) + __SC('p', 2) + __SC('v', 3) + \
     __SC('b', 4) + __SC('s', 5) + __SC('k', 6) + __SC('r', 7))

#define SYSPAGE_TYPED_SECTION(type, field) \
    struct field##_section {               \
        type *p;                           \
        unsigned size;                     \
    } field

#define SYSPAGE_SECTION(field) \
    SYSPAGE_TYPED_SECTION(struct field##_entry, field)

#include <arch/cpu-startup.h>

#if !defined(MAKE_1TO1_PTR)
#define MAKE_1TO1_PTR(p) ((void *) ((paddr_t) (p) + STARTUP_PADDR_BIAS))
#endif

#ifndef __PAGESIZE
#define __PAGESIZE 4096
#endif

#define NULL_PADDR (~(paddr_t) 0)
#define MAX_PADDR 0x7FFFFFFFFF /* For 39-bit address space */

unsigned arch_max_paddr_bits(void);

#define COMMON_OPTIONS_STRING CPU_COMMON_OPTIONS_STRING "D:F:f:K:N:P:R:Tv"

struct local_syspage {
    SYSPAGE_SECTION(syspage);
    SYSPAGE_SECTION(system_private);
    SYSPAGE_SECTION(asinfo);
    SYSPAGE_SECTION(hwinfo);
    SYSPAGE_SECTION(cpuinfo);
    SYSPAGE_SECTION(cacheattr);
    SYSPAGE_SECTION(qtime);
    SYSPAGE_SECTION(typed_strings);
    SYSPAGE_SECTION(strings);
    SYSPAGE_SECTION(intrinfo);
    SYSPAGE_SECTION(smp);
    SYSPAGE_SECTION(pminfo);
    SYSPAGE_SECTION(cmdline);
    SYSPAGE_SECTION(board);
    SYSPAGE_SECTION(build_info);
    struct cpu_local_syspage cpu;
};

#endif
