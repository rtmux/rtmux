/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Kernel-resident VM hooks.
 *
 * The kernel cannot fetch from as_* in U-mode roottask text (PTE_U=1; S-mode
 * fetch from PTE_U=1 is illegal regardless of SUM). The kernel needs its OWN,
 * permanent vm_ops — every vm_ops->FOO callsite must land in S-mode-fetchable
 * kernel text. This file (and the rest of kernel/mm/) is that vm_ops.
 */

#include <unistd.h>
#include <core/globals.h>
#include <sys/mman.h>

/* Boot heap from startup's calloc_ram(), outside sysram. */
extern paddr_t boot_heap_paddr;
extern size_t boot_heap_size;

int mm_pmem_add(paddr_t start, paddr_t len);

void mm_init_mem(int phase)
{
    if (phase == 0) {
        /* Not in sysram, so roottask's pa_init never manages it. */
        LOGF_D("mm_init_mem: boot_heap PA=%lx size=%lx\n",
               (unsigned long) boot_heap_paddr, (unsigned long) boot_heap_size);
        mm_pmem_add(boot_heap_paddr, boot_heap_size);
    }
}

/* Kernel heap grow callback: all memory is already in the heap. */
static size_t _dummy_alloc(size_t size, void **addr)
{
    return 0;
}

/* Map MAP_ANON from the kernel heap, or MAP_PHYS | MAP_SHARED pass-through
 * (physical == virtual). Anything else is EINVAL.
 */
int mm_mmap(pid_t pid,
            process_t *prp,
            uintptr_t addr,
            size_t len,
            int prot,
            int flags,
            path_object_t *obpe,
            uint64_t boff,
            size_t align,
            size_t preload,
            int fd,
            void **vaddr,
            size_t *size)
{
    uint64_t off = boff;
    (void) pid;

    /* NYI: Doesn't handle PROT_NOCACHE Physical can't do guardpages, so remove
     * them from the len
     */
    if (flags & MAP_STACK) {
        if (off >= len)
            return EINVAL;
        len -= off;
    }
    if (flags & MAP_ANON) {
        /* The mask is size_t: a 32-bit ~(pagesize - 1) would truncate a len >=
         * 4 GiB. Reject a round-up that would wrap.
         */
        size_t page_mask = (size_t) vm_ops->pagesize - 1;

        if (len > SIZE_MAX - page_mask)
            return EINVAL;
        len = (len + page_mask) & ~page_mask;
        *vaddr = _sreallocfunc(0, 0, len, _dummy_alloc, HEAP_KER);
        if (!*vaddr)
            return ENOMEM;
        *size = len;
        return EOK;
    }
    /* since physical == virtual, return offset */
    if ((flags & (MAP_PHYS | MAP_TYPE)) == (MAP_PHYS | MAP_SHARED)) {
        *vaddr = (void *) CPU_P2V(off);
        *size = len;
        return EOK;
    }

    return EINVAL;
}

int mm_munmap(pid_t pid, process_t *prp, uintptr_t addr, size_t len, int flags)
{
    (void) pid;
    _sfree((void *) addr, len);
    return EOK;
}

#define MEM_ALIGNMENT (sizeof(uint64_t))

/* Add a physical region, rounded inward to MEM_ALIGNMENT, to the kernel heap.
 */
int mm_pmem_add(paddr_t start, paddr_t len)
{
    uintptr_t addr;
    uintptr_t end;

    addr = ((uintptr_t) start + MEM_ALIGNMENT - 1) & ~(MEM_ALIGNMENT - 1);
    end = ((uintptr_t) (start + len) & ~(MEM_ALIGNMENT - 1));

    if ((end > addr) && (end != 0)) {
        /* Free space for the heap, not a block it handed out. */
        kheap_held_adjust(end - addr, 1);
        _sfree((void *) CPU_P2V(addr), end - addr);
    }
    return EOK;
}

/* Physical == virtual here: the offset is the PA, the object the syspage. */
path_object_t *mm_vaddr_to_memobj(process_t *prp,
                                  void *vaddr,
                                  paddr_t *offset,
                                  int create)
{
    *offset = CPU_V2P(vaddr);
    return (void *) _syspage_ptr;
}
