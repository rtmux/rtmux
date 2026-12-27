/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _PAGE_ZERO_H
#define _PAGE_ZERO_H

/* Clear memory for kext_kpage_zero, which zeroes the physical ranges roottask
 * asks it to, a process's anonymous memory and bss among them, before they are
 * mapped. tests/host/test-page-zero.c runs it on the host.
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define PAGE_ZERO_STEP 64 /* bytes cleared by one pass of the loop */

/* Zero the len bytes at dst. The part between the first and the last 64-byte
 * boundary in the range is cleared with eight 8-byte stores a pass, about 10
 * instructions for 64 bytes where memset's loop of one store a pass takes 24;
 * the ends before and after it, and a range too short to hold a whole step, go
 * to memset. The stores are volatile as a safeguard: GCC 15.2 with the kernel's
 * flags keeps this loop as stores without it, but a compiler that turned a
 * zeroing loop into a call to memset, as GCC does with a plain loop of zero
 * stores when -fno-builtin and -ffreestanding are both absent, would undo the
 * change, and volatile stores cannot be merged into a call.
 */
static inline void page_zero(void *dst, size_t len)
{
    uintptr_t p = (uintptr_t) dst;
    size_t head = (size_t) (-p & (PAGE_ZERO_STEP - 1));
    volatile uint64_t *w, *end;

    if (len < head + PAGE_ZERO_STEP) {
        memset(dst, 0, len);
        return;
    }
    memset(dst, 0, head);
    len -= head;
    w = (volatile uint64_t *) (p + head);
    end = w + len / PAGE_ZERO_STEP * (PAGE_ZERO_STEP / sizeof *w);
    do {
        w[0] = 0;
        w[1] = 0;
        w[2] = 0;
        w[3] = 0;
        w[4] = 0;
        w[5] = 0;
        w[6] = 0;
        w[7] = 0;
        w += PAGE_ZERO_STEP / sizeof *w;
    } while (w != end);
    memset((void *) (uintptr_t) end, 0, len & (PAGE_ZERO_STEP - 1));
}

#endif /* _PAGE_ZERO_H */
