/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* pci-server device ownership. Each open of /dev/pci is an OCB, and a device
 * handle is a server pointer any opener can name: only the OCB that attached
 * the device may detach it or lock it again by handle (EPERM for any other),
 * and closing the OCB releases every lock it took, show_pci attaches included.
 *
 * The cases use a show_pci attach (no PCI_INIT_* flag), which reads the device
 * but programs nothing, on a bridge, whose detach never turns it off.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/iomsg.h>
#include <sys/rtmux-core.h>
#include <pci-serv.h>
#include <pci.h>

#include "test.h"

/* The device lock count is a uint8_t: an attach past UINT8_MAX is EBUSY. */
#define PCI_OWNER_MAX_LOCKS 255

static int pci_owner_send(int fd, unsigned subtype, struct _pci_message *m)
{
    m->msg_hdr.i.type = _IO_MSG;
    m->msg_hdr.i.combine_len =
        sizeof(m->msg_hdr.i) + sizeof(m->rep_hdr) + sizeof(m->msg);
    m->msg_hdr.i.protocol = _IOMSG_PCI;
    m->msg_hdr.i.subtype = (uint16_t) subtype;
    if (msg_send(fd, m, sizeof(*m), m, sizeof(*m)) == -1)
        return -1;
    return (int) m->rep_hdr.reply_status;
}

/* The first host bridge, else the first bridge of any kind. */
static int pci_owner_find(int fd, uint8_t *bus, uint8_t *devfn)
{
    static const uint32_t classes[] = {0x000600ffU, 0x0006ffffU};

    for (size_t i = 0; i < sizeof(classes) / sizeof(classes[0]); i++) {
        struct _pci_message m;

        memset(&m, 0, sizeof(m));
        m.msg.class.class = classes[i];
        m.msg.class.index = 0;
        if (pci_owner_send(fd, IOM_PCI_FIND_CLASS, &m) == PCI_SUCCESS) {
            *bus = (uint8_t) m.msg.class.busnum;
            *devfn = (uint8_t) m.msg.class.devfuncnum;
            return 0;
        }
    }
    return -1;
}

/* A show_pci attach by bus and function; NULL with errno on failure. */
static void *pci_owner_attach(int fd, uint8_t bus, uint8_t devfn)
{
    struct _pci_message m;

    memset(&m, 0, sizeof(m));
    m.msg.lock.configbuffer.BusNumber = bus;
    m.msg.lock.configbuffer.DevFunc = devfn;
    if (pci_owner_send(fd, IOM_PCI_ATTACH_DEVICE, &m) != PCI_SUCCESS)
        return NULL;
    return m.msg.lock.handle;
}

/* An attach by handle: 0, or -1 with errno. */
static int pci_owner_attach_handle(int fd, void *handle)
{
    struct _pci_message m;

    memset(&m, 0, sizeof(m));
    m.msg.lock.handle = handle;
    return pci_owner_send(fd, IOM_PCI_ATTACH_DEVICE, &m) == PCI_SUCCESS ? 0
                                                                        : -1;
}

static int pci_owner_detach(int fd, void *handle)
{
    struct _pci_message m;

    memset(&m, 0, sizeof(m));
    m.msg.unlock.handle = handle;
    return pci_owner_send(fd, IOM_PCI_DETACH_DEVICE, &m) == PCI_SUCCESS ? 0
                                                                        : -1;
}

/* Lock the device through a fresh open until the lock count is full, then
 * close the open. Returns how many attaches it took, or -1.
 */
static int pci_owner_saturate(uint8_t bus, uint8_t devfn)
{
    int fd = open("/dev/pci", O_RDONLY), n = 0;

    if (fd < 0)
        return -1;
    while (n <= PCI_OWNER_MAX_LOCKS && pci_owner_attach(fd, bus, devfn))
        n++;
    (void) close(fd);
    return n;
}

void test_pci_owner(void)
{
    uint8_t bus, devfn;
    void *handle;
    int a, b, rc, err, first, second;
    char detail[96];

    if (geteuid() != 0)
        return; /* /dev/pci opens for read are root's */
    a = open("/dev/pci", O_RDONLY);
    if (a < 0) {
        test_skip("pci_owner", "no /dev/pci");
        return;
    }
    if (pci_owner_find(a, &bus, &devfn) != 0) {
        test_skip("pci_owner", "no PCI bridge enumerated");
        (void) close(a);
        return;
    }
    b = open("/dev/pci", O_RDONLY);
    handle = pci_owner_attach(a, bus, devfn);
    if (b < 0 || !handle) {
        test_fail("pci_owner setup", strerror(errno));
        if (b >= 0)
            (void) close(b);
        (void) close(a);
        return;
    }

    errno = 0;
    rc = pci_owner_detach(b, handle);
    err = errno;
    snprintf(detail, sizeof detail, "rc=%d errno=%d", rc, err);
    check(rc == -1 && err == EPERM,
          "pci_owner another open's detach is EPERM", detail);

    errno = 0;
    rc = pci_owner_attach_handle(b, handle);
    err = errno;
    snprintf(detail, sizeof detail, "rc=%d errno=%d", rc, err);
    check(rc == -1 && err == EPERM,
          "pci_owner another open's attach by handle is EPERM", detail);

    rc = pci_owner_attach_handle(a, handle);
    check(rc == 0, "pci_owner the owner attaches by handle", strerror(errno));
    if (rc == 0)
        check(pci_owner_detach(a, handle) == 0,
              "pci_owner the owner drops the extra lock", strerror(errno));
    check(pci_owner_detach(a, handle) == 0, "pci_owner the owner detaches",
          strerror(errno));
    errno = 0;
    rc = pci_owner_detach(a, handle);
    err = errno;
    snprintf(detail, sizeof detail, "rc=%d errno=%d", rc, err);
    check(rc == -1 && err == EPERM,
          "pci_owner a detached handle is no longer the owner's", detail);
    (void) close(b);
    (void) close(a);

    /* The close reaps: a second open fills the lock count as far as the
     * first did only if the first open's close released all of its locks.
     */
    first = pci_owner_saturate(bus, devfn);
    second = pci_owner_saturate(bus, devfn);
    snprintf(detail, sizeof detail, "first open %d locks, second %d", first,
             second);
    check(first > 0 && first <= PCI_OWNER_MAX_LOCKS && second == first,
          "pci_owner close releases an open's show_pci locks", detail);
}
