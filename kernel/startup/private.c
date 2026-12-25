/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <startup.h>
#include <startup-api.h>

/* Fill system_private_entry and freeze the syspage layout. */
void init_system_private()
{
    kprintf("%s\n", __func__);

    struct system_private_entry *private =
        set_syspage_section(&lsp.system_private, sizeof(*lsp.system_private.p));

    /* Without it ROUND() returns zero and mem routines silently fail. */
    private->pagesize = __PAGESIZE;

    if (find_typed_string(_CS_HOSTNAME) < 0) {
        add_typed_string(_CS_HOSTNAME, "localhost");
    }

    if (find_typed_string(_CS_PATH) < 0) {
        add_typed_string(_CS_PATH, "/rd/bin:/rd/sbin:/bin:/sbin");
    }

    unsigned mem = as_find(AS_NULL_OFF, "cpu_addr_space", NULL);
    as_add(STARTUP_V2P(_start), STARTUP_V2P(_end) - 1, AS_ATTR_RAM, "kernel",
           mem);

    /* An entry ends with its last byte, not one past it. */
    if (fdt_size)
        as_add((paddr_t) fdt_addr, (paddr_t) fdt_addr + fdt_size - 1,
               AS_ATTR_ROM, "fdt", mem);

    if (initramfs_phys_start && initramfs_phys_end > initramfs_phys_start)
        as_add(initramfs_phys_start, initramfs_phys_end - 1, AS_ATTR_ROM,
               "ramdisk", mem);

    if (kopt.reserved_size > 0) {
        reserve_ram(kopt.reserved_size, kopt.reserved_align, private->pagesize);
    }

    add_sysram();

    /* No set_syspage_section()/grow_syspage_section() after this. */
    alloc_syspage_memory();
}
