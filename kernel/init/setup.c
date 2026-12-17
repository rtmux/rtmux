/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <sys/cpio.h>
#include <sys/storage.h>
#include <cpu-inline.h>
#include <unistd.h>

#include <module/initramfs-elf.h>

/* Initramfs (CPIO initrd) location, from the "ramdisk" asinfo entry. */
const uint8_t *initramfs_base;
size_t initramfs_size;

char *strdup(const char *s)
{
    size_t len = strlen(s) + 1;
    char *d = _smalloc(len);
    if (d)
        memcpy(d, s, len);
    return d;
}

static void initramfs_list_cb(const cpio_file_info_t *info, void *data)
{
    (void) data;
    if (info->filesize == 0)
        return;
    LOGF_D("  initramfs: %s (%u bytes)\n", info->filename, info->filesize);
}

static int initramfs_find_ramdisk(struct asinfo_entry *as,
                                  char *name,
                                  void *data)
{
    (void) name;
    (void) data;
    initramfs_base = (const uint8_t *) PHYS_TO_PTR(as->start);
    initramfs_size = (size_t) (as->end - as->start + 1);
    return 0; /* stop after first match */
}

/* Locate and validate the initramfs and record its modules; crash if absent. */
static void initramfs_init(void)
{
    LOGF_D("kernel_init: initramfs_init\n");

    walk_asinfo("ramdisk", initramfs_find_ramdisk, NULL);

    if (!initramfs_base || initramfs_size == 0) {
        kprintf(
            "FATAL: initramfs not found (no initrd/ramdisk passed to "
            "kernel)\n");
        crash();
    }

    if (!cpio_check_valid(initramfs_base, initramfs_size)) {
        kprintf("FATAL: initramfs at %p is not a valid CPIO archive\n",
                initramfs_base);
        crash();
    }

    LOGF_D("initramfs: valid CPIO at %p, %lu bytes\n", initramfs_base,
           (unsigned long) initramfs_size);
    cpio_iterate(initramfs_base, initramfs_size, initramfs_list_cb, NULL);

    initramfs_load_modules(initramfs_base, initramfs_size);
}

/* Bring up every kernel subsystem, save roottask's arguments and environment,
 * and ksys_start() into idle(). Called from kernel_entry().
 */
void kernel_init(int argc, char *argv[], char *env[])
{
    int i;
    ulong_t n;

    extern int cpunum_ready;

    /* boot_cpunum, hart_ids[] and sscratch were set by syspage_init. */
    cpunum_ready = 1;

    /* Mark kernel work so the timer trap takes its minimal path during boot;
     * the first kernel_exit on this CPU balances it.
     */
    in_kcall_inc();

    LOGF_D("kernel_init: entered\n");

    init_vm_ops();
    init_traps();
    mm_init_mem(0);
    LOGF_D("kernel_init: heap_init(%lu)\n", (unsigned long) kopt.heap_pregrow);
    heap_init(kopt.heap_pregrow);
    LOGF_D("kernel_init: thread_init\n");
    thread_init();
    LOGF_D("kernel_init: init_objects\n");
    init_objects();

    /* tp stays &pcpu_array[cpu]; only the syspage's cpupage->tls is set. */
    cpupageptr[get_cpunum()]->tls = get_active_thread(get_cpunum())->un.lcl.tls;

    initramfs_init();
    LOGF_D("kernel_init: timer_init\n");
    timer_init();
    LOGF_D("kernel_init: interrupt_init\n");
    interrupt_init();
    LOGF_D("kernel_init: init_cpu\n");
    init_cpu();

    /* After init_cpu(), which sets up the interrupt tables. */
    {
        extern void plic_init(void);
        extern void plic_inithart(void);
        plic_init();
        plic_inithart();
    }

    /* Remaining arguments are for roottask. */
    argc -= (optind - 1);
    argv += (optind - 1);
    _argv = _smalloc(((unsigned) argc + 1) * sizeof(*argv));
    for (i = 1; i < argc; ++i) {
        _argv[i] = strdup(argv[i]);
    }
    _argv[0] = strdup(argv[1 - optind]);
    _argv[i] = NULL;
    _argc = argc;
    for (n = 0; env[n]; ++n) {
        /* nothing to do */
    }
    environ = _smalloc((n + 1) * sizeof(*environ));
    for (i = 0; i < n; ++i) {
        environ[i] = strdup(env[i]);
    }
    environ[i] = NULL;
    optind = -1;

    /* -T: trace every event from here on; a crash dumps the ring. */
    if (kopt.auto_trace) {
        extern void tr_autostart(void);
        tr_autostart();
    }

    /* Returns through the kernel with idle() running. */
    LOGF_D("kernel_init: ksys_start\n");
    set_inkernel_init(0);
    ksys_start();
}
