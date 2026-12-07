/* SPDX-License-Identifier: Apache-2.0 */

/* The host's sys/mman.h as dev-nvme uses the target's. The software controller
 * writes the completion queues the driver makes read-only for itself, so
 * mprotect() does nothing here.
 */
#include_next <sys/mman.h>

#ifndef PROT_NOCACHE
#define PROT_NOCACHE 0
#define NOFD (-1)
#define mprotect(addr, len, prot) 0
#endif
