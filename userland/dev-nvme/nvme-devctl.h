/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* The device control dev-nvme answers on its block nodes. */
#ifndef _DEVB_NVME_DEVCTL_H
#define _DEVB_NVME_DEVCTL_H

#include <stdint.h>
#include <devctl.h>

/* Whether the controller has a volatile write cache, the FLUSH commands sent
 * for it since the driver started, and how many of those failed.
 */
struct nvme_cache_stats {
    uint32_t vwc;
    uint32_t reserved;
    uint64_t flushes;
    uint64_t flush_errors;
};

#define DEVCTL_NVME_CACHE_STATS \
    __DIOF(DEVCTL_CLASS_MISC, 0x40, struct nvme_cache_stats)

#endif /* _DEVB_NVME_DEVCTL_H */
