/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * Monitor hart: reserved at boot (syspage_init drops it from num_processors)
 * and started via SBI HSM at _monitor_start. It is invisible to RTMux (no
 * per-CPU slot, no trap routing, no kspinlock) and only observes. It takes no
 * lock: lock words, the online mask and IPI commands are read atomically, the
 * other fields with plain loads. Output bypasses kprintf_slock.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include "sbi.h"
#include <startup-api.h> /* pci_fdt */

#define KERN_VA(pa) ((volatile void *) ((uintptr_t) (pa) + KERNEL_VIRT_BASE))

/* Every global kspinlock; add new ones here. */

struct monitor_slock {
    const char *name;
    kspinlock_t *slock;
};

extern kspinlock_t alloc_slock, global_channel_slock, as_slock,
    process_vector_slock, cred_slock, limits_slock, trace_slock;

extern unsigned num_processors;

/* Architectural hart ID per logical CPU, for labels only. */
extern unsigned hart_ids[];
extern unsigned in_kcall[CONFIG_PROCESSORS_MAX];
extern process_t *kernel_threads_prp;
extern vector_t process_vector;

static const struct monitor_slock monitor_slocks[] = {
    {"alloc", &alloc_slock}, {"global_channel", &global_channel_slock},
    {"as", &as_slock},       {"procvec", &process_vector_slock},
    {"cred", &cred_slock},   {"limits", &limits_slock},
    {"trace", &trace_slock},
};
#define N_SLOCKS (sizeof(monitor_slocks) / sizeof(monitor_slocks[0]))


/* PCI 16550 (QEMU pci-serial, 1b36:0002): find it in ECAM, assign BAR0 inside
 * an FDT PCI window, and write the register block directly.
 */

#define PCI_VENDOR_OFF 0x00
#define PCI_DEVICE_OFF 0x02
#define PCI_COMMAND_OFF 0x04
#define PCI_BAR0_OFF 0x10

#define PCI_CMD_IO 0x0001
#define PCI_CMD_MEM 0x0002
#define PCI_CMD_BM 0x0004

#define QEMU_PCI_SERIAL_VENDOR 0x1b36
#define QEMU_PCI_SERIAL_DEVICE 0x0002

#define UART_THR 0
#define UART_LSR 5
#define UART_LSR_THRE 0x20 /* TX holding empty */
#define UART_LSR_TEMT 0x40 /* TX shift register empty */

static volatile uint8_t *uart_mmio;

static inline uint32_t mmio_r32(volatile uint32_t *p)
{
    return *p;
}
static inline void mmio_w32(volatile uint32_t *p, uint32_t v)
{
    *p = v;
}
static inline uint16_t mmio_r16(volatile uint16_t *p)
{
    return *p;
}
static inline void mmio_w16(volatile uint16_t *p, uint16_t v)
{
    *p = v;
}

/* Config-space VA of the first (vendor, device) match in ECAM, or NULL. */
static volatile uint8_t *find_pci_device(uint16_t vendor, uint16_t device)
{
    if (pci_fdt.ecam_base == 0 || pci_fdt.ecam_size == 0)
        return 0;
    volatile uint8_t *ecam = KERN_VA(pci_fdt.ecam_base);
    for (unsigned bus = 0; bus < 4; bus++) {
        for (unsigned dev = 0; dev < 32; dev++) {
            for (unsigned func = 0; func < 8; func++) {
                volatile uint8_t *cfg =
                    ecam + (bus << 20) + (dev << 15) + (func << 12);
                uint16_t v =
                    mmio_r16((volatile uint16_t *) (cfg + PCI_VENDOR_OFF));
                if (v == 0xffff)
                    continue;
                uint16_t d =
                    mmio_r16((volatile uint16_t *) (cfg + PCI_DEVICE_OFF));
                if (v == vendor && d == device)
                    return cfg;
            }
        }
    }
    return 0;
}

/* Pick a BAR slot: *out_pci_addr goes in the BAR, *out_cpu_addr is the CPU
 * address for MMIO.
 *
 * Returns 1 on success.
 */
static int pick_bar_addr(unsigned is_io, uint64_t *out_pci, uint64_t *out_cpu)
{
    /* windows[].flags: HWI_PCI_WINDOW_* (0x01 = I/O, 0x02 = MEM). */
    for (unsigned i = 0; i < pci_fdt.num_windows; i++) {
        uint32_t flags = pci_fdt.windows[i].flags;
        unsigned win_is_io = (flags & 0x01u) ? 1 : 0;
        unsigned win_is_mem = (flags & 0x02u) ? 1 : 0;
        if (is_io ? !win_is_io : !win_is_mem)
            continue;

        /* 0x1000 leaves the window bottom to userland's PCI server. */
        uint64_t off = 0x1000;
        *out_pci = pci_fdt.windows[i].pci_addr + off;
        *out_cpu = pci_fdt.windows[i].cpu_addr + off;
        return 1;
    }
    return 0;
}

/* Set up the pci-serial UART; returns 1 with uart_mmio set on success. */
static int monitor_init_uart(void)
{
    volatile uint8_t *cfg =
        find_pci_device(QEMU_PCI_SERIAL_VENDOR, QEMU_PCI_SERIAL_DEVICE);
    if (!cfg)
        return 0;

    uint32_t bar0 = mmio_r32((volatile uint32_t *) (cfg + PCI_BAR0_OFF));
    unsigned is_io = bar0 & 0x1;

    uint64_t pci_addr, cpu_addr;
    if (!pick_bar_addr(is_io, &pci_addr, &cpu_addr))
        return 0;

    uint32_t newbar = (uint32_t) pci_addr | (is_io ? 1u : 0u);
    mmio_w32((volatile uint32_t *) (cfg + PCI_BAR0_OFF), newbar);

    uint16_t cmd = mmio_r16((volatile uint16_t *) (cfg + PCI_COMMAND_OFF));
    cmd |= (uint16_t) (is_io ? PCI_CMD_IO : PCI_CMD_MEM);
    cmd |= (uint16_t) PCI_CMD_BM;
    mmio_w16((volatile uint16_t *) (cfg + PCI_COMMAND_OFF), cmd);

    uart_mmio = KERN_VA(cpu_addr);

    /* 8N1, DLAB=0, FIFO on, interrupts off, DTR+RTS. */
    uart_mmio[3] = 0x03;
    uart_mmio[2] = 0x07;
    uart_mmio[1] = 0x00;
    uart_mmio[4] = 0x0b;

    /* QEMU virt's pci-host-ecam-generic drops CPU writes to the pci-serial I/O
     * BAR (reads work), so the direct path is disabled and output falls back to
     * the SBI console. Drop the next line to re-enable it.
     */
    uart_mmio = 0;
    return 0;
}

/* Monitor console output: PCI 16550 if available, else SBI. */
static void uart_putc(char c)
{
    if (!uart_mmio) {
        sbi_ecall_console_putc((int) (unsigned char) c);
        return;
    }
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    uart_mmio[0] = (uint8_t) c;
    __asm__ volatile("fence iorw, iorw" ::: "memory");
}

static void mon_puts(const char *s)
{
    while (*s)
        uart_putc(*s++);
}

static void mon_putc(char c)
{
    uart_putc(c);
}

/* The low digits nibbles of v in hex, zero-padded. */
static void mon_put_hex_digits(uint64_t v, int digits)
{
    for (int i = digits - 1; i >= 0; i--) {
        unsigned nib = (unsigned) (v >> (i * 4)) & 0xfu;
        mon_putc((char) (nib < 10 ? '0' + nib : 'a' + nib - 10));
    }
}

static void mon_put_hex(uint32_t v)
{
    mon_puts("0x");
    mon_put_hex_digits(v, 8);
}

static void mon_put_hex64(uint64_t v)
{
    mon_puts("0x");
    mon_put_hex_digits(v, 16);
}

static void mon_put_dec(unsigned v)
{
    char buf[12];
    int i = 0;
    if (v == 0) {
        mon_putc('0');
        return;
    }
    while (v) {
        buf[i++] = (char) ('0' + (v % 10));
        v /= 10;
    }
    while (--i >= 0)
        mon_putc(buf[i]);
}



#define MONITOR_STACK_NBYTES (16 * 1024)
static uint64_t monitor_stack[MONITOR_STACK_NBYTES / sizeof(uint64_t)]
    __attribute__((aligned(16)));
uintptr_t monitor_stack_top =
    (uintptr_t) &monitor_stack[MONITOR_STACK_NBYTES / sizeof(uint64_t)];



/* Call fn on every thread, reading the vectors lock-free (benign data races)
 * and skipping implausible counts and pointers. False if the process vector
 * looked implausible and nothing was visited.
 */
static bool mon_for_each_thread(void (*fn)(process_t *, thread_t *, void *),
                                void *arg)
{
    unsigned nproc = process_vector.nentries;

    if (nproc > 4096)
        return false;
    for (unsigned p = 0; p < nproc; p++) {
        process_t *prp = (process_t *) process_vector.vector[p];
        if (!prp || ((uintptr_t) prp & 3))
            continue;
        unsigned nth = prp->threads.nentries;
        if (nth > 4096)
            continue;
        for (unsigned t = 0; t < nth; t++) {
            thread_t *thp = (thread_t *) prp->threads.vector[t];
            if (thp && !((uintptr_t) thp & 3))
                fn(prp, thp, arg);
        }
    }
    return true;
}

/* The states the tally counts, in print order; the rest count as "?". */
static const struct {
    unsigned char state;
    char label[4];
} mon_states[] = {
    {STATE_RUNNING, " R="},   {STATE_READY, " Y="}, {STATE_SEND, " S="},
    {STATE_RECEIVE, " r="},   {STATE_REPLY, " p="}, {STATE_MUTEX, " m="},
    {STATE_CONDVAR, " c="},   {STATE_SEM, " e="},   {STATE_INTR, " i="},
    {STATE_NANOSLEEP, " n="},
};

static void mon_tally_one(process_t *prp, thread_t *thp, void *arg)
{
    unsigned *cnt = arg;
    unsigned k;

    (void) prp;
    for (k = 0; k < NUM_ELTS(mon_states); k++)
        if (mon_states[k].state == thp->state)
            break;
    cnt[k + 1]++;
    cnt[0]++;
}

/* Tally thread states. */
static void mon_dump_thread_states(void)
{
    unsigned cnt[NUM_ELTS(mon_states) + 2] = {0}; /* total, states, other */

    if (!mon_for_each_thread(mon_tally_one, cnt))
        return;
    mon_puts(" thr:tot=");
    mon_put_dec(cnt[0]);
    for (unsigned k = 0; k <= NUM_ELTS(mon_states); k++) {
        mon_puts(k < NUM_ELTS(mon_states) ? mon_states[k].label : " ?=");
        mon_put_dec(cnt[k + 1]);
    }
}

static void mon_put_tid_pid(const process_t *prp, const thread_t *thp)
{
    mon_puts("\n  t");
    mon_put_dec(thp->tid + 1);
    mon_putc('p');
    mon_put_dec((unsigned) prp->pid);
}

/* READY and DEAD are shown: a thread stuck undispatched or unreaped must not
 * hide.
 */
static void mon_blocked_one(process_t *prp, thread_t *thp, void *arg)
{
    (void) arg;
    if (thp->state == STATE_RUNNING)
        return;
    mon_put_tid_pid(prp, thp);
    mon_puts(" st");
    mon_put_dec(thp->state);
    mon_puts(" sc");
    mon_put_dec((unsigned) (thp->syscall & 0xff));
    if (thp->blocked_on) {
        mon_puts(" bo");
        mon_put_hex64((uint64_t) (uintptr_t) thp->blocked_on);
    }
}

/* Dump every blocked thread, so the wake chain can be traced backwards. */
static void mon_dump_blocked_threads(void)
{
    (void) mon_for_each_thread(mon_blocked_one, NULL);
}

static void mon_ghost_one(process_t *prp, thread_t *thp, void *arg)
{
    int *header_printed = arg;

    if (thp->state != STATE_RUNNING)
        return;

    /* Idle threads are RUNNING with no pc_curthread by design. Not
     * cpu_online(): an offline CPU's idle thread is RUNNING too.
     */
    for (unsigned i = 0; i < num_processors; i++)
        if (pcpu_array[i].pc_idle_thp == thp)
            return;

    int owner = thread_active_hart(thp);

    if (!*header_printed) {
        mon_puts("\n  -- RUNNING threads --");
        *header_printed = 1;
    }
    mon_put_tid_pid(prp, thp);
    mon_puts(" sc");
    mon_put_dec((unsigned) (thp->syscall & 0xff));
    mon_puts(" rc");
    mon_put_dec((unsigned) thp->runcpu);
    mon_puts(" pr");
    mon_put_dec((unsigned) thp->real_priority);
    mon_puts(" fl=");
    mon_put_hex((uint32_t) thp->flags);
    mon_puts(" if=");
    mon_put_hex((uint32_t) thp->internal_flags);
    mon_puts(" owner=");
    if (owner < 0) {
        mon_puts("NONE *GHOST*");
    } else {
        mon_putc('h');
        mon_put_dec(hart_ids[owner]);
        if ((unsigned) owner != thp->runcpu)
            mon_puts(" *RUNCPU-MISMATCH*");
    }
}

/* Print each STATE_RUNNING thread with the hart that has it as pc_curthread. A
 * "ghost" (owner=NONE) is a RUNNING state never cleared on switch; anything
 * waiting on it hangs.
 */
static void mon_dump_ghost_running(void)
{
    int header_printed = 0;

    (void) mon_for_each_thread(mon_ghost_one, &header_printed);
}

#if defined(CONFIG_INSTRUMENTATION)

/* Dump the trace ring as tr_dump_to_console() would, with monitor I/O so it
 * works during a stall. Header: struct[31:30] | cpu[29:24] | class[13:10] |
 * ev[9:0]. Only the last MON_TRACE_MAX_PER_BUF events per buffer are shown.
 */
#define MON_TRACE_MAX_PER_BUF 64

static const char *mon_trace_class(unsigned cl)
{
    switch (cl) {
    case 0:
        return "EMPTY  ";
    case 1:
        return "CONTROL";
    case 2:
        return "KCALL";
    case 3:
        return "INT    ";
    case 4:
        return "PR_TH  ";
    case 5:
        return "SYSTEM ";
    case 6:
        return "USER   ";
    case 7:
        return "COMM   ";
    default:
        return "???    ";
    }
}

static const char *mon_trace_struct(unsigned s)
{
    switch (s) {
    case 0:
        return "S ";
    case 1:
        return "CB";
    case 2:
        return "CC";
    case 3:
        return "CE";
    default:
        return "??";
    }
}

static void mon_dump_one_buf(const tracebuf_t *b)
{
    uint32_t n = b->h.num_events;
    if (n == 0)
        return;

    uint32_t start = 0;
    if (n > MON_TRACE_MAX_PER_BUF) {
        start = n - MON_TRACE_MAX_PER_BUF;
    }

    mon_puts("--- buf seq=");
    mon_put_dec((unsigned) b->h.seq_buff_num);
    mon_puts(" num=");
    mon_put_dec((unsigned) n);
    mon_puts(" showing=");
    mon_put_dec((unsigned) (n - start));
    mon_puts(" ---\n");

    const traceevent_t *ev = (const traceevent_t *) b->h.begin_ptr;
    for (uint32_t i = start; i < n; i++) {
        uint32_t h = ev[i].header;
        unsigned st = (h >> 30) & 0x3;
        unsigned cp = (h >> 24) & 0x3f;
        unsigned cl = (h >> 10) & 0xf;
        unsigned ec = h & 0x3ff;
        mon_puts("  [");
        mon_put_dec((unsigned) i);
        mon_puts("] cpu");
        mon_put_dec(cp);
        mon_putc(' ');
        mon_puts(mon_trace_struct(st));
        mon_putc(' ');
        mon_puts(mon_trace_class(cl));
        mon_puts(" ev=");
        mon_put_dec(ec);
        mon_puts("  ");
        mon_put_hex_digits((uint32_t) ev[i].data[0], 8);
        mon_putc(' ');
        mon_put_hex_digits((uint32_t) ev[i].data[1], 8);
        mon_putc(' ');
        mon_put_hex_digits((uint32_t) ev[i].data[2], 8);
        mon_putc('\n');
    }
}

static void mon_dump_tracebuf(void)
{
    tracebuf_t *b0 = (tracebuf_t *) trace_masks.buff_0_ptr;
    uint32_t n = trace_masks.buff_num;

    if (!b0 || n == 0) {
        mon_puts("[monitor] trace buffer not allocated\n");
        return;
    }

    mon_puts("[monitor] *** trace buffer dump (");
    mon_put_dec((unsigned) n);
    mon_puts(" buffers) ***\n");

    tracebuf_t *b = b0;
    for (uint32_t i = 0; i < n; i++) {
        mon_dump_one_buf(b);
        b = b->h.next;
        if (!b || b == b0)
            break;
    }
    mon_puts("[monitor] *** trace buffer dump end ***\n");
}
#else
static inline void mon_dump_tracebuf(void) {}
#endif

/* Time CSR; the 10 MHz assumption only sets a rough one-second cadence. */
static inline uint64_t mon_read_time(void)
{
    uint64_t t;
    __asm__ volatile("rdtime %0" : "=r"(t));
    return t;
}

void __attribute__((noreturn)) monitor_loop(void)
{
    const uint64_t period = 10000000ULL; /* 1 second @ 10 MHz */
    uint64_t deadline;
    uint64_t tick = 0;

    sbi_ecall_console_puts("\n[monitor] kthread up on captured hart\n");
    /* One-shot: memory=NULL means set_safe_as is a no-op. */
    {
        sbi_ecall_console_puts("[monitor] kernel_threads_prp->memory = ");
        if (!kernel_threads_prp) {
            sbi_ecall_console_puts("(prp NULL)");
        } else if (!kernel_threads_prp->memory) {
            sbi_ecall_console_puts("NULL  *** set_safe_as IS A NO-OP ***");
        } else {
            sbi_ecall_console_puts("non-NULL (set_safe_as OK)");
        }
        sbi_ecall_console_puts("\n");
    }

    if (monitor_init_uart()) {
        sbi_ecall_console_puts("[monitor] using direct PCI 16550 for output\n");
    } else {
        sbi_ecall_console_puts(
            "[monitor] PCI 16550 direct path disabled; using SBI console\n");
    }

    mon_puts("[monitor] watching ");
    mon_put_dec((unsigned) N_SLOCKS);
    mon_puts(" global kspinlocks\n");

    deadline = mon_read_time() + period;
    for (;;) {
        while (mon_read_time() < deadline)
            __asm__ volatile("" ::: "memory");
        deadline += period;
        tick++;


        mon_puts("[monitor t=");
        mon_put_dec((unsigned) tick);
        mon_puts("] ");
        for (unsigned i = 0; i < N_SLOCKS; i++) {
            int locked = intrspin_is_locked(&monitor_slocks[i].slock->spin);
            mon_puts(monitor_slocks[i].name);
            mon_putc('=');
            mon_putc(locked ? 'L' : 'u');
            mon_putc(' ');
        }

        /* Sched locks per CPU: L held, u unlocked, - offline. */
        uint64_t online = cpu_online_snapshot();
        mon_puts("sched=");
        for (unsigned cpu = 0; cpu < num_processors; cpu++) {
            struct dispatch_entry *dpp = pcpu_array[cpu].pc_dispatch;
            if (!cpu_in_mask(online, cpu)) {
                mon_putc('-');
                continue;
            }
            if (!dpp) {
                mon_putc('?');
                continue;
            }
            int locked = intrspin_is_locked(&dpp->lock.spin);
            mon_putc(locked ? 'L' : 'u');
        }
        mon_dump_thread_states();

        /* last_kernel_pc of a hart spinning in the kernel is its spin PC. */
        for (unsigned i = 0; i < num_processors; i++) {
            unsigned hart = i;
            thread_t *thp;

            if (!cpu_in_mask(online, hart))
                continue;
            thp = get_active_thread(hart);

            mon_puts(" h");
            mon_put_dec(hart_ids[hart]);
            mon_putc(':');
            if (!thp)
                mon_puts("NULL");
            else if (thp == pcpu_array[hart].pc_idle_thp)
                mon_puts("idle");
            else {
                mon_putc('t');
                mon_put_dec((unsigned) thp->tid + 1);
                mon_putc('p');
                mon_put_dec((unsigned) (thp->process ? thp->process->pid : 0));
                mon_putc('/');
                mon_put_dec((unsigned) thp->state);
                mon_putc('/');
                mon_put_dec((unsigned) (thp->syscall & 0xff));
            }
            mon_putc('@');
            mon_put_dec(in_kcall[hart]);
            mon_putc('|');
            mon_put_hex64(pcpu_array[hart].pc_last_kernel_pc);

            /* Last scause: 1 = SSW/IPI, 5 = STIMER. */
            mon_puts(" ipi=");
            mon_put_hex((uint32_t) atomic_load_explicit(
                &pcpu_array[hart].pc_ipicmds, memory_order_acquire));
            mon_putc('/');
            mon_put_dec((unsigned) pcpu_array[hart].pc_ipi_handler_count);
            mon_puts(" sc=");
            mon_put_hex(
                (uint32_t) (pcpu_array[hart].pc_last_scause & 0xffffffff));

            mon_puts(" asp=");
            {
                process_t *_ap = pcpu_array[hart].pc_as_prp;
                if (!_ap)
                    mon_putc('-');
                else
                    mon_put_dec((unsigned) _ap->pid);
            }
        }

        mon_dump_blocked_threads();

        mon_dump_ghost_running();
        mon_putc('\n');

        mon_dump_tracebuf();
    }
}


/* SBI HSM entry (a0 = hartid): _smpstart's MMU and stack setup without any
 * per-CPU RTMux registration, then monitor_loop at high VA.
 */
void __attribute__((naked)) _monitor_start(void)
{
    __asm__ volatile(
        "csrw sscratch, zero\n"
        "li   t0, 0x40000\n" /* SSTATUS_SUM */
        "csrs sstatus, t0\n"

        "la   t2, boot_satp_val\n"
        "ld   t2, 0(t2)\n"
        "csrw satp, t2\n"
        "sfence.vma\n"

        "la   t3, kern_va_offset\n"
        "ld   t3, 0(t3)\n"

        "la   t0, __strap_entry\n"
        "add  t0, t0, t3\n"
        "csrw stvec, t0\n"

        "la   t0, monitor_stack_top\n"
        "add  t0, t0, t3\n"
        "ld   sp, 0(t0)\n"

        "la   t0, monitor_loop\n"
        "add  t0, t0, t3\n"
        "jr   t0\n"

        "1: wfi\n"
        "   j 1b\n" ::
            :);
}
