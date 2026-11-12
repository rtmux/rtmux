/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <startup.h>
#include <asm/boot-stack.h>
#include <minmax.h>
#include <startup-api.h>
#include <rtmux-version.h>

#define STARTUP_DEBUG_LEVEL 4

/* The kernel object heap and the VM physical allocator own separate RAM. */
#define BOOT_HEAP_MIN MEG(8)
paddr_t boot_heap_paddr;
size_t boot_heap_size;

/* Consume the recognized --long-options from argv before getopt sees it. */
static void prescan_long_opts(int *argc, char **argv)
{
    int src, dst;

    for (src = 1, dst = 1; src < *argc; src++) {
        if (!strncmp(argv[src], "--limit-ram=", 12)) {
            char *arg = argv[src] + 12, *end = arg;

            /* A number with nothing after it, as -R takes. */
            kopt.ram_limit =
                getsize_strict(&end, '\0', "--limit-ram=", arg, "a size,");
        } else if (!strcmp(argv[src], "--disable-timer")) {
            kopt.disable_timer = true;
        } else {
            argv[dst++] = argv[src];
        }
    }
    argv[dst] = NULL;
    *argc = dst;
}

int hardware_init(int argc, char **argv, char **envv)
{
    int opt;

    prescan_long_opts(&argc, argv);

    /* kernel_init() walks _argc entries of the stripped argv. */
    _argc = argc;

    while ((opt = getopt(argc, argv, COMMON_OPTIONS_STRING "d")) != -1) {
        handle_common_option(opt);
    }

    {
        const char *banner = "RTMux version " RTMUX_VERSION_STRING;
        size_t len = strlen(banner) + 4; /* "| " + banner + " |" */
        kprintf("+");
        for (size_t i = 0; i < len - 2; i++)
            kprintf("-");
        kprintf("+\n| %s |\n+", banner);
        for (size_t i = 0; i < len - 2; i++)
            kprintf("-");
        kprintf("+\n");
    }

    init_clocks();

    init_raminfo();

    if (kopt.ram_limit)
        kprintf("--limit-ram: %lu MiB\n",
                (unsigned long) (kopt.ram_limit / (1024 * 1024)));

    if (kopt.timebase_freq == 0) {
        LOGF_W("kopt.timebase_freq = 0\n");
    }

    /* Claim the kernel image and the startup stack above _end. */
    alloc_ram(STARTUP_V2P(_start), (paddr_t) (_end - _start) + BOOT_STACK_SIZE,
              1);
    if (initramfs_phys_start)
        alloc_ram(initramfs_phys_start,
                  initramfs_phys_end - initramfs_phys_start, 1);

    /* Boot heap for the kernel object allocator, kept out of sysram so pa_init
     * never manages it too: 1/32 of RAM, halving down to an 8 MiB floor on
     * small or fragmented machines.
     */
    boot_heap_size =
        max_size(BOOT_HEAP_MIN, TRUNC(ram_bytes() / 32, __PAGESIZE));
    for (;;) {
        boot_heap_paddr = calloc_ram(boot_heap_size, __PAGESIZE);
        if (boot_heap_paddr != NULL_PADDR)
            break;
        if (boot_heap_size == BOOT_HEAP_MIN)
            crash("failed to allocate boot heap\n");
        boot_heap_size =
            max_size(BOOT_HEAP_MIN, TRUNC(boot_heap_size / 2, __PAGESIZE));
    }

    /* Before init_mmu(). */
    init_smp();

    /* Before init_mmu(): the RTC is accessed by PA. */
    read_rtc_boot_time();

    /* The kernel stays identity-mapped across the switch. */
    init_mmu();

    init_intrinfo();

    init_qtime();

    init_cpuinfo();

    init_hwinfo();

    add_typed_string(_CS_MACHINE, ARCH_MACHINE_STRING);

    /* Kernel identity for uname() and roottask's skew check; must precede
     * init_system_private(), which freezes the syspage layout.
     */
    set_syspage_build_info(RTMUX_VERSION_STRING, RTMUX_BUILD_ID);

    /* Must be the last initialization. */
    init_system_private();

    print_syspage();

    return 0;
}
