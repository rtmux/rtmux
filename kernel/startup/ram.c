/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* RAM allocation routines for startup. */

#include <startup.h>
#include <minmax.h>
#include <startup-api.h>
#include <asm/boot-stack.h>

struct ram_entry {
    paddr64_t addr;
    paddr64_t size;
};

struct avoid_entry {
    paddr_t start;
    paddr_t end;
};

static int sysram_added;

/* Set once the syspage is written out: the published asinfo no longer follows
 * the local lists, so alloc_ram, avoid_ram, add_ram and add_ram_unused crash
 * after that (ram_open).
 */
static int ram_closed;
static paddr_t ws_early_next;
static paddr_t temp_syspage = NULL_PADDR;

static struct avoid_entry *avoid_list;
static size_t avoid_list_size;

static struct ram_entry *ram_list;
static size_t ram_list_size;

#define TEMP_SYSPAGE_SIZE (ROUNDPG(KILO(32)))
#define MAX_RAM_LIST_SIZE KILO(6)
#define MAX_AVOID_LIST_SIZE KILO(2)

/* First byte past the startup stack [_end, _end + BOOT_STACK_SIZE) (head.S).
 * The workspace grows up from here and the stack down toward _end, so they
 * cannot meet.
 */
static paddr_t boot_stack_top(void)
{
    return (paddr_t) (uintptr_t) _end + BOOT_STACK_SIZE;
}

static void ws_init(void)
{
    if (avoid_list)
        return;
    LOGF_T("%s\n", __func__);

    ws_early_next = ROUND(boot_stack_top(), __PAGESIZE);

    avoid_list = MAKE_1TO1_PTR(ws_early_next);
    avoid_list[0].start = ws_early_next;
    ws_early_next += ROUND(MAX_AVOID_LIST_SIZE, sizeof(uint64_t));
    avoid_list[0].end = ws_early_next;
    avoid_list[1].end = 0;
    avoid_list_size = sizeof(avoid_list[0]) * 2;

    ram_list = ws_alloc(MAX_RAM_LIST_SIZE);
    ram_list->size = 0;
    ram_list_size = sizeof(struct ram_entry);

    avoid_ram((paddr_t) (uintptr_t) _end, BOOT_STACK_SIZE);

#ifdef CPU_MEM_AVOID_START
    avoid_ram(CPU_MEM_AVOID_START, CPU_MEM_AVOID_SIZE);
#endif
}

/* Drop entry r from the RAM list. */
static void ram_del(struct ram_entry *r)
{
    memmove(r, &r[1], ram_list_size - PTR_DIFF(&r[1], ram_list));
    ram_list_size -= sizeof(*r);
}

/* Insert [start, start + size) into the sorted RAM list, merging overlaps. */
static void add_mem(paddr_t start, paddr_t size)
{
    paddr64_t e, s;
    struct ram_entry *r;
    struct ram_entry *ram = ram_list;

    LOGF_T("add_mem(%#lx, %#lx)\n", start, size);

    if (size == 0)
        return;
    for (r = ram; r->size != 0; r++) {
        if (r->addr > start)
            break;
    }
    if (ram_list_size > (MAX_RAM_LIST_SIZE - sizeof(*r)))
        crash("RAM entry array overflow");
    memmove(&r[1], r, ram_list_size - PTR_DIFF(r, ram));
    ram_list_size += sizeof(*r);
    r->addr = start;
    r->size = size;
    for (r = ram + 1; r->size != 0; r++) {
        e = r[-1].addr + r[-1].size;
        s = r->addr;
        if (s <= e) {
            if ((s + r->size) > e)
                e = s + r->size;
            ram_del(r);
            --r;
            r->size = e - r->addr;
        }
    }
}

/* The first avoid entry that meets [start, end), or NULL. */
static const struct avoid_entry *find_avoid(paddr_t start, paddr_t end)
{
    for (const struct avoid_entry *a = avoid_list; a->end != 0; ++a)
        if (a->start < a->end && a->start < end && a->end > start)
            return a;
    return NULL;
}

/* Both size and align are page multiples. Search downwards so an avoid range
 * splitting a bank cannot hide a smaller, suitably aligned gap.
 */
static paddr_t find_top_ram_aligned(paddr_t size, paddr_t align)
{
    paddr_t top = NULL_PADDR;

    for (struct ram_entry *r = ram_list; r->size != 0; ++r) {
        paddr_t end = r->addr + r->size;
        while (end >= size) {
            paddr_t start = TRUNC(end - size, align);
            if (start < r->addr)
                break;

            const struct avoid_entry *a = find_avoid(start, start + size);
            if (!a) {
                /* RAM banks are sorted by increasing address. */
                top = start;
                break;
            }
            /* Retry below the overlapping range. */
            end = a->start;
        }
    }
    return top;
}

/* Lowest free run of size bytes at a multiple of align (a power of two or 0)
 * below MAX_PADDR, or NULL_PADDR.
 */
static paddr_t find_ram(size_t size, unsigned align)
{
    for (const struct ram_entry *r = ram_list; r->size != 0; ++r) {
        const paddr_t end = min(r->addr + r->size, (paddr_t) MAX_PADDR);
        paddr_t addr = r->addr;

        while (addr < end) {
            const struct avoid_entry *a;

            addr = ROUND(addr, align ? align : 1);
            if (addr >= end || size > end - addr)
                break;
            a = find_avoid(addr, addr + size);
            if (!a) {
                if (!addr)
                    crash("%s: address is NULL\n", __func__);
                return addr;
            }
            addr = a->end;
        }
    }
    LOGF_W("%s: no room for size %#lx (align=%#x)\n", __func__,
           (unsigned long) size, align);
    return NULL_PADDR;
}

/* Stop startup if the syspage was written: what, a change of RAM from start of
 * size bytes, would not reach the published asinfo.
 */
static void ram_open(const char *what, paddr64_t start, paddr64_t size)
{
    if (ram_closed)
        crash("%s(%lx, %lx) after the syspage was written\n", what, start,
              size);
}

/* Carve [addr, addr + size) out of RAM; addr NULL_PADDR picks a free block. */
paddr_t alloc_ram(paddr_t addr, paddr_t size, unsigned align)
{
    struct ram_entry *ram = ram_list;
    struct ram_entry *r;
    paddr64_t s, e, end;

    LOGF_T("alloc_ram(%lx, %lx, %d) => ", (paddr64_t) addr, (paddr64_t) size,
           align);

    ram_open(__func__, addr, size);

    if (addr == NULL_PADDR) {
        addr = find_ram(size, align);
        if (addr == NULL_PADDR) {
            LOGF_T("NULL_PADDR\n");
            return NULL_PADDR;
        }
        if (secure_system) {
            memset(MAKE_1TO1_PTR(addr), 0, size);
        }
    }

    LOGF_T("%lx\n", (paddr64_t) addr);
    end = addr + size;
    for (r = ram; r->size != 0; r++) {
        s = r->addr;
        e = s + r->size;
        if ((addr <= s && end > s) || (addr >= s && addr < e) ||
            (end >= s && end < e)) {
            if (end > e)
                e = end;
            if (addr < s)
                s = addr;
            if (addr == s && end == e) {
                ram_del(r);
                --r;
            } else if (addr == s) {
                r->size = e - end;
                r->addr = end;
            } else {
                r->size = addr - s;
                if (e != end)
                    add_mem(end, e - end);
            }
        }
    }

    /* Trim the sysram asinfo entries too once add_sysram() made them. */
    if (sysram_added) {
        unsigned off;
        struct asinfo_entry *as;

        --end;
        off = AS_NULL_OFF;
        for (;;) {
            off = as_find_containing(off, addr, end, "sysram");
            if (off == AS_NULL_OFF)
                break;
            as = as_off2info(off);
            s = as->start;
            e = as->end;
            if (end > e)
                e = end;
            if (addr < s)
                s = addr;
            if (addr == s && end == e) {
                crash("Can't remove whole sysram entry.\n");
            } else if (addr == s) {
                as->start = end + 1;
            } else {
                as->end = addr - 1;
                if (e != end) {
                    as_add(end + 1, e, AS_ATTR_RAM, "sysram", as->owner);
                }
            }
        }
    }
    return addr;
}

paddr_t calloc_ram(size_t size, unsigned align)
{
    paddr_t a = alloc_ram(NULL_PADDR, size, align);

    /* alloc_ram already zeroed it on a secure system. */
    if (a != NULL_PADDR && !secure_system)
        memset(MAKE_1TO1_PTR(a), 0, size);
    return a;
}

void close_ram(void)
{
    ram_closed = 1;
}

/* The asinfo section and its "memory" entry, before the first RAM entry. */
static void ram_asinfo_start(void)
{
    unsigned mem;

    if (lsp.asinfo.size == 0) {
        mem = as_default();

        /* "memory" is the root entry spanning all physical address space. */
        paddr64_t mem_end = ((paddr64_t) 1 << paddr_bits) - 1;
        mem = as_add(0, mem_end, AS_ATTR_NONE, "memory", AS_NULL_OFF);
        init_asinfo(mem);
    }
}

/* RAM that --limit-ram leaves out: no allocation takes it, and it is not
 * mapped, but it stays a "ram" entry of the asinfo, so that what tells RAM from
 * device space by those entries (roottask's check of a physical mapping) does
 * not take it for a device.
 */
void add_ram_unused(paddr_t start, uint64_t size)
{
    ram_open(__func__, start, size);
    if (size == 0 || size - 1 > ~(paddr_t) 0 - start)
        return;
    ram_asinfo_start();
    as_add_containing(start, start + size - 1, AS_ATTR_RAM, "ram", "memory");
}

void add_ram(paddr_t start, uint64_t size)
{
    ram_open(__func__, start, size);

    ram_asinfo_start();
    as_add_containing(start, start + size - 1, AS_ATTR_RAM, "ram", "memory");

    add_mem(start, size);

#if defined(CPU_MEM_RESERVE_SIZE) && (CPU_MEM_RESERVE_SIZE > 0)
    alloc_ram(CPU_MEM_RESERVE_START, CPU_MEM_RESERVE_SIZE, 1);
#endif

    if (temp_syspage == NULL_PADDR) {
        temp_syspage = find_ram(TEMP_SYSPAGE_SIZE, __PAGESIZE);
        if (temp_syspage != NULL_PADDR) {
            avoid_ram(temp_syspage, TEMP_SYSPAGE_SIZE);
            reloc_syspage_memory(MAKE_1TO1_PTR(temp_syspage),
                                 TEMP_SYSPAGE_SIZE);
        }
    }
}

/* First byte past the image, startup stack and boot workspace so far.
 * Meaningful only before the first add_ram().
 */
paddr_t boot_in_use_end(void)
{
    ws_init();
    return ws_early_next;
}

/* Crash if the startup stack and workspace intersect or the stack ran out, and
 * report its depth. The BOOT_STACK_FILL watermark is not a bound (a frame can
 * skip the guard), and kernel use of this stack after this call is unchecked.
 */
void boot_layout_check(void)
{
    const uint64_t *lo = (const uint64_t *) (uintptr_t) _end;
    size_t untouched = 0;
    paddr_t ws_start;

    ws_init();

    /* The avoid list is the first workspace object, so it marks the start. */
    ws_start = (paddr_t) (uintptr_t) avoid_list - STARTUP_PADDR_BIAS;
    if (ws_start < boot_stack_top())
        crash("boot workspace %lx overlaps the startup stack [%lx..%lx)\n",
              (unsigned long) ws_start, (unsigned long) (uintptr_t) _end,
              (unsigned long) boot_stack_top());
    while (untouched < BOOT_STACK_SIZE / sizeof lo[0] &&
           lo[untouched] == BOOT_STACK_FILL)
        untouched++;
    if (untouched * sizeof lo[0] < BOOT_STACK_GUARD)
        crash("startup stack [%lx..%lx) overflowed\n",
              (unsigned long) (uintptr_t) _end,
              (unsigned long) boot_stack_top());
    kprintf(
        "boot: stack [%lx..%lx) used %lu of %u bytes, workspace "
        "[%lx..%lx) disjoint\n",
        (unsigned long) (uintptr_t) _end, (unsigned long) boot_stack_top(),
        (unsigned long) (BOOT_STACK_SIZE - untouched * sizeof lo[0]),
        BOOT_STACK_SIZE, (unsigned long) ws_start,
        (unsigned long) ws_early_next);
}

void avoid_ram(paddr_t start, size_t size)
{
    struct avoid_entry *avoid;

    LOGF_T("%s (%#p, %#x)\n", __func__, start, size);

    ram_open(__func__, start, size);

    ws_init();
    if (avoid_list_size + sizeof(*avoid) > MAX_AVOID_LIST_SIZE)
        crash("%s: more than %u reserved ranges\n", __func__,
              (unsigned) (MAX_AVOID_LIST_SIZE / sizeof(*avoid) - 1));
    avoid = (void *) ((uint8_t *) avoid_list + avoid_list_size);

    avoid[-1].start = start;
    avoid[-1].end = start + size;
    avoid[0].end = 0;
    avoid_list_size += sizeof(*avoid);
}

/* Add the "sysram" asinfo entries; later alloc_ram() calls trim them. */
void add_sysram(void)
{
    struct ram_entry *ram;
    struct avoid_entry *a;

    LOGF_T("*************\n%s: no more RAM will be added\n*************\n",
           __func__);

    /* Keep reserved ranges (firmware, FDT, workspace) out of sysram. */
    for (a = avoid_list; a->end != 0; ++a) {
        if (a->end > a->start) {
            alloc_ram(a->start, a->end - a->start, 1);
        }
    }

    for (ram = ram_list; ram->size != 0; ++ram) {
        as_add_containing(ram->addr, ram->addr + ram->size - 1, AS_ATTR_RAM,
                          "sysram", "ram");
    }
    sysram_added = 1;
}

void *ws_alloc(size_t size)
{
    paddr_t paddr;

    ws_init();

    size = ROUND(size, sizeof(uint64_t));
    if (ram_list_size <= sizeof(struct ram_entry)) {
        /* Before any add_ram() the workspace grows up from the stack top;
         * refuse to grow into a reserved range (e.g. the FDT).
         */
        paddr = ws_early_next;
        ws_early_next += size;
        const struct avoid_entry *a = find_avoid(paddr, ws_early_next);
        if (a)
            crash(
                "%s: boot workspace [%lx..%lx) runs into reserved "
                "[%lx..%lx)\n",
                __func__, (unsigned long) paddr, (unsigned long) ws_early_next,
                (unsigned long) a->start, (unsigned long) a->end);
    } else {
        paddr = find_ram(size, sizeof(uint64_t));
        if (paddr == NULL_PADDR) {
            return NULL;
        }
    }

    avoid_ram(paddr, size);
    return MAKE_1TO1_PTR(paddr);
}

/* Allocate size bytes (rounded to pagesize) at the top of RAM and record them
 * as "reserved" asinfo.
 */
void reserve_ram(size_t size, size_t align, unsigned pagesize)
{
    paddr_t reserved;

    LOGF_T("%s: size %#lx, align %#lx, pagesize %#x\n", __func__,
           (unsigned long) size, (unsigned long) align, pagesize);

    if (size == 0) {
        return;
    }
    if (size > ram_bytes() || ROUND(size, pagesize) < size) {
        crash("%s: -R asks for %#lx bytes, more than the %#lx bytes of RAM\n",
              __func__, (unsigned long) size, (unsigned long) ram_bytes());
    }
    if (align & (align - 1)) {
        crash("%s: -R alignment %#lx is not a power of two\n", __func__,
              (unsigned long) align);
    }
    size = ROUND(size, pagesize);

    /* Whole pages: a smaller alignment could start the block off a page. */
    if (align < pagesize)
        align = pagesize;
    reserved = find_top_ram_aligned(size, align);
    if (reserved == NULL_PADDR) {
        crash("%s: could not reserve %#lx bytes of memory\n", __func__,
              (unsigned long) size);
    }

    alloc_ram(reserved, size, pagesize);
    as_add_containing(reserved, (reserved + size - 1), AS_ATTR_RAM, "reserved",
                      "ram");
}

/* Sum RAM extents so a hole between memory banks never sizes the heap. */
paddr_t ram_bytes(void)
{
    paddr_t bytes = 0;
    for (struct ram_entry *r = ram_list; r->size != 0; ++r)
        bytes += r->size;
    return bytes;
}

/* The lowest address in the RAM list, which add_mem() keeps sorted, or 0 when
 * it is empty.
 */
paddr_t ram_bottom(void)
{
    return ram_list->size != 0 ? ram_list->addr : 0;
}

paddr_t ram_top(void)
{
    paddr_t top = 0;
    for (struct ram_entry *r = ram_list; r->size != 0; r++) {
        paddr_t end = r->addr + r->size;
        if (end > top)
            top = end;
    }
    return top;
}
