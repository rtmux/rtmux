/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>
#include <cpu-inline.h>

#include "as.h"
#include "mm-xboundary.h"

/* Crash unless the caller runs inside a kcall (not under NDEBUG). */
void kext_assert_kcall(void)
{
#ifndef NDEBUG
    if (in_kcall[get_cpunum()] == 0) {
        crash();
    }
#endif
}

/* Set thp's kcall status; thp NULL means the calling thread. */
void kext_status(thread_t *thp, int status)
{
    if (!thp) {
        thp = get_active_thread(get_cpunum());
    }
    SETKSTATUS(thp, status);
}

/* Read one UART character for roottask's /dev/text, or -1 if none. */
void kext_con_getc(void *unused)
{
    (void) unused;
    SETKSTATUS(get_active_thread(get_cpunum()), con_getchar());
}

/* Return the legal CPU mask; it changes only during SMP bring-up, before
 * roottask refetches it, so no serialization is needed.
 */
void kext_legal_cpu_mask(void *unused)
{
    (void) unused;
    SETREGSTATUS(&get_active_thread(get_cpunum())->reg, legal_cpu_bitmask);
}

/* Return the boot pgdir PA, which roottask (unable to read satp) uses as
 * dummy_as, the template for cpu_as_mcreate's kernel-half copy: every pgdir
 * shares the kernel L2 entries.
 */
void kext_get_kern_pgdir(void *unused)
{
    extern paddr_t page_directory; /* mmu.c */
    (void) unused;
    SETREGSTATUS(&get_active_thread(get_cpunum())->reg,
                 (uintptr_t) page_directory);
}

/* Reboot, or shut down when abnormal so a crash diagnostic stays on screen.
 * Never returns.
 */
void reboot(void *abnormal)
{
    if (abnormal)
        cpu_shutdown();
    else
        cpu_reboot();
}

/* Kernel-internal entry for the debug-inject power-off crash. */
void system_reboot(int abnormal)
{
    reboot((void *) (uintptr_t) abnormal);
}

/* Shut the system down. Never returns. */
void do_shutdown(void *arg)
{
    (void) arg;
    cpu_shutdown();
}

/* SYSADDR_MAP has no reachable caller (roottask maps RAM 1:1); the slot stays
 * so the priv call ids keep their numbers, and it maps nothing.
 */
void sysaddr_map(void *d)
{
    ((struct mm_pte_manipulate *) d)->start = VA_INVALID;
}
