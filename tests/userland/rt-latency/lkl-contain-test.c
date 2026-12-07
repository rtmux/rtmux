/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* lkl-contain-test — prove _PROC_PHYS_CONTAIN seals specific-address MAP_PHYS.
 *
 * This is the roottask-side containment mechanism that lkl-netd uses to confine
 * itself after mapping its device MMIO. The test exercises it directly (no LKL
 * needed): it finds a real device MMIO window from the hwinfo manifest, maps it
 * as a baseline, self-restricts via rtmux_phys_contain(), then asserts that
 *   - an anonymous MAP_PHYS (a DMA-style buffer) is STILL allowed, and
 *   - the same specific-address MAP_PHYS is now refused with EPERM.
 *
 * Containment is irreversible and process-scoped, so this runs in its own
 * process. Prints "lkl-contain: PASS" only when every assertion holds.
 */

#include <devctl.h>
#include <devctl/proc.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <spawn.h>
#include <unistd.h>
#include <sys/memmsg.h>
#include <sys/mman.h>
#include <sys/procmsg.h>
#include <sys/rtmux-core.h>
#include <sys/virtio-mmio-msg.h>
#include <sys/wait.h>
#include "../../../servers/roottask/include/hwres-msg.h"
#include "../../../servers/roottask/include/hwres-types.h"
#include <hw/hwinfo-lookup.h>
#include <hw/sysinfo.h>

#define CONTAIN_DELEGATE_DEVICE RTMUX_DEVICE_NS16550
#define CONTAIN_SHMCTL_PHYS 0x2 /* SHMCTL_PHYS: give the object physical memory */
#define VIRTIO_ID_NET 1U

extern char **environ;

/* First device in the hwinfo manifest that carries a location tag. The QEMU
 * virt console UART ("ns16550") is always present; the typed delegation probe
 * below also uses the UART handle so this regression does not require a QEMU
 * virtio-net device.
 */
static int find_mmio(uint64_t *base, size_t *len)
{
    static const char *const names[] = {"ns16550", "virtio", "8250", NULL};

    for (int i = 0; names[i]; i++) {
        hwi_tag *dev = hwinfo_find_device(names[i], NULL);
        while (dev) {
            hwi_tag *loc = hwinfo_find_tag_after(dev, HWI_TAG_NAME_location);
            if (loc && loc->location.len > 0 &&
                loc->location.base <= (uint64_t) INT64_MAX) {
                *base = loc->location.base;
                *len = (size_t) loc->location.len;
                return 0;
            }
            dev = hwinfo_find_device(names[i], dev);
        }
    }
    return -1;
}

static int hwres_send(void *header,
                      size_t hbytes,
                      size_t nbytes_off,
                      void *data,
                      size_t dwidth,
                      size_t name_off,
                      void *reply,
                      size_t rbytes)
{
    iov_t out[3];
    iov_t in;
    char **namep = (char **) ((char *) data + name_off);
    size_t nbytes = dwidth + strlen(*namep) + 1;

    *((uint32_t *) ((char *) header + nbytes_off)) = (uint32_t) nbytes;
    SETIOV(&out[0], header, hbytes);
    SETIOV(&out[1], data, dwidth);
    SETIOV(&out[2], *namep, strlen(*namep) + 1);
    SETIOV(&in, reply, rbytes);
    return msg_sendv(HWRES_COID, out, 3, reply ? &in : NULL, reply ? 1 : 0);
}

static int hwres_query_free(hwres_range_t *list, int count, int type)
{
    iov_t out[1], in[1];
    hwres_msg_t request = {
        .i.type = HWRES_CMD,
        .i.subtype = (uint16_t) (HWRES_REQ_QUERY_NAME | type),
        .i.pid = 0,
        .i.count = (uint32_t) count,
        .i.nbytes = 0,
    };

    SETIOV(&out[0], &request, sizeof(request));
    SETIOV(&in[0], list, (size_t) count * sizeof(*list));
    return msg_sendv(HWRES_COID, out, 1, in, 1);
}

static int hwres_claim_one(hwres_claim_t *claim)
{
    hwres_msg_t request = {
        .i.type = HWRES_CMD,
        .i.subtype = HWRES_REQ_CLAIM,
        .i.pid = 0,
        .i.count = 1,
    };

    return hwres_send(&request, sizeof(request),
                      offsetof(struct hwres_msg, nbytes), claim,
                      sizeof(*claim), offsetof(hwres_claim_t, name), claim,
                      sizeof(*claim));
}

static int hwres_create_one(hwres_claim_t *claim)
{
    hwres_msg_t request = {
        .i.type = HWRES_CMD,
        .i.subtype = HWRES_REQ_CREATE,
        .i.pid = 0,
        .i.count = 1,
    };

    return hwres_send(&request, sizeof(request),
                      offsetof(struct hwres_msg, nbytes), claim,
                      sizeof(*claim), offsetof(hwres_claim_t, name), claim,
                      sizeof(*claim));
}

/* The errno of claiming the page at base for process pid, EOK when claimed. */
static int claim_for(pid_t pid, uint64_t base)
{
    hwres_claim_t claim = {
        .length = 4096,
        .align = 4096,
        .start = base,
        .end = base + 4095U,
        .flags = HWRES_MEMORY | HWRES_FLAG_RANGE,
        .name = "",
    };
    hwres_msg_t request = {
        .i.type = HWRES_CMD,
        .i.subtype = HWRES_REQ_CLAIM,
        .i.pid = (uint32_t) pid,
        .i.count = 1,
    };

    return hwres_send(&request, sizeof(request),
                      offsetof(struct hwres_msg, nbytes), &claim, sizeof(claim),
                      offsetof(hwres_claim_t, name), &claim, sizeof(claim)) == -1
               ? errno
               : EOK;
}

/* --contain-peer CHID CLAIM MAP: a process that was never contained. It first
 * tries what the parent will be refused once contained, for itself: claiming
 * the page at CLAIM, which it releases, and a MAP_PHYS of the page at MAP.
 * The errnos go to its parent's channel CHID in the first request, which stays
 * unanswered while the parent works on it. Once answered the peer claims the
 * page at CLAIM for the parent and sends that errno. The boot this runs in has
 * no pipes, hence the channel.
 */
static int contain_peer(const char *chid_arg,
                        const char *claim_arg,
                        const char *map_arg)
{
    uint64_t claim = strtoull(claim_arg, NULL, 0);
    int coid = connect_attach(0, getppid(), atoi(chid_arg), RTMUX_SIDE_CHANNEL,
                              0);
    void *p;
    int rc;

    if (coid == -1)
        return 1;
    rc = claim_for(0, claim);
    if (rc == EOK)
        rtmux_hwres_release_range(claim, 4096, RTMUX_HWRES_MEMORY);
    p = mmap(NULL, 4096, PROT_READ | PROT_NOCACHE, MAP_PHYS | MAP_SHARED, NOFD,
             (off_t) strtoull(map_arg, NULL, 0));
    rc |= (p == MAP_FAILED ? errno : EOK) << 16;
    if (p != MAP_FAILED)
        munmap(p, 4096);
    if (msg_send(coid, &rc, sizeof rc, NULL, 0) == -1)
        return 1;
    rc = claim_for(getppid(), claim);
    return msg_send(coid, &rc, sizeof rc, NULL, 0) == -1;
}

/* The value of the next request on chid, within five seconds. Return value: its
 * rcvid, or -1.
 */
static int contain_peer_request(int chid, int *value)
{
    uint64_t ns = 5000000000ULL;
    struct sigevent ev;

    SIGEV_UNBLOCK_INIT(&ev);
    if (__timer_timeout(CLOCK_MONOTONIC, RTMUX_TIMEOUT_RECEIVE, &ev, &ns,
                        NULL) == -1)
        return -1;
    return msg_receive(chid, value, sizeof *value, NULL);
}

/* Spawn the peer, left waiting for an answer on *chidp with *rcvidp. Its
 * claim and mapping for itself, which must have worked, are in *controlp.
 * Return value: its pid, or -1.
 */
static pid_t contain_peer_spawn(uint64_t claim,
                                uint64_t map,
                                int *chidp,
                                int *rcvidp,
                                int *controlp)
{
    char chid_arg[16], claim_arg[24], map_arg[24];
    char *argv[] = {"lkl-contain-test", "--contain-peer", chid_arg, claim_arg,
                    map_arg,            NULL};
    pid_t pid;

    if ((*chidp = channel_create(0)) == -1)
        return -1;
    snprintf(chid_arg, sizeof chid_arg, "%d", *chidp);
    snprintf(claim_arg, sizeof claim_arg, "%#llx", (unsigned long long) claim);
    snprintf(map_arg, sizeof map_arg, "%#llx", (unsigned long long) map);
    if (posix_spawn(&pid, "/bin/lkl-contain-test", NULL, NULL, argv,
                    environ) != 0)
        return -1;
    *rcvidp = contain_peer_request(*chidp, controlp);
    return *rcvidp > 0 ? pid : -1;
}

/* The errno of a MAP_PHYS of the page at base into process pid (_MEM_PEER). */
static int peer_phys_map(pid_t pid, uint64_t base)
{
    struct {
        struct _mem_peer peer;
        struct _mem_map map;
    } msg;
    struct _mem_map_reply reply;

    memset(&msg, 0, sizeof msg);
    msg.peer.type = _MEM_PEER;
    msg.peer.peer_msg_len = sizeof msg.peer;
    msg.peer.pid = (uint32_t) pid;
    msg.map.type = _MEM_MAP;
    msg.map.len = 4096;
    msg.map.prot = PROT_READ | PROT_NOCACHE;
    msg.map.flags = MAP_PHYS | MAP_SHARED;
    msg.map.fd = NOFD;
    msg.map.offset = (off64_t) base;
    return msg_send(VM_COID, &msg, sizeof msg, &reply, sizeof reply) == -1
               ? errno
               : EOK;
}

static int try_map(int fd, uint64_t handle, uint64_t off);

static int expect_eperm(const char *what, int rc)
{
    if (rc == EPERM)
        return 0;
    printf("lkl-contain: FAIL %s: errno=%d (want EPERM)\n", what, rc);
    return 1;
}

/* A SHMCTL_PHYS object over the page at base. Return value: EOK or the errno,
 * with the object's descriptor in *fdp when it is EOK.
 */
static int phys_object(uint64_t base, int *fdp)
{
    static const char name[] = "/lkl-contain-object";
    devctl_mem_object obj = {.size = 4096,
                             .offset = (off64_t) base,
                             .flags = CONTAIN_SHMCTL_PHYS};
    int fd, info = 0, rc;

    (void) shm_unlink(name);
    fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd == -1)
        return errno;
    rc = devctl(fd, DEVCTL_MEM_OBJECT_SET, &obj, sizeof obj, &info);
    if (rc == EOK && info != 0)
        rc = EINVAL;
    (void) shm_unlink(name);
    if (rc != EOK)
        close(fd);
    else
        *fdp = fd;
    return rc;
}

/* --contained-child BASE: a child of a contained process is contained too. */
static int contained_child(const char *base_arg)
{
    uint64_t base = strtoull(base_arg, NULL, 0);
    int fd = open("/dev/mem", O_RDONLY);
    void *p = mmap(NULL, 4096, PROT_READ | PROT_NOCACHE, MAP_PHYS | MAP_SHARED,
                   NOFD, (off_t) base);
    int bad = expect_eperm("child MAP_PHYS", p == MAP_FAILED ? errno : EOK);

    if (fd == -1)
        return 1;
    bad |= expect_eperm("child /dev/mem map", try_map(fd, 0, base));
    bad |= expect_eperm("child claim for itself", claim_for(0, base));
    close(fd);
    return bad;
}

/* What stays sealed around a contained process: its children, claims between
 * it and a process that is not contained, mappings it makes into one, and
 * SHMCTL_PHYS objects, made before or after it was contained. base is a device
 * window it holds no claim on, claimed a range it holds, unclaimed a free one,
 * object and handle a SHMCTL_PHYS object over base made before containment.
 */
static int test_contain_reach(uint64_t base,
                              uint64_t claimed,
                              uint64_t unclaimed,
                              int object,
                              uint64_t handle,
                              pid_t peer,
                              int chid,
                              int rcvid)
{
    char arg[24];
    char *argv[] = {"lkl-contain-test", "--contained-child", arg, NULL};
    int bad = 0, fd = -1, status, rc = 255;
    unsigned char byte;
    pid_t child;

    rc = phys_object(base, &fd);
    bad |= expect_eperm("SHMCTL_PHYS object over an unclaimed window", rc);
    if (rc == EOK)
        close(fd);
    rc = phys_object(claimed, &fd);
    if (rc != EOK) {
        printf("lkl-contain: FAIL SHMCTL_PHYS object over a claimed range: "
               "errno=%d\n",
               rc);
        bad = 1;
    } else {
        rc = try_map(fd, 0, 0);
        if (rc != EOK) {
            printf("lkl-contain: FAIL claimed SHMCTL_PHYS map: errno=%d\n", rc);
            bad = 1;
        }
        close(fd);
    }
    bad |= expect_eperm("map of an earlier SHMCTL_PHYS object",
                        try_map(object, 0, 0));
    bad |= expect_eperm("handle map of an earlier SHMCTL_PHYS object",
                        try_map(-1, handle, 0));
    bad |= expect_eperm("read of an earlier SHMCTL_PHYS object",
                        pread(object, &byte, 1, 0) == -1 ? errno : EOK);

    snprintf(arg, sizeof arg, "%#llx", (unsigned long long) base);
    if (posix_spawn(&child, "/bin/lkl-contain-test", NULL, NULL, argv,
                    environ) != 0 ||
        waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        puts("lkl-contain: FAIL child of a contained process");
        bad = 1;
    }

    bad |= expect_eperm("claim for a process that is not contained",
                        claim_for(peer, unclaimed));
    bad |= expect_eperm("MAP_PHYS into a process that is not contained",
                        peer_phys_map(peer, base));
    rc = 255;
    if (msg_reply(rcvid, 0, NULL, 0) != 0 ||
        (rcvid = contain_peer_request(chid, &rc)) <= 0 ||
        msg_reply(rcvid, 0, NULL, 0) != 0)
        rc = 255;
    bad |= expect_eperm("claim made for a contained process", rc);
    channel_destroy(chid);
    if (waitpid(peer, &status, 0) != peer || status != 0) {
        puts("lkl-contain: FAIL peer exit");
        bad = 1;
    }
    if (!bad)
        puts("lkl-contain: children, claims, peer maps and SHMCTL_PHYS "
             "objects sealed");
    return bad;
}

static int find_claimable_ranges(uint64_t *claimed,
                                 uint64_t *delegated,
                                 uint64_t *unclaimed)
{
    hwres_range_t list[16];
    int num = hwres_query_free(list, 16, HWRES_MEMORY);

    if (num < 0)
        return -1;
    if (num > 16)
        num = 16;
    for (int i = 0; i < num; i++) {
        uint64_t start = (list[i].start + 4095U) & ~4095ULL;
        if (start + 12287U > list[i].end)
            continue;
        hwres_claim_t claim = {
            .length = 4096,
            .align = 4096,
            .start = start,
            .end = start + 4095U,
            .flags = HWRES_MEMORY | HWRES_FLAG_RANGE,
            .name = "",
        };
        if (hwres_claim_one(&claim) == EOK) {
            *claimed = claim.start;
            *delegated = claim.end + 1;
            *unclaimed = claim.end + 4097U;
            return 0;
        }
    }
    return -1;
}

static int virtio_msg(struct virtio_mmio_message *msg)
{
    int fd;
    int rc;

    fd = open(VIRTIO_MMIO_SERVICE_PATH, O_RDWR);
    if (fd == -1)
        return -1;
    rc = msg_send(fd, msg, sizeof(*msg), msg, sizeof(*msg));
    close(fd);
    return rc;
}

static int virtio_query_only(void)
{
    struct virtio_mmio_message msg;

    memset(&msg, 0, sizeof(msg));
    msg.msg_hdr.i.type = _IO_MSG;
    msg.msg_hdr.i.combine_len = sizeof(msg);
    msg.msg_hdr.i.protocol = _IOMSG_VIRTIO_MMIO;
    msg.msg_hdr.i.subtype = IOM_VIRTIO_MMIO_QUERY;
    msg.msg.delegate.device_id = CONTAIN_DELEGATE_DEVICE;
    msg.msg.delegate.max_handles = 1;
    if (virtio_msg(&msg) == -1)
        return 1;
    if (msg.rep_hdr.reply_status != ENODEV) {
        printf("lkl-contain: FAIL wrong-pid query status=%u\n",
               msg.rep_hdr.reply_status);
        return 1;
    }
    return 0;
}

static int expect_bad_register(struct rtmux_resource_handle handle,
                               const char *what)
{
    struct virtio_mmio_message msg;

    memset(&msg, 0, sizeof(msg));
    msg.msg_hdr.i.type = _IO_MSG;
    msg.msg_hdr.i.combine_len = sizeof(msg);
    msg.msg_hdr.i.protocol = _IOMSG_VIRTIO_MMIO;
    msg.msg_hdr.i.subtype = IOM_VIRTIO_MMIO_REGISTER;
    msg.msg.delegate.max_handles = 1;
    msg.handles[0] = handle;
    if (virtio_msg(&msg) == -1) {
        printf("lkl-contain: FAIL %s register send: %s\n", what,
               strerror(errno));
        return -1;
    }
    if (msg.rep_hdr.reply_status != EINVAL) {
        printf("lkl-contain: FAIL %s register status=%u\n", what,
               msg.rep_hdr.reply_status);
        return -1;
    }
    return 0;
}

static int register_handles(const struct rtmux_resource_handle *handles,
                            uint32_t count)
{
    struct virtio_mmio_message msg;

    memset(&msg, 0, sizeof(msg));
    msg.msg_hdr.i.type = _IO_MSG;
    msg.msg_hdr.i.combine_len = sizeof(msg);
    msg.msg_hdr.i.protocol = _IOMSG_VIRTIO_MMIO;
    msg.msg_hdr.i.subtype = IOM_VIRTIO_MMIO_REGISTER;
    msg.msg.delegate.max_handles = count;
    memcpy(msg.handles, handles, (size_t) count * sizeof(handles[0]));
    if (virtio_msg(&msg) == -1) {
        printf("lkl-contain: FAIL register handles send: %s\n",
               strerror(errno));
        return -1;
    }
    if (msg.rep_hdr.reply_status != EOK) {
        printf("lkl-contain: FAIL register handles status=%u\n",
               msg.rep_hdr.reply_status);
        return -1;
    }
    return 0;
}

static int expect_delegate(uint32_t max_handles, int want_status)
{
    struct virtio_mmio_message msg;

    memset(&msg, 0, sizeof(msg));
    msg.msg_hdr.i.type = _IO_MSG;
    msg.msg_hdr.i.combine_len = sizeof(msg);
    msg.msg_hdr.i.protocol = _IOMSG_VIRTIO_MMIO;
    msg.msg_hdr.i.subtype = IOM_VIRTIO_MMIO_DELEGATE;
    msg.msg.delegate.device_id = CONTAIN_DELEGATE_DEVICE;
    msg.msg.delegate.max_handles = max_handles;
    msg.msg.delegate.pid = getpid();
    if (virtio_msg(&msg) == -1) {
        printf("lkl-contain: FAIL delegate send: %s\n", strerror(errno));
        return -1;
    }
    if (msg.rep_hdr.reply_status != (uint32_t) want_status) {
        printf("lkl-contain: FAIL delegate status=%u want=%d count=%u\n",
               msg.rep_hdr.reply_status, want_status, msg.rep_hdr.reply_count);
        return -1;
    }
    if ((want_status == EOK) != (msg.rep_hdr.reply_count != 0)) {
        printf("lkl-contain: FAIL delegate count=%u status=%u\n",
               msg.rep_hdr.reply_count, msg.rep_hdr.reply_status);
        return -1;
    }
    return 0;
}

static int expect_query_device(uint32_t device_id,
                               uint32_t max_handles,
                               int want_status,
                               uint32_t want_count,
                               struct rtmux_resource_handle *handles)
{
    struct virtio_mmio_message msg;

    memset(&msg, 0, sizeof(msg));
    msg.msg_hdr.i.type = _IO_MSG;
    msg.msg_hdr.i.combine_len = sizeof(msg);
    msg.msg_hdr.i.protocol = _IOMSG_VIRTIO_MMIO;
    msg.msg_hdr.i.subtype = IOM_VIRTIO_MMIO_QUERY;
    msg.msg.delegate.device_id = device_id;
    msg.msg.delegate.max_handles = max_handles;
    if (virtio_msg(&msg) == -1) {
        printf("lkl-contain: FAIL query send: %s\n", strerror(errno));
        return -1;
    }
    if (msg.rep_hdr.reply_status != (uint32_t) want_status ||
        msg.rep_hdr.reply_count != want_count) {
        printf("lkl-contain: FAIL query status=%u want=%d count=%u "
               "want_count=%u\n",
               msg.rep_hdr.reply_status, want_status, msg.rep_hdr.reply_count,
               want_count);
        return -1;
    }
    if (handles && want_count > 0)
        memcpy(handles, msg.handles,
               (size_t) want_count * sizeof(handles[0]));
    return 0;
}

static int expect_query(uint32_t max_handles,
                        int want_status,
                        uint32_t want_count,
                        struct rtmux_resource_handle *handles)
{
    return expect_query_device(CONTAIN_DELEGATE_DEVICE, max_handles,
                               want_status, want_count, handles);
}

static int delegate_device_to_self(uint32_t device_id,
                                   uint32_t max_handles,
                                   unsigned *out_count)
{
    struct virtio_mmio_message msg;

    memset(&msg, 0, sizeof(msg));
    msg.msg_hdr.i.type = _IO_MSG;
    msg.msg_hdr.i.combine_len = sizeof(msg);
    msg.msg_hdr.i.protocol = _IOMSG_VIRTIO_MMIO;
    msg.msg_hdr.i.subtype = IOM_VIRTIO_MMIO_DELEGATE;
    msg.msg.delegate.device_id = device_id;
    msg.msg.delegate.max_handles = max_handles;
    msg.msg.delegate.pid = getpid();
    if (virtio_msg(&msg) == -1) {
        printf("lkl-contain: FAIL delegate device %#x send: %s\n", device_id,
               strerror(errno));
        return -1;
    }
    if (msg.rep_hdr.reply_status != EOK || msg.rep_hdr.reply_count == 0) {
        printf("lkl-contain: FAIL delegate device %#x status=%u count=%u\n",
               device_id, msg.rep_hdr.reply_status, msg.rep_hdr.reply_count);
        return -1;
    }
    *out_count = msg.rep_hdr.reply_count;
    return 0;
}

static int virtio_iommu_metadata_stream(uint32_t *out_stream)
{
    struct rtmux_resource_handle handles[VIRTIO_MMIO_MAX_HANDLES];
    unsigned count = 0;
    uint32_t stream = RTMUX_RESOURCE_IOMMU_STREAM_NONE;
    bool found = false;

    if (delegate_device_to_self(VIRTIO_ID_NET, VIRTIO_MMIO_MAX_HANDLES,
                                &count) != 0)
        return 1;
    if (expect_query_device(VIRTIO_ID_NET, VIRTIO_MMIO_MAX_HANDLES, EOK,
                            count, handles) != 0)
        return 1;
    for (unsigned i = 0; i < count; i++) {
        if (handles[i].device_id == VIRTIO_ID_NET &&
            handles[i].iommu_phandle != RTMUX_RESOURCE_IOMMU_PHANDLE_NONE &&
            handles[i].reserved != RTMUX_RESOURCE_IOMMU_STREAM_NONE) {
            stream = RTMUX_RESOURCE_IOMMU_STREAM_DECODE(handles[i].reserved);
            found = true;
        }
        rtmux_hwres_release_range(handles[i].base, handles[i].length,
                                  RTMUX_HWRES_MEMORY);
    }
    if (!found) {
        puts("lkl-contain: FAIL no virtio-net IOMMU phandle/stream metadata");
        return 1;
    }
    *out_stream = stream;
    return 0;
}

static int virtio_iommu_metadata(void)
{
    uint32_t stream;

    if (virtio_iommu_metadata_stream(&stream) != 0)
        return 1;
    if (stream != 42) {
        printf("lkl-contain: FAIL virtio-net IOMMU stream=%u\n", stream);
        return 1;
    }
    puts("lkl-contain: virtio-net IOMMU metadata preserved");
    return 0;
}

static int virtio_iommu_domain_preflight(void)
{
    uint32_t stream;
    char did[16];
    char *argv[] = {
        "lkl-iommu-probe",
        "--domain",
        "--did",
        did,
        "--iova",
        "0x400000",
        NULL,
    };
    pid_t child;
    int status;

    if (virtio_iommu_metadata_stream(&stream) != 0)
        return 1;
    if (stream != 42) {
        printf("lkl-contain: FAIL virtio-net IOMMU stream=%u\n", stream);
        return 1;
    }
    snprintf(did, sizeof(did), "%u", stream);
    puts("lkl-contain: virtio-net IOMMU metadata preserved");
    int rc = posix_spawn(&child, "/bin/lkl-iommu-probe", NULL, NULL, argv,
                         environ);
    if (rc != EOK) {
        printf("lkl-contain: FAIL spawn IOMMU domain preflight: %s\n",
               strerror(rc));
        return 1;
    }
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        puts("lkl-contain: FAIL IOMMU domain preflight child");
        return 1;
    }
    return 0;
}

#define BAD_REGISTER_CASES(X)                                                  \
    X(stale_generation, "stale-generation", { handle.generation = 0; })        \
    X(revoked, "revoked", { handle.flags = RTMUX_RESOURCE_HANDLE_F_REVOKED; }) \
    X(iommu_phandle_without_stream, "iommu-phandle-without-stream",            \
      { handle.iommu_phandle = 17; })                                          \
    X(iommu_stream_without_phandle, "iommu-stream-without-phandle",            \
      { handle.reserved = RTMUX_RESOURCE_IOMMU_STREAM_ENCODE(7); })

#define DEFINE_BAD_REGISTER_CASE(case_id, label, setup)           \
    static struct rtmux_resource_handle bad_register_##case_id(void) \
    {                                                             \
        struct rtmux_resource_handle handle = {                   \
            .kind = RTMUX_RESOURCE_MMIO,                          \
            .base = 0x1000,                                       \
            .length = 0x1000,                                     \
            .device_id = CONTAIN_DELEGATE_DEVICE,                 \
            .generation = 1,                                      \
            .irq_vector = 1,                                      \
        };                                                        \
                                                                  \
        setup;                                                    \
        return handle;                                            \
    }

BAD_REGISTER_CASES(DEFINE_BAD_REGISTER_CASE)

struct bad_register_case {
    const char *macro_name;
    const char *name;
    struct rtmux_resource_handle (*make)(void);
};

#define BAD_REGISTER_ENTRY(case_id, label, setup)                             \
    {                                                                         \
        .macro_name = #case_id,                                                \
        .name = label,                                                         \
        .make = bad_register_##case_id,                                        \
    },

static const struct bad_register_case bad_register_cases[] = {
    BAD_REGISTER_CASES(BAD_REGISTER_ENTRY)
};

static int test_typed_mmio_handles(uint64_t base,
                                   uint64_t extra_base,
                                   struct rtmux_resource_handle *stale)
{
    struct rtmux_resource_handle valid = {
        .kind = RTMUX_RESOURCE_MMIO,
        .base = base,
        .length = 0x1000,
        .device_id = CONTAIN_DELEGATE_DEVICE,
        .generation = 1,
        .irq_vector = 1,
        .reserved = RTMUX_RESOURCE_IOMMU_STREAM_ENCODE(7),
        .iommu_phandle = 17,
    };
    struct rtmux_resource_handle duplicate[] = {
        valid,
        {
            .kind = RTMUX_RESOURCE_MMIO,
            .base = base,
            .length = 0x1000,
            .device_id = CONTAIN_DELEGATE_DEVICE,
            .generation = 2,
            .irq_vector = 1,
            .reserved = RTMUX_RESOURCE_IOMMU_STREAM_ENCODE(8),
            .iommu_phandle = 18,
        },
    };
    struct rtmux_resource_handle pair[] = {
        valid,
        {
            .kind = RTMUX_RESOURCE_MMIO,
            .base = extra_base,
            .length = 0x1000,
            .device_id = CONTAIN_DELEGATE_DEVICE,
            .generation = 2,
            .irq_vector = 1,
            .reserved = RTMUX_RESOURCE_IOMMU_STREAM_ENCODE(8),
            .iommu_phandle = 18,
        },
    };
    char *argv[] = {"lkl-contain-test", "--virtio-query-only", NULL};
    struct rtmux_resource_handle returned[2];
    pid_t child;
    int status;

    for (size_t i = 0;
         i < sizeof(bad_register_cases) / sizeof(bad_register_cases[0]); i++) {
        if (expect_bad_register(bad_register_cases[i].make(),
                                bad_register_cases[i].name) != 0) {
            printf("lkl-contain: FAIL bad-register case %s (%s)\n",
                   bad_register_cases[i].name,
                   bad_register_cases[i].macro_name);
            return -1;
        }
    }

    if (register_handles(duplicate, 2) != 0)
        return -1;
    if (expect_delegate(2, EINVAL) != 0)
        return -1;
    if (register_handles(pair, 2) != 0)
        return -1;
    if (expect_delegate(2, EOK) != 0)
        return -1;

    if (posix_spawn(&child, "/bin/lkl-contain-test", NULL, NULL, argv,
                    environ) != EOK) {
        printf("lkl-contain: FAIL spawn wrong-pid query: %s\n",
               strerror(errno));
        return -1;
    }
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        puts("lkl-contain: FAIL wrong-pid query child");
        return -1;
    }

    if (expect_query(1, EMSGSIZE, 0, NULL) != 0)
        return -1;
    if (expect_query(2, EOK, 2, returned) != 0)
        return -1;
    if (returned[0].reserved != RTMUX_RESOURCE_IOMMU_STREAM_ENCODE(7) ||
        returned[1].reserved != RTMUX_RESOURCE_IOMMU_STREAM_ENCODE(8) ||
        returned[0].iommu_phandle != 17 || returned[1].iommu_phandle != 18) {
        printf("lkl-contain: FAIL IOMMU metadata lost %#x/%u %#x/%u\n",
               returned[0].reserved, returned[0].iommu_phandle,
               returned[1].reserved, returned[1].iommu_phandle);
        rtmux_hwres_release_range(returned[0].base, returned[0].length,
                                  RTMUX_HWRES_MEMORY);
        rtmux_hwres_release_range(returned[1].base, returned[1].length,
                                  RTMUX_HWRES_MEMORY);
        return -1;
    }
    *stale = returned[0];

    if (expect_query(2, ENODEV, 0, NULL) != 0) {
        rtmux_hwres_release_range(returned[0].base, returned[0].length,
                                  RTMUX_HWRES_MEMORY);
        rtmux_hwres_release_range(returned[1].base, returned[1].length,
                                  RTMUX_HWRES_MEMORY);
        return -1;
    }
    rtmux_hwres_release_range(returned[0].base, returned[0].length,
                              RTMUX_HWRES_MEMORY);
    rtmux_hwres_release_range(returned[1].base, returned[1].length,
                              RTMUX_HWRES_MEMORY);
    return 0;
}

/* The errno of mapping the page at offset off of fd, or of the memory handle
 * handle when it is not 0, EOK when it mapped.
 */
static int try_map(int fd, uint64_t handle, uint64_t off)
{
    void *p = handle ? mmap_handle(NULL, 4096, PROT_READ, MAP_SHARED, handle,
                                   (off_t) off)
                     : mmap(NULL, 4096, PROT_READ | PROT_NOCACHE, MAP_SHARED,
                            fd, (off_t) off);

    if (p == MAP_FAILED)
        return errno;
    munmap(p, 4096);
    return EOK;
}

/* A memory handle of a new allocatable open of all of typed memory, or 0. */
static uint64_t typed_memory_handle(void)
{
    uint64_t handle;
    int fd = posix_typed_mem_open("/memory", O_RDWR,
                                  POSIX_TYPED_MEM_MAP_ALLOCATABLE);

    if (fd == -1)
        return 0;
    handle = memobj_handle_from_fd(fd, RTMUX_CAP_MEM_MAP_READ);
    close(fd);
    return handle;
}

/* Control for the refusal of RAM: the device window at base still maps through
 * each other way of naming physical addresses, /dev/mem, a SHMCTL_PHYS object
 * and allocatable typed memory. *handlep is left a memory handle of typed
 * memory that nothing has mapped, for the check after containment.
 */
static int test_device_window(uint64_t base, uint64_t *handlep)
{
    static const char name[] = "/lkl-contain-window";
    devctl_mem_object obj = {.size = 4096,
                             .offset = (off64_t) base,
                             .flags = CONTAIN_SHMCTL_PHYS};
    int mem, shm, info = -1, rc;
    uint64_t handle;

    mem = open("/dev/mem", O_RDONLY);
    rc = mem == -1 ? errno : try_map(mem, 0, base);
    if (mem != -1)
        close(mem);
    if (rc != EOK) {
        printf("lkl-contain: FAIL device window through /dev/mem: %s\n",
               strerror(rc));
        return -1;
    }

    (void) shm_unlink(name);
    shm = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    rc = shm == -1 ? errno
                   : devctl(shm, DEVCTL_MEM_OBJECT_SET, &obj, sizeof obj, &info);
    if (rc == EOK)
        rc = info != 0 ? EINVAL : try_map(shm, 0, 0);
    if (shm != -1)
        close(shm);
    (void) shm_unlink(name);
    if (rc != EOK) {
        printf("lkl-contain: FAIL device window through SHMCTL_PHYS: %s\n",
               strerror(rc));
        return -1;
    }

    handle = typed_memory_handle();
    rc = handle == 0 ? errno : try_map(-1, handle, base);
    if (rc != EOK) {
        printf("lkl-contain: FAIL device window through typed memory: %s\n",
               strerror(rc));
        return -1;
    }
    (void) memobj_handle_close(handle);

    /* A handle outlives its descriptor, over whatever is opened after it. */
    handle = typed_memory_handle();
    {
        int other = posix_typed_mem_open("/ramdisk", O_RDWR,
                                         POSIX_TYPED_MEM_ALLOCATE);

        rc = handle == 0 || other == -1 ? errno : try_map(-1, handle, base);
        if (other != -1)
            close(other);
    }
    if (handle)
        (void) memobj_handle_close(handle);
    if (rc != EOK) {
        printf("lkl-contain: FAIL typed handle after another open: %s\n",
               strerror(rc));
        return -1;
    }
    if (!(*handlep = typed_memory_handle())) {
        puts("lkl-contain: FAIL second typed memory handle");
        return -1;
    }
    puts("lkl-contain: device window maps through /dev/mem, SHMCTL_PHYS and "
         "typed memory");
    return 0;
}

int main(int argc, char **argv)
{
    int object = -1, chid = -1, rcvid = -1, peer_control = -1;
    uint64_t object_handle;
    pid_t peer;
    uint64_t base;
    uint64_t claimed_base = 0;
    uint64_t delegated_base = 0;
    uint64_t unclaimed_base = 0;
    struct rtmux_resource_handle stale_handle;
    size_t len;
    void *p;
    int memfd;
    uint64_t typed_handle = 0;
    bool devmem_baseline = false;
    unsigned char byte;

    if (argc == 2 && !strcmp(argv[1], "--virtio-query-only"))
        return virtio_query_only();
    if (argc == 2 && !strcmp(argv[1], "--virtio-iommu-metadata"))
        return virtio_iommu_metadata();
    if (argc == 2 && !strcmp(argv[1], "--virtio-iommu-domain-preflight"))
        return virtio_iommu_domain_preflight();
    if (argc == 5 && !strcmp(argv[1], "--contain-peer"))
        return contain_peer(argv[2], argv[3], argv[4]);
    if (argc == 3 && !strcmp(argv[1], "--contained-child"))
        return contained_child(argv[2]);
    memset(&stale_handle, 0, sizeof(stale_handle));

    if (find_mmio(&base, &len) != 0) {
        puts("lkl-contain: FAIL no hwinfo device with a location tag");
        return 1;
    }
    if (len > 4096)
        len = 4096;

    /* Baseline: the mapping succeeds before containment. */
    p = mmap(NULL, len, PROT_READ | PROT_NOCACHE, MAP_PHYS | MAP_SHARED, NOFD,
             (off_t) base);
    if (p == MAP_FAILED) {
        printf("lkl-contain: FAIL baseline MAP_PHYS @%#lx: %s\n",
               (unsigned long) base, strerror(errno));
        return 1;
    }
    munmap(p, len);
    if (test_device_window(base, &typed_handle) != 0)
        return 1;

    if (find_claimable_ranges(&claimed_base, &delegated_base,
                              &unclaimed_base) != 0) {
        puts("lkl-contain: FAIL no claimable hwres memory ranges");
        return 1;
    }
    if (test_typed_mmio_handles(delegated_base, unclaimed_base,
                                &stale_handle) != 0)
        return 1;

    /* Baseline the fd-backed /dev/mem mmap path if it is in this namespace. Do
     * not pre-read arbitrary physical addresses; after containment, raw
     * /dev/mem I/O must fail before roottask maps physical memory at all.
     */
    memfd = open("/dev/mem", O_RDONLY);
    if (memfd >= 0) {
        p = mmap(NULL, len, PROT_READ | PROT_NOCACHE, MAP_SHARED, memfd,
                 (off_t) base);
        if (p != MAP_FAILED) {
            devmem_baseline = true;
            munmap(p, len);
        }
    }

    if (phys_object(base, &object) != EOK ||
        !(object_handle =
              memobj_handle_from_fd(object, RTMUX_CAP_MEM_MAP_READ)) ||
        (peer = contain_peer_spawn(unclaimed_base, base, &chid, &rcvid,
                                   &peer_control)) == -1) {
        printf("lkl-contain: FAIL fixtures before containment: %s\n",
               strerror(errno));
        return 1;
    }

    /* The refusals below are of containment, not of the requests: an uncontained
     * process made the same ones for itself.
     */
    if (peer_control != 0 || peer_phys_map(peer, base) != EOK) {
        printf("lkl-contain: FAIL peer's own claim errno=%d, map errno=%d\n",
               peer_control & 0xffff, peer_control >> 16);
        return 1;
    }
    if (rtmux_phys_contain() != EOK) {
        printf("lkl-contain: FAIL rtmux_phys_contain: %s\n", strerror(errno));
        return 1;
    }

    {
        hwres_claim_t claim = {
            .length = 4096,
            .align = 4096,
            .start = unclaimed_base,
            .end = unclaimed_base + 4095U,
            .flags = HWRES_MEMORY | HWRES_FLAG_RANGE,
            .name = "",
        };

        if (hwres_claim_one(&claim) != -1 || errno != EPERM) {
            printf("lkl-contain: FAIL self hwres claim after contain: %s\n",
                   strerror(errno));
            return 1;
        }
        if (hwres_create_one(&claim) != -1 || errno != EPERM) {
            printf("lkl-contain: FAIL self hwres create after contain: %s\n",
                   strerror(errno));
            return 1;
        }
    }

    /* Anonymous MAP_PHYS (DMA-style buffer) must remain allowed. */
    p = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
             MAP_PHYS | MAP_ANON | MAP_SHARED, NOFD, 0);
    if (p == MAP_FAILED) {
        printf("lkl-contain: FAIL anon MAP_PHYS refused after contain: %s\n",
               strerror(errno));
        return 1;
    }
    munmap(p, 4096);

    p = mmap(NULL, 4096, PROT_READ | PROT_NOCACHE, MAP_PHYS | MAP_SHARED, NOFD,
             (off_t) claimed_base);
    if (p == MAP_FAILED) {
        printf("lkl-contain: FAIL claimed MAP_PHYS refused after contain: %s\n",
               strerror(errno));
        return 1;
    }
    munmap(p, 4096);

    p = mmap(NULL, 4096, PROT_READ | PROT_NOCACHE, MAP_PHYS | MAP_SHARED, NOFD,
             (off_t) unclaimed_base);
    if (p != MAP_FAILED) {
        puts("lkl-contain: FAIL unclaimed MAP_PHYS allowed after contain");
        munmap(p, 4096);
        return 1;
    }
    if (errno != EPERM) {
        printf("lkl-contain: FAIL unclaimed MAP_PHYS errno=%d (want EPERM)\n",
               errno);
        return 1;
    }

    p = mmap(NULL, (size_t) stale_handle.length, PROT_READ | PROT_NOCACHE,
             MAP_PHYS | MAP_SHARED, NOFD, (off_t) stale_handle.base);
    if (p != MAP_FAILED) {
        puts("lkl-contain: FAIL consumed typed handle mapped after release");
        munmap(p, (size_t) stale_handle.length);
        return 1;
    }
    if (errno != EPERM) {
        printf("lkl-contain: FAIL consumed typed handle errno=%d "
               "(want EPERM)\n", errno);
        return 1;
    }

    /* The specific-address mapping that just worked must now be refused. */
    p = mmap(NULL, len, PROT_READ | PROT_NOCACHE, MAP_PHYS | MAP_SHARED, NOFD,
             (off_t) base);
    if (p != MAP_FAILED) {
        puts("lkl-contain: FAIL specific-address MAP_PHYS allowed after contain");
        munmap(p, len);
        return 1;
    }
    if (errno != EPERM) {
        printf("lkl-contain: FAIL contained MAP_PHYS errno=%d (want EPERM)\n",
               errno);
        return 1;
    }

    /* The fd-backed /dev/mem path must be sealed too (it acquires MAP_PHYS
     * inside devmem_check, after the explicit-flag branch).
     */
    if (devmem_baseline) {
        p = mmap(NULL, len, PROT_READ | PROT_NOCACHE, MAP_SHARED, memfd,
                 (off_t) base);
        if (p != MAP_FAILED) {
            puts("lkl-contain: FAIL /dev/mem mapping allowed after contain");
            munmap(p, len);
            close(memfd);
            return 1;
        }
        if (errno != EPERM) {
            printf("lkl-contain: FAIL /dev/mem map errno=%d (want EPERM)\n",
                   errno);
            close(memfd);
            return 1;
        }
    }
    if (memfd >= 0) {
        if (pread(memfd, &byte, 1, (off_t) base) != -1) {
            puts("lkl-contain: FAIL /dev/mem read allowed after contain");
            close(memfd);
            return 1;
        }
        if (errno != EPERM) {
            printf("lkl-contain: FAIL /dev/mem read errno=%d (want EPERM)\n",
                   errno);
            close(memfd);
            return 1;
        }
    }
    if (memfd >= 0)
        close(memfd);

    /* Typed memory names the address by offset: sealed with the rest. */
    {
        int rc = try_map(-1, typed_handle, base);

        if (rc != EPERM) {
            printf("lkl-contain: FAIL typed memory after contain: errno=%d "
                   "(want EPERM)\n",
                   rc);
            return 1;
        }
    }
    (void) memobj_handle_close(typed_handle);

    if (test_contain_reach(base, claimed_base, unclaimed_base, object,
                           object_handle, peer, chid, rcvid) != 0)
        return 1;

    printf("lkl-contain: typed MMIO misuse sealed, claimed MAP_PHYS allowed, "
           "unclaimed sealed, /dev/mem mmap(%s), /dev/mem read(%s), "
           "anon exempt\n",
           devmem_baseline ? "checked" : "unavailable",
           memfd >= 0 ? "checked" : "unavailable");
    puts("lkl-contain: PASS");
    return 0;
}
