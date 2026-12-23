/**
 * \file board.c
 *
 * Board initialization, occurs right after the assembly code in head.S
 *
 * \license SPDX-License-Identifier: BSD-2-Clause
 */

#include <startup.h>
#include <startup-api.h>
#include <sbi.h>
#include <sys/fdt.h>

#define INCPTR(_ptr, _by) _ptr = TOPTR((char *) (_ptr) + (_by))

extern uint64_t _boot_a0, _boot_a1;
extern char boot_command_line[];

void *fdt_addr;
size_t fdt_size;

static unsigned num_cpus_detected;
unsigned hart_ids[CONFIG_PROCESSORS_MAX];

/* PLIC S-mode context per raw hart ID. PLIC registers are laid out by
 * context, not hart: QEMU virt gives every hart (M, S), so hart N's S context
 * is 2N+1, but the FU540/FU740 monitor hart 0 has no MMU and only an M
 * context, shifting the rest. Computed in board_init() after the FDT walk;
 * harts without S-mode stay ~0u. admit_hart() parks a hart past
 * PLIC_MAX_HARTS, so every hart_ids[] entry indexes it in bounds.
 */
#define PLIC_MAX_HARTS 64
unsigned plic_s_ctx[PLIC_MAX_HARTS];
static int hart_has_cpu_node[PLIC_MAX_HARTS];
static int hart_has_mmu[PLIC_MAX_HARTS];

/* A cpu@N hart is admitted when its node closes, only if mmu-type is present
 * and not "riscv,none" and status is absent, "okay" or "ok": the properties
 * come in any order. This drops cores without an MMU (the U740 S7 monitor)
 * and harts firmware disabled.
 */
static int pending_hart_valid;
static unsigned pending_hart_id;
static unsigned pending_hart_depth;
static int pending_mmu_seen;
static int pending_mmu_ok;
static int pending_status_ok;
static char pending_status[16];
static unsigned fdt_depth;

/* /reserved-memory: properties precede subnodes, so the cell sizes are known
 * before a child opens; a child's own properties come in any order, so it is
 * committed when it closes. DT spec defaults: 2 address cells, 1 size cell.
 */
static unsigned root_addr_cells = 2, root_size_cells = 1;
static unsigned resv_addr_cells, resv_size_cells;
static bool in_resv;  /* inside /reserved-memory (always at fdt_depth 2) */
#define RESV_DEPTH 2u
static const char *pending_resv_name;
static const uint32_t *pending_resv_reg;
static unsigned pending_resv_reg_len;
static bool pending_resv_nomap;
static bool pending_resv_disabled; /* status is present and not okay */
static const char *pending_resv_tag; /* log suffix: no-map, reusable, or "" */

struct fdt_nomap_range fdt_nomap[FDT_NOMAP_MAX];
unsigned fdt_nomap_count;

static inline bool in_resv_child(void)
{
    return in_resv && fdt_depth == RESV_DEPTH + 1;
}

/* Sstc is used only when every cpu node lists it, in riscv,isa-extensions or
 * in the older riscv,isa string: the firmware drops it for a hart where it did
 * not enable it, and the SBI timer stays the fallback for any hart without it.
 */
unsigned fdt_cpu_nodes;
unsigned fdt_cpu_sstc;
static bool pending_sstc;

static void fdt_note_sstc(void)
{
    if (!pending_sstc) {
        pending_sstc = true;
        fdt_cpu_sstc++;
    }
}

/* True if the riscv,isa string (rv64..._ext1_ext2) has the multi-letter
 * extension ext as a whole underscore-delimited word.
 */
static bool fdt_isa_has(const void *data, unsigned len, const char *ext)
{
    const char *p = data;
    size_t n = strlen(ext);

    for (unsigned i = 0; i + 1 + n <= len && p[i]; i++) {
        if (p[i] == '_' && !strncmp(p + i + 1, ext, n) &&
            (i + 1 + n == len || !p[i + 1 + n] || p[i + 1 + n] == '_'))
            return true;
    }
    return false;
}

char cpu_isa_string[64]; /* riscv,isa (e.g., "rv64imafdch_zicsr_...") */
char cpu_compatible[64]; /* compatible (e.g., "riscv" or "sifive,u74-mc") */

static char board_model[128]; /* /model (e.g., "SiFive HiFive Unmatched A00") */
char board_compatible[128]; /* /compatible (e.g., "sifive,hifive-unmatched-a00")
                             */

static paddr_t rtc_base;
static bool rtc_is_goldfish;
static paddr_t pending_rtc_base;

/* Device bases from the FDT; 0 means not found, and consumers must check. */
paddr_t uart_base;
static uint32_t uart_irq;
paddr_t plic_base;
size_t plic_size;
paddr_t clint_base;
paddr_t ram_phys_start; /* from the memory@ node */
paddr_t ram_phys_end;   /* exclusive */

struct pci_fdt_info pci_fdt;

static bool node_is_pci;
static paddr_t pending_pci_ecam;
static size_t pending_pci_ecam_size;

/* reg[] and interrupts[] are buffered and matched against reg-names /
 * interrupt-names: the DW PCIe binding (FU740) puts DBI before config (ECAM)
 * and lists the MSI IRQ beside INTA..INTD. QEMU virt has one reg entry.
 */
#define MAX_PCI_REG_ENTRIES 4
struct pending_reg_entry {
    paddr_t base;
    size_t size;
};
static struct pending_reg_entry pending_pci_reg[MAX_PCI_REG_ENTRIES];
static unsigned pending_pci_reg_count;
#define MAX_PCI_INTERRUPTS 8
static uint32_t pending_pci_interrupts[MAX_PCI_INTERRUPTS];
static unsigned pending_pci_interrupts_count;
/* Raw NUL-separated name lists, first 64 B of each (FU740 uses ~24 B). */
static char pending_pci_reg_names[64];
static unsigned pending_pci_reg_names_len;
static char pending_pci_irq_names[64];
static unsigned pending_pci_irq_names_len;

/* "compatible" and "reg" come in any order: commit once both are seen. */
static bool node_is_plic;
static paddr_t pending_plic_base;
static size_t pending_plic_size;

static bool node_is_uart;
static paddr_t pending_uart_base;
static uint32_t pending_uart_irq;

paddr_t initramfs_phys_start, initramfs_phys_end;

#define _BE(x) ENDIAN_RET32(x)

#define FDT_ALIGN(x, a) (((x) + (a) - 1) & ~((a) - 1))
#define FDT_TAGALIGN(x) (FDT_ALIGN((x), FDT_TAGSIZE))

#ifdef CONFIG_FDT_DEBUG
#define TRACETAG(fmt, ...)                          \
    do {                                            \
        if (kopt.loglevel >= 2) {                   \
            for (int _i = 0; _i < indent_lvl; _i++) \
                kprintf(" ");                       \
            kprintf(fmt, ##__VA_ARGS__);            \
        }                                           \
    } while (0)
#define IF_FDT_DEBUG(x) x
#else
#define TRACETAG(fmt, ...) \
    do {                   \
    } while (0)
#define IF_FDT_DEBUG(x)
#endif

/* Ordinal of target in a NUL-separated list, or -1. */
static int ns_list_index(const char *blob,
                         unsigned blob_len,
                         const char *target)
{
    unsigned off = 0;
    int idx = 0;
    size_t tlen = strlen(target);
    while (off < blob_len) {
        const char *s = blob + off;
        size_t slen = strlen(s);
        if (slen == tlen && memcmp(s, target, tlen) == 0)
            return idx;
        off += (unsigned) (slen + 1);
        idx++;
    }
    return -1;
}

/* True if any string of a NUL-separated "compatible" list has the prefix. */
static bool compat_match(const void *data,
                         unsigned datalen,
                         const char *prefix,
                         unsigned pfxlen)
{
    const char *p = data;
    const char *end = p + datalen;

    while (p < end) {
        if (!strncmp(p, prefix, pfxlen))
            return true;
        while (p < end && *p)
            p++;
        p++; /* skip the '\0' */
    }
    return false;
}

/* Read a 1- or 2-cell big-endian number. */
static uint64_t fdt_read_cells(const uint32_t *cells, unsigned n)
{
    uint64_t v = 0;

    while (n--)
        v = (v << 32) | ENDIAN_RET32(*cells++);
    return v;
}

/* Copy a string property into dst[cap], truncated and NUL-terminated. */
static unsigned fdt_copy_str(char *dst, size_t cap, const void *data, unsigned len)
{
    unsigned n = len < cap ? len : (unsigned) cap - 1;

    memcpy(dst, data, n);
    dst[n] = '\0';
    return n;
}

/* Commit a device whose "compatible" and "reg" have both been seen. */
static void commit_pending_devices(void)
{
    if (node_is_pci && pending_pci_ecam && !pci_fdt.ecam_base) {
        pci_fdt.ecam_base = pending_pci_ecam;
        pci_fdt.ecam_size = pending_pci_ecam_size;
        LOGF_D("PCIe ECAM at %#lx, size %#lx\n",
               (unsigned long) pci_fdt.ecam_base,
               (unsigned long) pci_fdt.ecam_size);
    }
    if (node_is_plic && pending_plic_base && !plic_base) {
        plic_base = pending_plic_base;
        plic_size = pending_plic_size;
        LOGF_D("PLIC at %#lx, size %#lx\n", (unsigned long) plic_base,
               (unsigned long) plic_size);
    }
    if (node_is_uart && pending_uart_base && !uart_base) {
        uart_base = pending_uart_base;
        uart_irq = pending_uart_irq;
        LOGF_D("UART at %#lx, irq %u\n", (unsigned long) uart_base, uart_irq);
    }
    if (rtc_is_goldfish && pending_rtc_base && !rtc_base) {
        rtc_base = pending_rtc_base;
        LOGF_D("RTC (goldfish) at %#lx\n", (unsigned long) rtc_base);
    }
}

void (*fdt_handle_node_cb)(const char *);
void (*fdt_handle_end_node_cb)(void);
void (*fdt_handle_property_cb)(const char *,
                               const char *,
                               void *,
                               const unsigned);

static void handle_node_early(const char *name)
{
    fdt_depth++;
    if (fdt_depth == RESV_DEPTH && !strcmp(name, "reserved-memory")) {
        in_resv = true;
        resv_addr_cells = root_addr_cells;
        resv_size_cells = root_size_cells;
    } else if (in_resv_child()) {
        /* The parent's properties are all known by its first child. */
        if (resv_addr_cells < 1 || resv_addr_cells > 2 ||
            resv_size_cells < 1 || resv_size_cells > 2)
            crash("fdt: reserved-memory #address-cells=%u #size-cells=%u "
                  "unsupported\n",
                  resv_addr_cells, resv_size_cells);
        pending_resv_name = name;
        pending_resv_reg = NULL;
        pending_resv_reg_len = 0;
        pending_resv_nomap = false;
        pending_resv_disabled = false;
        pending_resv_tag = "";
    }
    if (!strncmp(name, "cpu@", 4)) {
        /* Admitted when the node closes (handle_end_node_early). */
        const char *p = name + 4;
        unsigned id = 0;
        while (*p) {
            if (*p >= '0' && *p <= '9')
                id = id * 16 + (unsigned) (*p - '0');
            else if (*p >= 'a' && *p <= 'f')
                id = id * 16 + (unsigned) (*p - 'a' + 10);
            else
                break;
            p++;
        }
        fdt_cpu_nodes++;
        pending_sstc = false;
        pending_hart_valid = 1;
        pending_hart_id = id;
        pending_hart_depth = fdt_depth;
        pending_mmu_seen = 0;
        pending_mmu_ok = 0;
        pending_status_ok = 1;
        pending_status[0] = '\0';
        /* Not gated on mmu-type: the FU740 S7 monitor (cpu@0) has none, yet
         * owns PLIC context 0, shifting every S-mode context by one.
         */
        if (id < PLIC_MAX_HARTS)
            hart_has_cpu_node[id] = 1;
    }

    /* Commit the previous node's pending device, then reset. */
    commit_pending_devices();
    node_is_plic = false;
    node_is_uart = false;
    node_is_pci = false;
    rtc_is_goldfish = false;
    pending_plic_base = 0;
    pending_plic_size = 0;
    pending_uart_base = 0;
    pending_uart_irq = 0;
    pending_rtc_base = 0;
    pending_pci_ecam = 0;
    pending_pci_ecam_size = 0;
}

/* Keep [base, base + size) out of the allocator; a no-map range is also left
 * out of init_mmu()'s RAM mappings, since firmware owns it outright (OpenSBI's
 * are PMP-protected) and a mapping invites speculative access.
 */
static void reserve_fdt_range(const char *what,
                              uint64_t base,
                              uint64_t size,
                              bool nomap,
                              const char *tag)
{
    uint64_t end = base + size;

    if (size == 0)
        return;
    if (end < base) /* wraps: reserve to the top of the address space */
        end = ~(uint64_t) 0 & ~(uint64_t) (__PAGESIZE - 1);
    /* init_mmu() unmaps whole pages, so reserve the whole pages too. */
    if (nomap) {
        base &= ~(uint64_t) (__PAGESIZE - 1);
        if (end & (__PAGESIZE - 1))
            end = (end | (__PAGESIZE - 1)) + 1;
        if (end == 0)
            end = ~(uint64_t) 0 & ~(uint64_t) (__PAGESIZE - 1);
    }
    if (base < boot_in_use_end() && end > (uint64_t) (uintptr_t) _start)
        crash("fdt: reserved %s [%lx..%lx) overlaps the kernel image, stack or "
              "boot workspace\n",
              what, (unsigned long) base, (unsigned long) end);
    kprintf("fdt: reserved %s [%lx..%lx)%s\n", what, (unsigned long) base,
            (unsigned long) end, tag);
    avoid_ram((paddr_t) base, (size_t) (end - base));
    if (!nomap)
        return;
    if (fdt_nomap_count == FDT_NOMAP_MAX)
        crash("fdt: more than %u no-map reserved ranges\n", FDT_NOMAP_MAX);
    fdt_nomap[fdt_nomap_count].start = (paddr_t) base;
    fdt_nomap[fdt_nomap_count].end = (paddr_t) end;
    fdt_nomap_count++;
}

/* A child with no reg is a dynamic allocation request, which is not served. */
static void reserve_fdt_child(void)
{
    unsigned ac = resv_addr_cells, sc = resv_size_cells;
    unsigned tuple = (ac + sc) * (unsigned) sizeof(uint32_t);
    const uint32_t *cell = pending_resv_reg;

    if (pending_resv_disabled) {
        kprintf("fdt: reserved-memory/%s is disabled, nothing reserved\n",
                pending_resv_name);
        return;
    }
    if (!pending_resv_reg) {
        kprintf("fdt: reserved-memory/%s has no reg, nothing reserved\n",
                pending_resv_name);
        return;
    }
    if (pending_resv_reg_len % tuple)
        kprintf("fdt: reserved-memory/%s reg is %u bytes, not a multiple of "
                "%u\n",
                pending_resv_name, pending_resv_reg_len, tuple);
    for (unsigned i = 0; i < pending_resv_reg_len / tuple; i++) {
        reserve_fdt_range(pending_resv_name, fdt_read_cells(cell, ac),
                          fdt_read_cells(cell + ac, sc), pending_resv_nomap,
                          pending_resv_tag);
        cell += ac + sc;
    }
}

/* Bounded by totalsize in case the all-zero terminator is missing. */
static void reserve_fdt_memreserve(const struct fdt_header *fdt)
{
    const uint32_t esz = (uint32_t) sizeof(struct fdt_reserve_entry);
    uint32_t off = _BE(fdt->off_mem_rsvmap);
    uint32_t total = _BE(fdt->totalsize);

    for (; off <= total && total - off >= esz; off += esz) {
        const struct fdt_reserve_entry *e = TOPTR((uintptr_t) fdt + off);
        uint64_t base = ENDIAN_RET64(e->address);
        uint64_t size = ENDIAN_RET64(e->size);

        if (!base && !size)
            break;
        reserve_fdt_range("/memreserve/", base, size, false, "");
    }
}

/* Give a secondary hart the next logical CPU slot (board_init() seeded slot 0
 * with the boot hart), or park it if out of slots or past the PLIC table.
 */
static void admit_hart(unsigned hart)
{
    if (hart >= PLIC_MAX_HARTS)
        kprintf("fdt: hart %u parked: past the PLIC context table (%u)\n",
                hart, PLIC_MAX_HARTS);
    else if (num_cpus_detected < CONFIG_PROCESSORS_MAX)
        hart_ids[num_cpus_detected++] = hart;
    else
        kprintf("fdt: hart %u parked: no logical CPU slot "
                "(PROCESSORS_MAX=%u)\n",
                hart, CONFIG_PROCESSORS_MAX);
}

/* The boot hart's status is ignored: it is already running this kernel. */
static void handle_end_node_early(void)
{
    if (pending_hart_valid && fdt_depth == pending_hart_depth) {
        int boot = (pending_hart_id == (unsigned) _boot_a0);

        if (pending_mmu_seen && pending_mmu_ok && !pending_status_ok) {
            if (boot)
                kprintf("fdt: hart %u is the boot hart, status=%s ignored\n",
                        pending_hart_id, pending_status);
            else
                kprintf("fdt: hart %u withheld (status=%s)\n",
                        pending_hart_id, pending_status);
        }
        if (pending_mmu_seen && pending_mmu_ok && pending_status_ok && !boot)
            admit_hart(pending_hart_id);
        pending_hart_valid = 0;
    }
    if (in_resv_child())
        reserve_fdt_child();
    else if (in_resv && fdt_depth == RESV_DEPTH)
        in_resv = false;
    if (fdt_depth)
        fdt_depth--;
}

#define WORD_AT(x) ENDIAN_RET32(*((uint32_t *) x))
#define DWORD_AT(x) ENDIAN_RET64(*((uint64_t *) x))

static void handle_property_early(const char *node,
                                  const char *prop,
                                  void *data,
                                  const unsigned datalen)
{
    /* A /reserved-memory child is consumed here so a name such as
     * "memory@..." never reaches the matches below.
     */
    if (data && datalen == sizeof(uint32_t) &&
        (fdt_depth == 1 || (in_resv && fdt_depth == RESV_DEPTH))) {
        unsigned *ac = fdt_depth == 1 ? &root_addr_cells : &resv_addr_cells;
        unsigned *sc = fdt_depth == 1 ? &root_size_cells : &resv_size_cells;

        if (!strcmp(prop, "#address-cells"))
            *ac = WORD_AT(data);
        else if (!strcmp(prop, "#size-cells"))
            *sc = WORD_AT(data);
    }
    if (in_resv_child()) {
        if (!strcmp(prop, "reg") && data) {
            pending_resv_reg = data;
            pending_resv_reg_len = datalen;
        } else if (!strcmp(prop, "no-map")) {
            pending_resv_nomap = true;
            pending_resv_tag = " no-map";
        } else if (!strcmp(prop, "reusable") && !pending_resv_nomap) {
            pending_resv_tag = " reusable";
        } else if (!strcmp(prop, "status") && data) {
            pending_resv_disabled =
                strcmp(data, "okay") != 0 && strcmp(data, "ok") != 0;
        }
        return;
    }

    if (node[0] == '\0' && data && datalen > 0) {
        if (!strcmp(prop, "model") && !board_model[0])
            fdt_copy_str(board_model, sizeof(board_model), data, datalen);
        else if (!strcmp(prop, "compatible") && !board_compatible[0])
            fdt_copy_str(board_compatible, sizeof(board_compatible), data,
                         datalen);
    }

    if (!strcmp(node, "chosen")) {
        if (!strcmp(prop, "bootargs")) {
            size_t n = strlen(data);
            if (n >= CONFIG_MAX_BOOTLINE_SIZE)
                crash(
                    "Boot command line is too long (%d bytes, maximum %d bytes "
                    "allowed)\n",
                    n, CONFIG_MAX_BOOTLINE_SIZE - 1);
            strcpy(boot_command_line, data);
            kprintf("Boot command line: %s\n", boot_command_line);
        } else if (!strcmp(prop, "linux,initrd-start")) {
            initramfs_phys_start = (datalen == sizeof(uint64_t))
                                       ? ENDIAN_RET64(*(uint64_t *) data)
                                       : WORD_AT(data);
        } else if (!strcmp(prop, "linux,initrd-end")) {
            initramfs_phys_end = (datalen == sizeof(uint64_t))
                                     ? ENDIAN_RET64(*(uint64_t *) data)
                                     : WORD_AT(data);
        }
    } else if (!strcmp(node, "cpus") && !strcmp(prop, "timebase-frequency")) {
        if (datalen == sizeof(uint32_t)) {
            kopt.timebase_freq = WORD_AT(data);
            LOGF_D("timebase frequency: %lu Hz\n", kopt.timebase_freq);
        }
    } else if (!strncmp(node, "cpu@", 4)) {
        if (!strcmp(prop, "mmu-type") && pending_hart_valid && datalen > 0) {
            pending_mmu_seen = 1;
            pending_mmu_ok = (strcmp((const char *) data, "riscv,none") != 0);
            if (pending_hart_id < PLIC_MAX_HARTS)
                hart_has_mmu[pending_hart_id] = pending_mmu_ok;
            if (!pending_mmu_ok)
                kprintf("cpu@%u: skipped (mmu-type=%s)\n", pending_hart_id,
                        (const char *) data);
        } else if (!strcmp(prop, "status") && pending_hart_valid) {
            /* An empty or malformed status is not "okay": withhold. */
            fdt_copy_str(pending_status, sizeof(pending_status), data,
                         data ? datalen : 0);
            pending_status_ok = !strcmp(pending_status, "okay") ||
                                !strcmp(pending_status, "ok");
        } else if (!strcmp(prop, "riscv,isa-extensions") && datalen > 0) {
            if (ns_list_index(data, datalen, "sstc") >= 0)
                fdt_note_sstc();
        } else if (!strcmp(prop, "riscv,isa") && datalen > 0) {
            if (fdt_isa_has(data, datalen, "sstc"))
                fdt_note_sstc();
            if (!cpu_isa_string[0])
                fdt_copy_str(cpu_isa_string, sizeof(cpu_isa_string), data,
                             datalen);
        } else if (!strcmp(prop, "compatible") && !cpu_compatible[0] &&
                   datalen > 0) {
            fdt_copy_str(cpu_compatible, sizeof(cpu_compatible), data, datalen);
        }
    } else if (!strncmp(node, "rtc@", 4)) {
        if (!strcmp(prop, "compatible") && datalen > 0) {
            rtc_is_goldfish =
                !strcmp((const char *) data, "google,goldfish-rtc");
        }
        if (!strcmp(prop, "reg") && datalen >= 16)
            pending_rtc_base = fdt_read_cells(data, 2);
        commit_pending_devices();
    } else if (!strncmp(node, "plic@", 5) ||
               !strncmp(node, "interrupt-controller@", 21)) {
        /* Without RISCV_PLIC a PLIC node is never adopted. */
#ifdef CONFIG_RISCV_PLIC
        if (!strcmp(prop, "compatible") && datalen > 0) {
            node_is_plic = (compat_match(data, datalen, "sifive,plic", 11) ||
                            compat_match(data, datalen, "riscv,plic", 10));
        }
#endif
        if (!strcmp(prop, "reg") && datalen >= 16) {
            pending_plic_base = fdt_read_cells(data, 2);
            pending_plic_size = fdt_read_cells((uint32_t *) data + 2, 2);
        }
        commit_pending_devices();
    } else if (!strncmp(node, "clint@", 6)) {
        if (!strcmp(prop, "reg") && datalen >= 16) {
            clint_base = fdt_read_cells(data, 2);
            LOGF_D("CLINT at %#lx\n", (unsigned long) clint_base);
        }
    } else if ((!strncmp(node, "serial@", 7) || !strncmp(node, "uart@", 5)) &&
               !uart_base) {
        /* The first ns16550 serial@ / uart@ node is the console. */
        if (!strcmp(prop, "compatible") && datalen > 0) {
            const char *s = (const char *) data;
            node_is_uart = (!strncmp(s, "ns16550", 7));
        }
        if (!strcmp(prop, "reg") && datalen >= 16)
            pending_uart_base = fdt_read_cells(data, 2);
        if (!strcmp(prop, "interrupts") && datalen >= 4)
            pending_uart_irq = WORD_AT(data);
        commit_pending_devices();
    } else if (fdt_depth == 2 && !strncmp(node, "memory@", 7) &&
               !ram_phys_start) {
        if (!strcmp(prop, "reg") && datalen >= 16) {
            uint64_t *ptr = data;
            ram_phys_start = ENDIAN_RET64(ptr[0]);
            ram_phys_end = ram_phys_start + ENDIAN_RET64(ptr[1]);
            LOGF_D("RAM starts at %#lx\n", (unsigned long) ram_phys_start);
        }
    } else if (!strncmp(node, "pci@", 4) || !strncmp(node, "pcie@", 5)) {
        /* Shows with -v what a U740 U-Boot DTB exposes. */
        LOGF_D("fdt: pcie node '%s' prop '%s' datalen %u\n", node, prop,
               (unsigned) datalen);
        if (!strcmp(prop, "compatible") && datalen > 0) {
            node_is_pci =
                (compat_match(data, datalen, "pci-host-ecam", 13) ||
                 compat_match(data, datalen, "sifive,fu740-pcie", 17));
            if (node_is_pci)
                fdt_copy_str(pci_fdt.compatible, sizeof(pci_fdt.compatible),
                             data, datalen);
        }
        if (!strcmp(prop, "reg") && datalen >= 16) {
            uint32_t *cells = data;
            unsigned nreg = (unsigned) (datalen / 16);
            if (nreg > MAX_PCI_REG_ENTRIES)
                nreg = MAX_PCI_REG_ENTRIES;
            for (unsigned i = 0; i < nreg; i++) {
                pending_pci_reg[i].base = fdt_read_cells(cells + i * 4, 2);
                pending_pci_reg[i].size = fdt_read_cells(cells + i * 4 + 2, 2);
            }
            pending_pci_reg_count = nreg;
            /* reg[0] until reg-names says otherwise. */
            pending_pci_ecam = pending_pci_reg[0].base;
            pending_pci_ecam_size = pending_pci_reg[0].size;
        }
        if (!strcmp(prop, "reg-names") && datalen > 0)
            pending_pci_reg_names_len = fdt_copy_str(
                pending_pci_reg_names, sizeof(pending_pci_reg_names), data,
                datalen);
        if (!strcmp(prop, "interrupts") && datalen > 0) {
            unsigned n = (unsigned) (datalen / sizeof(uint32_t));
            if (n > MAX_PCI_INTERRUPTS)
                n = MAX_PCI_INTERRUPTS;
            uint32_t *cells = data;
            for (unsigned i = 0; i < n; i++)
                pending_pci_interrupts[i] = ENDIAN_RET32(cells[i]);
            pending_pci_interrupts_count = n;
        }
        if (!strcmp(prop, "interrupt-names") && datalen > 0)
            pending_pci_irq_names_len = fdt_copy_str(
                pending_pci_irq_names, sizeof(pending_pci_irq_names), data,
                datalen);
        /* "ranges" entries are 7 cells: flags, pci addr, cpu addr, size. In
         * the IEEE 1275 PCI flags, bit 30 is prefetchable and bits 25..24 the
         * space (01 I/O, 10 MEM32, 11 MEM64); 00 is config space, skipped.
         */
        if (!strcmp(prop, "ranges") && datalen >= 28 &&
            pci_fdt.num_windows == 0) {
            unsigned entry_cells = 7;
            unsigned nentries =
                (unsigned) (datalen / (entry_cells * sizeof(uint32_t)));
            uint32_t *cells = data;

            for (unsigned i = 0;
                 i < nentries && pci_fdt.num_windows < MAX_PCI_WINDOWS; i++) {
                uint32_t *e = cells + i * entry_cells;
                uint32_t of_flags = ENDIAN_RET32(e[0]);
                uint64_t pci_addr = fdt_read_cells(e + 1, 2);
                uint64_t cpu_addr = fdt_read_cells(e + 3, 2);
                uint64_t size = fdt_read_cells(e + 5, 2);
                uint32_t ss = (of_flags >> 24) & 0x03;
                uint32_t hwi_flags = 0;

                if (ss == 0x01)
                    hwi_flags = HWI_PCI_WINDOW_IO;
                else if (ss == 0x02 || ss == 0x03)
                    hwi_flags = HWI_PCI_WINDOW_MEM;
                if (of_flags & (1U << 30))
                    hwi_flags |= HWI_PCI_WINDOW_PREFETCH;

                if (hwi_flags == 0)
                    continue;

                unsigned w = pci_fdt.num_windows++;
                pci_fdt.windows[w].pci_addr = pci_addr;
                pci_fdt.windows[w].cpu_addr = cpu_addr;
                pci_fdt.windows[w].size = size;
                pci_fdt.windows[w].flags = hwi_flags;
                LOGF_D(
                    "PCIe window %u: flags=%02x cpu=%#lx pci=%#lx size=%#lx\n",
                    w, pci_fdt.windows[w].flags, (unsigned long) cpu_addr,
                    (unsigned long) pci_addr, (unsigned long) size);
            }
        }
        /* INTA is the first interrupt-map entry with pin 1. */
        if (!strcmp(prop, "interrupt-map") && datalen >= 40 &&
            !pci_fdt.irq_base) {
            uint32_t *cells = data;
            /* dev_hi dev_mid dev_lo pin phandle irq (QEMU virt and FU740). */
            if (datalen >= 6 * sizeof(uint32_t)) {
                uint32_t pin = ENDIAN_RET32(cells[3]);
                uint32_t irq = ENDIAN_RET32(cells[5]);
                if (pin == 1) {
                    pci_fdt.irq_base = irq;
                    LOGF_D("PCIe INTA IRQ = %u\n", irq);
                }
            }
        }
        /* Re-run on every property, last write wins, so the result is right
         * whichever of reg / reg-names (interrupts / interrupt-names) comes
         * first.
         */
        if (node_is_pci && pending_pci_reg_count > 0) {
            int cfg_idx = ns_list_index(pending_pci_reg_names,
                                        pending_pci_reg_names_len, "config");
            int dbi_idx = ns_list_index(pending_pci_reg_names,
                                        pending_pci_reg_names_len, "dbi");
            unsigned ecam_i = 0;
            if (cfg_idx >= 0 && (unsigned) cfg_idx < pending_pci_reg_count)
                ecam_i = (unsigned) cfg_idx;
            pci_fdt.ecam_base = pending_pci_reg[ecam_i].base;
            pci_fdt.ecam_size = pending_pci_reg[ecam_i].size;
            if (dbi_idx >= 0 && (unsigned) dbi_idx < pending_pci_reg_count) {
                pci_fdt.dbi_base = pending_pci_reg[(unsigned) dbi_idx].base;
                pci_fdt.dbi_size = pending_pci_reg[(unsigned) dbi_idx].size;
            }
        }
        if (node_is_pci && pending_pci_interrupts_count > 0) {
            int msi_idx = ns_list_index(pending_pci_irq_names,
                                        pending_pci_irq_names_len, "msi");
            int inta_idx = ns_list_index(pending_pci_irq_names,
                                         pending_pci_irq_names_len, "inta");
            if (msi_idx >= 0 &&
                (unsigned) msi_idx < pending_pci_interrupts_count)
                pci_fdt.msi_irq = pending_pci_interrupts[msi_idx];
            if (inta_idx >= 0 &&
                (unsigned) inta_idx < pending_pci_interrupts_count)
                pci_fdt.irq_base = pending_pci_interrupts[(unsigned) inta_idx];
        }
    }
}

void parse_fdt(size_t *fdt_size)
{
    const struct fdt_header *fdt = fdt_addr;
    struct fdt_node_header *node =
        TOPTR((uintptr_t) fdt + _BE(fdt->off_dt_struct));
    const char *values = TOPTR((uintptr_t) fdt + _BE(fdt->off_dt_strings));
    const char *curr_node = "";
#ifdef CONFIG_FDT_DEBUG
    int indent_lvl = 0;
#endif
    bool finished = false;

    do {
        uint32_t tag = _BE(node->tag);

        switch (tag) {
        case FDT_NOP:
            INCPTR(node, FDT_TAGSIZE);
            break;

        case FDT_BEGIN_NODE:
            curr_node = node->name;
            TRACETAG("Node: %s\n", curr_node);
            if (fdt_handle_node_cb)
                fdt_handle_node_cb(curr_node);
            INCPTR(node, FDT_TAGSIZE + strlen(node->name) + 1);
            node = TOPTR(FDT_TAGALIGN((uintptr_t) node));
            if (_BE(node->tag) == FDT_END) {
                crash("Invalid tag %d in FDT\n", tag);
            }
            IF_FDT_DEBUG(indent_lvl += 2);
            break;

        case FDT_PROP: {
            struct fdt_property *prop = TOPTR(node);
            unsigned len = _BE(prop->len);
            unsigned offset = _BE(prop->nameoff);

#ifdef CONFIG_FDT_DEBUG
            if (kopt.loglevel >= 2) {
                for (int _i = 0; _i < indent_lvl; _i++)
                    kprintf(" ");
                kprintf("PROP: name=%s, len=%d", values + offset, len);
                if (*(char *) prop->data)
                    kprintf(", string=%s\n", prop->data);
                else
                    kprintf("\n");
            }
#endif
            if (fdt_handle_property_cb)
                fdt_handle_property_cb(curr_node, values + offset,
                                       len ? prop->data : NULL, len);

            INCPTR(node, sizeof(*prop));
            INCPTR(node, len);
            node = TOPTR(FDT_TAGALIGN((uintptr_t) node));
            break;
        }

        case FDT_END_NODE:
            TRACETAG("(END Node)\n");
            if (fdt_handle_end_node_cb)
                fdt_handle_end_node_cb();
            INCPTR(node, FDT_TAGSIZE);
            if (_BE(node->tag) == FDT_PROP) {
                crash("\nInvalid tag %d in FDT\n", tag);
            }
            IF_FDT_DEBUG(indent_lvl -= 2);
            break;

        case FDT_END:
            TRACETAG("(END FDT)\n");
            if (fdt_size)
                *fdt_size = ROUND(_BE(fdt->totalsize), __PAGESIZE);
            finished = 1;
            break;

        default:
            crash("Unknown tag %d in FDT @ %#p\n", tag, &node->tag);
            break;
        }
    } while (!finished);
}

void board_init(void)
{
    for (int i = 0; i < 79; i++)
        sbi_ecall_console_putc('=');
    sbi_ecall_console_puts("\n\n");

    fdt_addr = (void *) _boot_a1;
    const struct fdt_header *fdt = fdt_addr;

    LOGF_D("Boot hart %d, FDT @ %#P\n", _boot_a0, fdt_addr);

    avoid_ram((paddr_t) _start, (size_t) (_end - _start));

    if (_BE(fdt->magic) != FDT_MAGIC) {
        crash("FDT not detected, cannot continue.\n");
    }

    LOGF_D("Devicetree version %d\n", _BE(fdt->version));

    fdt_handle_node_cb = handle_node_early;
    fdt_handle_end_node_cb = handle_end_node_early;
    fdt_handle_property_cb = handle_property_early;
    fdt_depth = 0;
    /* The boot hart is logical CPU 0 whatever its cpu@ node says. */
    if ((unsigned) _boot_a0 >= PLIC_MAX_HARTS)
        crash("boot hart %u is past the PLIC context table (%u)\n",
              (unsigned) _boot_a0, PLIC_MAX_HARTS);
    hart_ids[0] = (unsigned) _boot_a0;
    num_cpus_detected = 1;
    parse_fdt(&fdt_size);
    /* A ramdisk range given with one end only, or backwards, is no ramdisk. */
    if (initramfs_phys_end <= initramfs_phys_start)
        initramfs_phys_start = initramfs_phys_end = 0;
    fdt_handle_end_node_cb = NULL;
    reserve_fdt_memreserve(fdt);

    /* Assumes the Linux/SBI convention: contexts in hart order, one (M) or
     * two (M, S) per hart by whether it has an MMU. Before init_intrinfo.
     */
    {
        unsigned ctx = 0;
        for (unsigned h = 0; h < PLIC_MAX_HARTS; h++)
            plic_s_ctx[h] = ~0u;
        for (unsigned h = 0; h < PLIC_MAX_HARTS; h++) {
            if (!hart_has_cpu_node[h])
                continue;
            if (hart_has_mmu[h]) {
                plic_s_ctx[h] = ctx + 1;
                ctx += 2;
            } else {
                ctx += 1;
            }
        }
    }

    /* OpenSBI lives below _start, and the FDT may reserve only part of it. */
    volatile paddr_t start_pa = (paddr_t) _start;
    if (ram_phys_start && ram_phys_start < start_pa)
        avoid_ram(ram_phys_start, (size_t) (start_pa - ram_phys_start));

    if (board_model[0])
        kprintf("Board: %s\n", board_model);
    if (board_compatible[0])
        kprintf("Compatible: %s\n", board_compatible);
    LOGF_D("FDT size: %d bytes\n", fdt_size);

    /* hardware_init() takes the ramdisk out of the RAM list, but the first
     * allocations come before that.
     */
    if (initramfs_phys_start) {
        LOGF_D("Initramfs archive (initramfs) at %p - %p\n",
               initramfs_phys_start, initramfs_phys_end);
        avoid_ram(initramfs_phys_start,
                  initramfs_phys_end - initramfs_phys_start);
    }

    avoid_ram((paddr_t) fdt_addr, fdt_size);
}

unsigned board_smp_num_cpu(void)
{
    return num_cpus_detected;
}

/* Before init_mmu(): the RTC is read at its PA. goldfish-rtc holds epoch
 * nanoseconds at 0x00 (low) and 0x04 (high).
 */
uint64_t rtc_boot_time;

void read_rtc_boot_time(void)
{
    if (rtc_base == 0)
        return;

    volatile uint32_t *rtc = (volatile uint32_t *) rtc_base;
    uint32_t lo = rtc[0];
    uint32_t hi = rtc[1];

    rtc_boot_time = goldfish_rtc_seconds(lo, hi);
    kprintf("RTC: boot time = %lu (Unix epoch)\n",
            (unsigned long) rtc_boot_time);
}
