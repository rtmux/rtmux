/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _KERNEL_KDEBUG_H
#define _KERNEL_KDEBUG_H

#include <stddef.h>
#include <stdint.h>

struct kdebug_entry {
    struct kdebug_entry *next;
    struct kdebug_entry **prev;
    uintptr_t text_addr;
    size_t text_size;
    intptr_t text_reloc;
    uintptr_t data_addr;
    size_t data_size;
    intptr_t data_reloc;
    signed char handle;
    char type;
    unsigned short flags;
    void *ptr;
};

struct kdebug_callback {
    unsigned short kdebug_version;
    unsigned short callback_len;
    int (*watch_entry)(struct kdebug_entry *entry, unsigned entry_vaddr);
    unsigned (*fault_entry)(struct kdebug_entry *entry,
                            unsigned sigcode,
                            void *regs);
    void (*msg_entry)(const char *msg, unsigned len);
    void (*update_plist)(struct kdebug_entry *entry);
    struct cpu_extra_state *extra;
    void *reserved[7];
};

struct kdump_private {
    void *pmem_root;             /* root of phys mem structures */
    unsigned *colour_mask;       /* pointer to color mask */
    unsigned short as_pgdir_off; /* offset within as entry of pgdir */
    unsigned short paddr_size;   /* bytes in a paddr_t */
};

#endif
