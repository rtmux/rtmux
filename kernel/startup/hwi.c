/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Hardware item (hwinfo) routines. */

#include <startup.h>
#include <startup-api.h>

static void *hwi_alloc_tag(const char *name, unsigned size, unsigned align);

char *__hwi_find_string(unsigned off)
{
    char *p = lsp.strings.p->data;
    return p + off;
}

void *__hwi_base()
{
    return lsp.hwinfo.p->data;
}


static unsigned offset = 0;
static unsigned last_item = 0;

static void align_tag(unsigned align)
{
    if (ROUND(offset, align) != offset)
        hwi_alloc_tag(HWI_TAG_INFO(pad));
}

static void *hwi_alloc_tag(const char *name, unsigned size, unsigned align)
{
    uint8_t *p;
    hwi_tag *tag;
    unsigned name_off;

    align_tag(align);
    name_off = add_string(name);
    p = grow_syspage_section(&lsp.hwinfo, size);
    tag = (hwi_tag *) (p + last_item);
    tag->item.itemsize += (uint16_t) (size / 4);
    tag = (hwi_tag *) (p + offset);
    tag->prefix.size = (uint16_t) (size / 4);
    tag->prefix.name = (uint16_t) name_off;
    offset += size;
    return tag;
}

static void *hwi_alloc_item(const char *name,
                            unsigned size,
                            unsigned align,
                            const char *itemname,
                            unsigned owner)
{
    hwi_tag *tag;
    unsigned saved_in;

    /* add_string() first: it can move the hwinfo section under tag. */
    saved_in = add_string(itemname);
    align_tag(align);
    last_item = offset;
    tag = hwi_alloc_tag(name, size, align);
    tag->item.itemname = (uint16_t) saved_in;
    tag->item.owner = (uint16_t) owner;
    if (owner != HWI_NULL_OFF) {
        hwi_tag *owner_tag;

        owner_tag = hwi_off2tag(owner);
        owner_tag->item.kids++;
    }
    return tag;
}

void hwi_default()
{
    hwi_tag *tag =
        hwi_alloc_item(HWI_TAG_INFO(group), HWI_ITEM_ROOT_HW, HWI_NULL_OFF);

    hwi_alloc_item(HWI_TAG_INFO(bus), HWI_ITEM_BUS_UNKNOWN,
                   (unsigned) hwi_tag2off(tag));
}

/* hwi_alloc_item() never returns NULL: a full syspage crashes instead. */
unsigned hwibus_add(const char *bus_name, unsigned parent_hwi_off)
{
    if (parent_hwi_off == HWI_NULL_OFF)
        return HWI_NULL_OFF;
    return (unsigned) hwi_tag2off(
        hwi_alloc_item(HWI_TAG_INFO(bus), bus_name, parent_hwi_off));
}

unsigned hwidev_add(const char *device_name, unsigned pnp, unsigned bus_hwi_off)
{
    hwi_tag *tag;

    if (bus_hwi_off == HWI_NULL_OFF)
        return HWI_NULL_OFF;
    tag = hwi_alloc_item(HWI_TAG_INFO(device), device_name, bus_hwi_off);
    tag->device.pnpid = pnp;
    return (unsigned) hwi_tag2off(tag);
}

void hwitag_add_location(unsigned hwi_off,
                         paddr_t base,
                         paddr_t len,
                         unsigned reg_shift,
                         unsigned addr_space)
{
    hwi_tag *tag;
    (void) hwi_off;

    tag = hwi_alloc_tag(HWI_TAG_INFO(location));
    tag->location.base = base;
    tag->location.len = (uint32_t) len;
    tag->location.regshift = (uint16_t) reg_shift;
    tag->location.addrspace = (uint16_t) addr_space;
}

void hwitag_add_irq(unsigned hwi_off, unsigned vector)
{
    hwi_tag *tag;
    (void) hwi_off;

    tag = hwi_alloc_tag(HWI_TAG_INFO(irq));
    tag->irq.vector = vector;
}

/* Free-form string tag, e.g. an FDT compatible string. */
void hwitag_add_optstr(unsigned hwi_off, const char *string)
{
    hwi_tag *tag;
    unsigned str_off;
    (void) hwi_off;

    /* add_string() first: it can move the hwinfo section under tag. */
    str_off = add_string(string);
    tag = hwi_alloc_tag(HWI_TAG_INFO(optstr));
    tag->optstr.string = str_off;
}

/* One PCI window tag per PCIe host bridge "ranges" entry, on the last item;
 * flags are HWI_PCI_WINDOW_* bits.
 */
void hwitag_add_pci_window(unsigned hwi_off,
                           uint64_t pci_addr,
                           uint64_t cpu_addr,
                           uint64_t size,
                           uint32_t flags)
{
    hwi_tag *tag;
    (void) hwi_off;

    tag = hwi_alloc_tag(HWI_TAG_INFO(pci_window));
    tag->pci_window.flags = flags;
    tag->pci_window.pci_addr = pci_addr;
    tag->pci_window.cpu_addr = cpu_addr;
    tag->pci_window.size = size;
}
