/* SPDX-License-Identifier: Apache-2.0 */

/* The one kernel service dev-nvme's queue code needs: the software controller
 * reads host memory, so the physical address of a buffer is its address.
 */
#ifndef NVME_SHIM_RTMUX_CORE_H
#define NVME_SHIM_RTMUX_CORE_H

#include <stdint.h>
#include <sys/types.h>

static inline int mem_offset(const void *addr,
                             int fd,
                             size_t len,
                             off_t *off,
                             size_t *contig)
{
    (void) fd;
    (void) len;
    (void) contig;
    *off = (off_t) (uintptr_t) addr;
    return 0;
}

#endif /* NVME_SHIM_RTMUX_CORE_H */
