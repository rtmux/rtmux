/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <startup.h>
#include <startup-api.h>
#include <sys/storage.h>
#include <sbi.h>
#include <paging.h>
#include <cpu-inline.h>
#include <arch/pcpu.h> /* pcpu_array[], struct pcpu */
#include <options.h>

struct kernel_options kopt = KERNEL_OPTIONS_INIT;

unsigned paddr_bits;

/* Defined in kernel/core/globals.c. */
extern char **_argv;
extern int _argc;
extern struct syspage_entry *_syspage_ptr;

bool secure_system = 0;

extern int hardware_init(int argc, char **argv, char **envv);
extern void kernel_entry(struct syspage_entry *sysp);
char boot_command_line[CONFIG_MAX_BOOTLINE_SIZE];

/* For /sys/cmdline: setup_cmdline() splits boot_command_line in place. */
char boot_command_line_orig[CONFIG_MAX_BOOTLINE_SIZE];

/* Every token takes at least a character and a separator, so a full boot line
 * holds at most (size + 1) / 2 tokens, plus the terminating NULL slot.
 */
static char *argv[(CONFIG_MAX_BOOTLINE_SIZE + 1) / 2 + 1];
static char **envv = NULL;

static void setup_cmdline(void)
{
    char *s = boot_command_line;
    int i = 0, argc = 0;
    int n = (int) strlen(boot_command_line);

    memcpy(boot_command_line_orig, boot_command_line, (size_t) n + 1);

    /* Keep a slot for the terminating NULL. */
    while (i < n && argc < (int) NUM_ELTS(argv) - 1) {
        while (i < n && s[i] == ' ')
            i++;
        if (i >= n || s[i] == '\0')
            break;
        argv[argc++] = s + i;
        while (i < n && s[i] != ' ' && s[i] != '\0')
            i++;
        if (i < n && s[i] == ' ')
            s[i++] = '\0';
    }
    argv[argc] = NULL;

    _argc = argc;
    _argv = argv;
}

/* The kernel's absolute addresses are linked for CONFIG_KERNEL_LOAD_PA. Startup
 * runs on PC-relative addresses until init_mmu() maps the kernel's virtual
 * addresses, and those reach the image only where it was linked to run: a
 * kernel run anywhere else then reads the wrong memory or faults, and with
 * stvec still at _start_hang a fault hangs with no message. Check first, before
 * board_init() parses the device tree; the console is the SBI's and needs no
 * setup.
 */
static void check_load_pa(void)
{
    uintptr_t pa;

    /* The run-time address, whatever the code model makes of _start. */
    __asm__("lla %0, _start" : "=r"(pa));
    if (pa != (uintptr_t) CONFIG_KERNEL_LOAD_PA)
        crash(
            "kernel runs at %lx but is linked for %lx "
            "(CONFIG_KERNEL_LOAD_PA)\n",
            (unsigned long) pa, (unsigned long) CONFIG_KERNEL_LOAD_PA);
}

/* The kernel-stack checks take every kernel stack to lie in
 * [CONFIG_RAM_PA_START, CONFIG_RAM_PA_END), so RAM outside those bounds could
 * hold a stack that a check rejects long after boot. init_raminfo() calls this
 * once the RAM list holds the banks of the device tree, --limit-ram applied,
 * before the image, the initramfs and the boot heap, which holds kernel stacks,
 * are carved out of it. RAM below the image is the firmware's: board_init()
 * keeps [ram_phys_start, _start) from the allocator, so when that bank is the
 * lowest the lower bound applies from the image up. A lower bank listed after
 * it stays in the allocator and is checked in full.
 */
void check_ram_bounds(void)
{
    paddr_t bottom = ram_bottom(), top = ram_top();

    if (top == 0)
        crash("no RAM bank in the device tree\n");
    if (ram_phys_start && bottom == ram_phys_start &&
        bottom < (paddr_t) (uintptr_t) _start)
        bottom = (paddr_t) (uintptr_t) _start;

    if (bottom < (paddr_t) CONFIG_RAM_PA_START ||
        top > (paddr_t) CONFIG_RAM_PA_END)
        crash(
            "RAM [%lx..%lx) lies outside [%lx..%lx) "
            "(CONFIG_RAM_PA_START, CONFIG_RAM_PA_END): widen them in .config, "
            "or cap RAM past the end with --limit-ram\n",
            (unsigned long) bottom, (unsigned long) top,
            (unsigned long) CONFIG_RAM_PA_START,
            (unsigned long) CONFIG_RAM_PA_END);
}

/* First C function in S-mode, from head.S. */
void startup_entry(void)
{
    {
        /* tp = &pcpu_array[0] so get_cpunum() works from the first kprintf;
         * other harts set tp in _smpstart.
         */
        pcpu_array[0].pc_cpu = 0;
        __asm__ volatile("csrw sscratch, zero");
        __asm__ volatile("mv tp, %0" ::"r"(&pcpu_array[0]));
    }

    paddr_bits = arch_max_paddr_bits();

    check_load_pa();

    board_init();

    setup_cmdline();

#ifdef CONFIG_DEBUG_INJECT
    /* Crashes before kernel_entry() sets num_processors. */
    for (int i = 0; i < _argc; i++)
        if (!strcmp(_argv[i], "rtmux.inject=startup-crash"))
            crash("injected startup crash");
#endif

#define INIT_SYSPAGE_SIZE 0x600
    init_syspage_memory(ws_alloc(INIT_SYSPAGE_SIZE), INIT_SYSPAGE_SIZE);

    set_syspage_cmdline(boot_command_line_orig); /* /sys/cmdline */

    {
        extern char board_compatible[];
        set_syspage_board(board_compatible);
    }

    hardware_init(_argc, _argv, envv);

    write_syspage_memory();

    boot_layout_check();

    /* The identity map stays, so _syspage_ptr (a PA) remains valid. */
    extern void switch_to_high_va(uintptr_t va_offset);
    switch_to_high_va(KERNEL_VIRT_BASE);

    /* SUM before syspage_init; init_cpu() sets it only much later. */
    w_sstatus(r_sstatus() | SSTATUS_SUM);

    kprintf("Startup complete, entering kernel...\n");
    kernel_entry(_syspage_ptr);
    crash("kernel_entry returned!\n");
}

/* Early-boot errno, before any thread has TLS. */
int errno;

int *__get_errno_ptr(void)
{
    struct _thread_local_storage *tls;

    /* tp holds the running thread's TLS (kernel_exit, idle_tls). */
    __asm__ volatile("mv %0, tp" : "=r"(tls));

    if (tls && (uintptr_t) tls >= 0xffffffc000000000UL && tls->__errptr)
        return tls->__errptr;
    return &errno;
}

/* For C-library stack checks: unlimited. */
size_t __stackavail(void)
{
    return (size_t) ~0;
}
