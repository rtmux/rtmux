/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>

/* roottask's memobj_destroyed (servers/roottask/proc/kext-wrappers.c). */
struct kcall_args_synchash_rem {
    paddr_t addr;
    path_object_t *obp;
    paddr_t start;
    paddr_t end;
    process_t *prp;
    void *vaddr;
};

/* Sync objects are not kernel objects: a user sync_t is waited on through the
 * chain-keyed queues of kernel/sync/wait.c, which keep no per-sync state past
 * the last waiter, so nothing is left to remove when a memory object goes away.
 * The SYNCHASH_REM privileged call keeps its ABI: roottask calls it until addr
 * reaches the page holding end, so the range is reported done in one call.
 */
void ksys_synchash_rem(void *data)
{
    struct kcall_args_synchash_rem *kap = data;

    if (kap->addr <= kap->end)
        kap->addr = kap->end;
    kext_status(NULL, 0);
}
