/* SPDX-License-Identifier: Apache-2.0 */
#include <startup.h>
#include <startup-api.h>
#include <paging.h>
#include <aarch64-board.h>
#ifdef CONFIG_ARM64_VIRT
#include <gicv2.h>
#include <sys/fdt.h>
#endif
#include <arch/pcpu.h>
#include <runtime.h>
#include <cpu-inline.h>
struct kernel_options kopt = KERNEL_OPTIONS_INIT;
unsigned paddr_bits;
bool secure_system;
uint64_t _boot_a0;
unsigned hart_ids[CONFIG_PROCESSORS_MAX];
paddr_t ram_phys_start = ARM64_RAM_BASE;
paddr_t ram_phys_end = ARM64_RAM_BASE + ARM64_RAM_SIZE;
paddr_t uart_base = ARM64_UART;
#ifdef CONFIG_ARM64_VIRT
/* QEMU places the device tree halfway through this machine's RAM. */
_Static_assert(ARM64_INITRAMFS + AARCH64_INITRAMFS_SIZE <=
                   ARM64_RAM_BASE + ARM64_RAM_SIZE / 2,
               "initramfs overlaps QEMU device tree");
#else
_Static_assert(ARM64_INITRAMFS + AARCH64_INITRAMFS_SIZE <=
                   ARM64_RAM_BASE + ARM64_RAM_SIZE,
               "initramfs extends past the RAM given to RTMux");
#endif
paddr_t initramfs_phys_start = ARM64_INITRAMFS;
paddr_t initramfs_phys_end = ARM64_INITRAMFS + AARCH64_INITRAMFS_SIZE;
void *fdt_addr;
size_t fdt_size;
char boot_command_line[CONFIG_MAX_BOOTLINE_SIZE] = "rtmux";
char boot_command_line_orig[CONFIG_MAX_BOOTLINE_SIZE] = "rtmux";
static char *boot_argv[] = {boot_command_line, NULL};
int errno;
int *__get_errno_ptr(void)
{
    return &errno;
}
size_t __stackavail(void)
{
    return (size_t) -1;
}
static volatile uint32_t *uart = (void *) (KERNEL_VIRT_BASE + ARM64_UART);
static void pl011_putc(int c)
{
    if (c == '\n')
        pl011_putc('\r');
    while (uart[0x18 / 4] & (1u << 5))
        __asm__ volatile("yield");
    uart[0] = (unsigned char) c;
}

/* Kernel diagnostics and user dbgprint share this UART. Serialize each buffer
 * below both callers so their bytes cannot interleave. Disable local IRQs
 * before acquiring the lock: a timer diagnostic can use this same path.
 */
static unsigned console_write_lock;
void cpu_console_write(const char *s, unsigned long n)
{
    unsigned long flags = cpu_irq_save();
    while (__atomic_exchange_n(&console_write_lock, 1, __ATOMIC_ACQUIRE))
        __asm__ volatile("yield" ::: "memory");
    while (n--)
        pl011_putc(*s++);
    __atomic_store_n(&console_write_lock, 0, __ATOMIC_RELEASE);
    cpu_irq_restore(flags);
}
int cpu_console_getc(void)
{
    extern int aarch64_console_irq_owned(void);

    /* /dev/text's type-ahead watcher must not steal bytes from a native UART
     * driver. The last IRQ detachment restores polling, including on SIGKILL.
     */
    if (aarch64_console_irq_owned())
        return -1;
    return uart[0x18 / 4] & (1u << 4) ? -1 : (int) (uart[0] & 255);
}
unsigned board_smp_num_cpu(void)
{
    return CONFIG_PROCESSORS_MAX < 4 ? CONFIG_PROCESSORS_MAX : 4;
}
unsigned arch_max_paddr_bits(void)
{
    return 32;
}
int cpu_handle_common_option(int opt)
{
    (void) opt;
    return 0;
}
void *startup_memory_map(unsigned n, paddr_t p, unsigned f)
{
    (void) n;
    (void) f;
    return (void *) (uintptr_t) p;
}
void startup_memory_unmap(void *p)
{
    (void) p;
}
void init_raminfo(void)
{
    add_ram(ARM64_RAM_BASE + 0x1000, ARM64_RAM_SIZE - 0x1000);
}
void init_asinfo(unsigned mem)
{
    as_add(ARM64_IO_BASE, ARM64_IO_END - 1, AS_ATTR_DEV, "io", mem);
}
void init_clocks(void)
{
    __asm__ volatile("mrs %0,cntfrq_el0" : "=r"(kopt.timebase_freq));
    if (!kopt.timebase_freq)
        crash("CNTFRQ_EL0 is zero\n");
}
void read_rtc_boot_time(void) {}
void print_syspage(void) {}
void init_cpuinfo(void)
{
    set_syspage_section(&lsp.cpuinfo,
                        sizeof(struct cpuinfo_entry) * lsp.syspage.p->num_cpu);
    struct cpuinfo_entry *c = lsp.cpuinfo.p;
    for (unsigned i = 0; i < lsp.syspage.p->num_cpu; i++) {
        memset(&c[i], 0, sizeof(c[i]));
        c[i].cpu = i;
        c[i].name = (uint16_t) add_string("ARM Cortex-A53");
        c[i].flags = CPU_FLAG_MMU | CPU_FLAG_FPU;
        c[i].data_cache = c[i].ins_cache = CACHE_LIST_END;
    }
}
void init_hwinfo(void)
{
    unsigned bus = hwibus_add(HWI_ITEM_BUS_INTERNAL, 0);
    unsigned dev = hwidev_add("pl011", 0, bus);
    hwitag_add_location(dev, ARM64_UART, 0x1000, 0, HWI_ADDRSPACE_MEMORY);
    hwitag_add_irq(dev, ARM64_UART_IRQ);
#ifndef CONFIG_ARM64_VIRT
    dev = hwidev_add("bcm2835-system-timer", 0, bus);
    hwitag_add_location(dev, 0x3f003000, 0x1000, 0, HWI_ADDRSPACE_MEMORY);
    hwitag_add_irq(dev,
                   3); /* compare 3; architectural timer handles scheduling */
#endif
}
void init_qtime(void)
{
    set_syspage_section(&lsp.qtime, sizeof(struct qtime_entry));
    systime_t *q = lsp.qtime.p;
    memset(q, 0, sizeof(*q));
    q->cycles_per_sec = kopt.timebase_freq;
    q->timer_rate = 1000000000UL / kopt.timebase_freq;
    if (1000000000UL % kopt.timebase_freq)
        kprintf(
            "init_qtime: %lu Hz has a fractional ns period; time will drift\n",
            (unsigned long) kopt.timebase_freq);
    q->timer_scale = -9;
    q->intr = ARM64_TIMER_IRQ;
    q->epoch = 1970;
    kprintf("init_qtime: cycles_per_sec=%lu timer_rate=%lu intr=%u\n",
            (unsigned long) q->cycles_per_sec, (unsigned long) q->timer_rate,
            q->intr);
}
extern void aarch64_vectors(void);
void init_traps(void)
{
    __asm__ volatile("msr vbar_el1,%0; isb" ::"r"(aarch64_vectors) : "memory");
}
void init_cpu(void)
{
#ifdef CONFIG_ARM64_VIRT
    gic_init_cpu();
#else
    unsigned cpu = get_cpunum();
    *(volatile uint32_t *) (KERNEL_VIRT_BASE + 0x40000040 + 4 * cpu) = 8;
    *(volatile uint32_t *) (KERNEL_VIRT_BASE + 0x40000050 + 4 * cpu) = 1;
#endif
}
void cpu_interrupt_init(unsigned n)
{
    (void) n;
}
#ifdef CONFIG_ARM64_VIRT
/* QEMU passes the device tree in x0. Copy /chosen/bootargs before the
 * startup allocator reuses the memory holding the tree.
 */
static void read_boot_cmdline(paddr_t args)
{
    const struct fdt_header *fdt = (void *) (KERNEL_VIRT_BASE + args);
    if (args < ARM64_RAM_BASE || args > ram_phys_end - sizeof(*fdt) ||
        ENDIAN_RET32(fdt->magic) != FDT_MAGIC)
        return;

    size_t size = ENDIAN_RET32(fdt->totalsize);
    size_t pos = ENDIAN_RET32(fdt->off_dt_struct);
    size_t strings = ENDIAN_RET32(fdt->off_dt_strings);
    size_t len = ENDIAN_RET32(fdt->size_dt_struct);
    size_t names = ENDIAN_RET32(fdt->size_dt_strings);
    if (size > ram_phys_end - args || pos > size || len > size - pos ||
        strings > size || names > size - strings)
        return;

    const char *dt = (const char *) fdt;
    size_t end = pos + len;
    unsigned depth = 0;
    bool chosen = false;
    while (pos + 4 <= end) {
        unsigned tag = ENDIAN_RET32(*(const uint32_t *) (dt + pos));
        pos += 4;
        if (tag == FDT_BEGIN_NODE) {
            if (++depth == 2)
                chosen = end - pos >= sizeof("chosen") &&
                         !memcmp(dt + pos, "chosen", sizeof("chosen"));
            while (pos < end && dt[pos])
                pos++;
            pos++;
        } else if (tag == FDT_END_NODE) {
            if (!depth)
                return;
            depth--;
        } else if (tag == FDT_PROP && end - pos >= 8) {
            size_t n = ENDIAN_RET32(*(const uint32_t *) (dt + pos));
            size_t off = ENDIAN_RET32(*(const uint32_t *) (dt + pos + 4));
            pos += 8;
            if (n > end - pos)
                return;
            if (chosen && depth == 2 && off + sizeof("bootargs") <= names &&
                !memcmp(dt + strings + off, "bootargs", sizeof("bootargs"))) {
                if (n && n <= sizeof(boot_command_line_orig) &&
                    !dt[pos + n - 1])
                    memcpy(boot_command_line_orig, dt + pos, n);
                return;
            }
            pos += n;
        } else if (tag != FDT_NOP) {
            return;
        }
        pos = (pos + 3) & ~3UL;
    }
}
#else
/* QEMU's direct boot passes its bounded ATAG list at physical 0x100. */
static void read_boot_cmdline(paddr_t args)
{
    if (args != 0x100)
        return;
    const uint32_t *tag = (const uint32_t *) (KERNEL_VIRT_BASE + args);
    const uint32_t *end = tag + 1024;

    if (tag[1] != 0x54410001) /* ATAG_CORE */
        return;
    while (end - tag >= 2 && tag[0] >= 2 && tag[0] <= (unsigned) (end - tag)) {
        if (tag[1] == 0x54410009) { /* ATAG_CMDLINE */
            const char *text = (const char *) (tag + 2);
            size_t cap = (tag[0] - 2) * sizeof(*tag);
            size_t n = 0;

            while (n < cap && text[n])
                n++;
            if (n < cap && n < sizeof(boot_command_line_orig))
                memcpy(boot_command_line_orig, text, n + 1);
            return;
        }
        tag += tag[0];
    }
}
#endif

void startup_entry(paddr_t args)
{
    for (unsigned cpu = 0; cpu < board_smp_num_cpu(); cpu++)
        hart_ids[cpu] = cpu;
    cpu_set_kernel_tp(&pcpu_array[0]);
    pcpu_array[0].pc_cpu = 0;
    init_traps();
    kprintf("\nRTMux " ARCH_MACHINE_STRING "\n");
    paddr_bits = 32;
    _argc = 1;
    _argv = boot_argv;
    avoid_ram(STARTUP_V2P(_start), (size_t) (_end - _start));
    init_syspage_memory(ws_alloc(0x600), 0x600);
    read_boot_cmdline(args);
    set_syspage_cmdline(boot_command_line_orig);
    set_syspage_board(ARM64_BOARD);
    extern int hardware_init(int, char **, char **);
    hardware_init(1, boot_argv, NULL);
    boot_layout_check();
    write_syspage_memory();
    kprintf("Startup complete, entering kernel...\n");
    extern void kernel_entry(struct syspage_entry *);
    kernel_entry(_syspage_ptr);
}
