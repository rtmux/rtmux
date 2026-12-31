/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * sysfs - synthesized read-only I/O service mounted at /sys.
 *
 * /proc keeps just per-pid directories; everything that's "the kernel
 * describing itself" lives here.
 *
 * /sys/log — roottask's log ring, root only (mode 0400). Streamed from the ring
 * by absolute sequence, not snapshotted: it is larger than roottask's arena.
 *
 * Initial entries:
 *
 * /sys/cmdline — kernel boot command line (read from syspage)
 *
 * /sys/version — RTMUX_VERSION_STRING " " RTMUX_BUILD_DATE
 *
 * /sys/kernelversion — kernel release and build id (read from syspage)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <align.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/iomsg.h>
#include <sys/mount.h>
#include <sys/syspage.h>
#include <devctl/common.h>
#include "externs.h"
#include <generated/autoconf.h> /* CONFIG_MAX_BOOTLINE_SIZE */
#include <rtmux-version.h>
#include <private/kstats.h>
#include <private/priv-calls.h>
#include "mm-internal.h"
#include "root-process.h"
#include "pinode.h"
#include "root-log.h"
#include "sysfs-ocb.h"
#include <ioserv-reply.h>
#include "root-mutex.h"

/* Buffer sizes derived from the actual constraints they bound. A hardcoded
 * literal here would silently truncate /sys/cmdline if a future Kconfig change
 * bumps CONFIG_MAX_BOOTLINE_SIZE.
 */

/* RTMUX_VERSION_STRING + ' ' + RTMUX_BUILD_DATE + '\n' + NUL. sizeof on a
 * string literal includes the NUL — we add one extra for the separator +
 * newline; the second NUL is absorbed.
 */
#define SYSFS_VERSION_BUFSZ \
    (sizeof(RTMUX_VERSION_STRING) + sizeof(RTMUX_BUILD_DATE) + 2)

/* boot_command_line + '\n' + NUL.  Tracks the kernel-side limit. */
#define SYSFS_CMDLINE_BUFSZ (CONFIG_MAX_BOOTLINE_SIZE + 2)

/* board_compatible[128] in board.c, with '\n' + NUL. */
#define SYSFS_BOARD_BUFSZ (128 + 2)
#define SYSFS_IOSERV_ACCOUNTING_BUFSZ 2048
#define SYSFS_NAMESPACE_STATS_BUFSZ 512

/* /sys/kstats at every field's widest (20 digits for a 64-bit value, 10 for a
 * 32-bit one): three lines per soul pool, none longer than its .reserved line,
 * then the other gauges (bounded by SYSFS_KSTATS_GAUGES, which
 * scripts/check-kstats-keys.py checks against their widest) and a timer.N.intr
 * line of at most 40 bytes per hart. A snapshot that still does not fit ends in
 * kstats.truncated=1, which has room of its own.
 */
#define SYSFS_KSTATS_POOL(name, var) \
    +3 * (sizeof("soul." #name ".reserved=\n") - 1 + 10)
#define SYSFS_KSTATS_POOLS (0 KSTAT_SOUL_LIST(SYSFS_KSTATS_POOL))
#define SYSFS_KSTATS_GAUGES 2624
#if defined(CONFIG_INSTRUMENTATION) && defined(__riscv)
#define SYSFS_KSTATS_PRECHECK                                                  \
    (sizeof("mmapfd.precheck_samples=\n") + 20 +                               \
     sizeof("mmapfd.precheck_steps=\n") + 20 +                                 \
     sizeof("mmapfd.precheck_ticks=\n") + 20 +                                 \
     sizeof("mmapfd.precheck_snapshot_valid=\n") + 10 +                        \
     sizeof("mmapfd.precheck_max_steps=\n") + 10 +                             \
     sizeof("mmapfd.precheck_max_vector=\n") + 10 +                            \
     sizeof("mmapfd.precheck_max_nodes=\n") + 10 +                             \
     sizeof("mmapfd.precheck_max_ticks=\n") + 20 +                             \
     sizeof("mmapfd.precheck_ticks_per_sec=\n") + 20 +                         \
     sizeof("mmapfd.hold_segments=\n") + 20 + sizeof("mmapfd.hold_ticks=\n") + \
     20 + sizeof("mmapfd.hold_max_ticks=\n") + 20 +                            \
     sizeof("mmapfd.hold_clock_backwards=\n") + 20 +                           \
     sizeof("mmapfd.hold_snapshot_valid=\n") + 10 +                            \
     sizeof("mmapfd.object_peak=\n") + 10 + sizeof("mmapfd.zombie_peak=\n") +  \
     10)
#else
#define SYSFS_KSTATS_PRECHECK 0
#endif
#define SYSFS_KSTATS_HART 40
#define SYSFS_KSTATS_TRUNCATED "kstats.truncated=1\n"
#define SYSFS_KSTATS_BUFSZ                                              \
    (SYSFS_KSTATS_POOLS + SYSFS_KSTATS_GAUGES + SYSFS_KSTATS_PRECHECK + \
     SYSFS_KSTATS_HART * CONFIG_PROCESSORS_MAX +                        \
     sizeof(SYSFS_KSTATS_TRUNCATED))

static dev_t sysfs_devno;

/* The two synthesized files. Content is materialised once at sysfs_init time
 * and stays valid for the life of roottask.
 */
static char sysfs_cmdline[SYSFS_CMDLINE_BUFSZ];
static const char *sysfs_cmdline_ptr; /* always = sysfs_cmdline */
static size_t sysfs_cmdline_len;
static char sysfs_version[SYSFS_VERSION_BUFSZ];
static const char *sysfs_version_ptr; /* always = sysfs_version */
static size_t sysfs_version_len;
static char sysfs_board[SYSFS_BOARD_BUFSZ];
static const char *sysfs_board_ptr; /* always = sysfs_board */
static size_t sysfs_board_len;
/* release[64] + ' ' + build_id[16] + '\n' + NUL. */
static char sysfs_kernelversion[64 + 1 + 16 + 2];
static const char *sysfs_kernelversion_ptr; /* always = sysfs_kernelversion */
static size_t sysfs_kernelversion_len;

static size_t synth_namespace_stats(char *buf, size_t cap)
{
    return namespace_stats_snapshot(buf, cap);
}

/* A /sys/kstats snapshot being written. room holds back the space of the
 * kstats.truncated line, which a block that does not fit asks for.
 */
struct kstats_out {
    char *buf;
    size_t room;
    size_t len;
    bool truncated;
};

/* Append one block of lines to the snapshot, or none of it if it won't fit. */
static void __attribute__((format(printf, 2, 3)))
kstats_put(struct kstats_out *o, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (o->len >= o->room) {
        o->truncated = true;
        return;
    }
    va_start(ap, fmt);
    n = vsnprintf(o->buf + o->len, o->room - o->len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t) n >= o->room - o->len)
        o->truncated = true;
    else
        o->len += (size_t) n;
}

/* Roottask's own connections, fd and side channel, those with a live channel; a
 * walk of its connection vectors, made only for a /sys/kstats read. *stale
 * receives how many it still holds whose channel is gone. One walk with an info
 * buffer classifies each by RTMUX_FLG_COF_DEAD, so a channel that dies
 * meanwhile cannot be counted in neither. Filling the buffer can fail with
 * ENOSPC (no endpoint capability left); the live count is then taken by a walk
 * without a buffer, which skips dead connections, and *partial is set, since
 * *stale counts only those seen before the failure.
 */
static unsigned roottask_connections(unsigned *stale, bool *partial)
{
    struct _server_info info;
    unsigned n = 0;
    int coid = 0;

    *stale = 0;
    *partial = false;
    for (int r; (r = connect_server_info(0, (uint64_t) coid, &info)) != -1;
         coid = r + 1) {
        if (info.flags & RTMUX_FLG_COF_DEAD)
            ++*stale;
        else
            n++;
    }
    if (errno != ENOSPC)
        return n;
    *partial = true;
    n = 0;
    coid = 0;
    for (int r; (r = connect_server_info(0, (uint64_t) coid, NULL)) != -1;
         coid = r + 1)
        n++;
    return n;
}

/* /sys/kstats: "key=value" lines, one per gauge. Keys are documented in
 * docs/kstats.md. Only aggregate counts; no object ids or pointers.
 */
static size_t synth_kstats(char *buf, size_t cap)
{
    static const char *const names[KSTAT_SOUL_COUNT] = {
#define KSTAT_SOUL_NAME(name, var) [KSTAT_SOUL_##name] = #name,
        KSTAT_SOUL_LIST(KSTAT_SOUL_NAME)
#undef KSTAT_SOUL_NAME
    };
    struct kstat_soul_rec recs[KSTAT_SOUL_COUNT];
    unsigned count = 0;
    uint64_t timer_intr[CONFIG_PROCESSORS_MAX];
    struct kcall_args_soul_stats ks = {
        .out = recs,
        .n = KSTAT_SOUL_COUNT,
        .count_out = &count,
        .timer_intr = timer_intr,
        .timer_n = CONFIG_PROCESSORS_MAX,
    };
    unsigned timer_count;
    uint64_t reply_refusals;
    struct kstats_out o = {
        .buf = buf,
        .room = cap >= sizeof SYSFS_KSTATS_TRUNCATED
                    ? cap - (sizeof SYSFS_KSTATS_TRUNCATED - 1)
                    : 0,
    };
    int rc; /* soul_stats status */

    rc = soul_stats(&ks);
    if (rc != EOK) {
        /* Say so rather than return a file that looks healthy but has no pool
         * gauges.
         */
        count = 0;
        kstats_put(&o, "soul.error=%d\n", rc);
    }
    for (unsigned i = 0; i < count; i++)
        kstats_put(&o,
                   "soul.%s.used=%u\nsoul.%s.reserved=%u\nsoul.%s.total=%u\n",
                   names[recs[i].id], recs[i].used, names[recs[i].id],
                   recs[i].reserved, names[recs[i].id], recs[i].total);
    kstats_put(&o,
               "thread.live=%u\ntimeout.live=%u\n"
               "prio.reply_depth=%u\nprio.reply_depth_overflow=%llu\n"
               "channel.gate_overflows=%llu\n",
               ks.live_threads, ks.live_timeouts, ks.prio_reply_depth,
               (unsigned long long) ks.prio_reply_overflow,
               (unsigned long long) ks.chan_gate_overflows);

    if (syscall_priv(__KSYS_PRIV_REPLY_STALE_GEN_REFUSALS, &reply_refusals) ==
        0)
        kstats_put(&o, "ipc.reply_stale_gen_refusals=%llu\n",
                   (unsigned long long) reply_refusals);

    /* kheap.rt_allocs only from a kernel that counts it, so a reader cannot
     * take a missing profile for a clean run.
     */
    if (rc == EOK && ks.heap.rt_profile)
        kstats_put(&o,
                   "kheap.allocs=%llu\nkheap.rt_allocs=%llu\n"
                   "kheap.used_bytes=%llu\n",
                   (unsigned long long) ks.heap.allocs,
                   (unsigned long long) ks.heap.rt_allocs,
                   (unsigned long long) ks.heap.used_bytes);
    else if (rc == EOK)
        kstats_put(&o, "kheap.allocs=%llu\nkheap.used_bytes=%llu\n",
                   (unsigned long long) ks.heap.allocs,
                   (unsigned long long) ks.heap.used_bytes);
    {
        struct roottask_heap_stats hs;
        memsize_t largest_run, free_bytes = pa_free_sizes(&largest_run);

        roottask_heap_stats(&hs);
        kstats_put(&o,
                   "vm.rollback_pages=%lu\npa.free_bytes=%llu\n"
                   "pa.largest_free_run=%llu\nroottask.heap_used=%zu\n"
                   "roottask.heap_size=%zu\nroottask.heap_largest=%zu\n"
                   "roottask.loader_context_bytes=%zu\n"
                   "roottask.loader_context_failures=%u\n"
                   "roottask.wait_entries=%u\n",
                   pte_rollback_pages(), (unsigned long long) free_bytes,
                   (unsigned long long) largest_run, hs.used, hs.arena,
                   hs.largest, loader_context_bytes(),
                   loader_context_failures(), proc_wait_entries());
    }
    {
        ioserv_reply_counters_t rcs;

        /* roottask's own process-local libc counter, not a system-wide one. */
        ioserv_reply_counters_snapshot(&rcs);
        kstats_put(&o, "ioserv.disconnects=%llu\n",
                   (unsigned long long) rcs.disconnects);
    }
    {
        unsigned live, mappings, peak, conns, stale;
        bool partial;

        cpiofs_ocb_stats(&live, &mappings, &peak);
        conns = roottask_connections(&stale, &partial);
        kstats_put(&o,
                   "cpiofs.ocbs=%u\ncpiofs.ocb_mappings=%u\n"
                   "cpiofs.ocb_peak=%u\nmmapfd.zombies=%u\n"
                   "mmapfd.objects=%u\nmmapfd.handoffs=%u\n"
                   "mmapfd.stranded=%u\nroottask.connections=%u\n"
                   "roottask.connections_stale=%u\n"
                   "roottask.connections_partial=%u\n"
                   "mmapfd.private_maps=%lu\nmmapfd.private_map_msgs=%lu\n",
                   live, mappings, peak, vm_fd_zombie_count(),
                   vm_fd_object_count(), vm_fd_handoff_count(),
                   vm_fd_stranded_count(), conns, stale, partial ? 1U : 0U,
                   vm_fd_private_map_count(), vm_fd_private_map_msg_count());
    }
#if defined(CONFIG_INSTRUMENTATION) && defined(__riscv)
    {
        struct vm_fd_precheck_stats scan;

        vm_fd_precheck_stats(&scan);
        kstats_put(
            &o,
            "mmapfd.precheck_samples=%llu\n"
            "mmapfd.precheck_snapshot_valid=%u\n"
            "mmapfd.precheck_steps=%llu\nmmapfd.precheck_max_steps=%u\n"
            "mmapfd.precheck_ticks=%llu\n"
            "mmapfd.precheck_max_vector=%u\nmmapfd.precheck_max_ticks=%llu\n"
            "mmapfd.precheck_max_nodes=%u\n"
            "mmapfd.precheck_ticks_per_sec=%llu\n"
            "mmapfd.hold_segments=%llu\n"
            "mmapfd.hold_ticks=%llu\n"
            "mmapfd.hold_max_ticks=%llu\n"
            "mmapfd.hold_clock_backwards=%llu\n"
            "mmapfd.hold_snapshot_valid=%u\n"
            "mmapfd.object_peak=%u\nmmapfd.zombie_peak=%u\n",
            (unsigned long long) scan.samples, scan.valid,
            (unsigned long long) scan.steps, scan.max_steps,
            (unsigned long long) scan.ticks, scan.max_vector,
            (unsigned long long) scan.max_ticks, scan.max_nodes,
            (unsigned long long) SYSPAGE_ENTRY(qtime)->cycles_per_sec,
            (unsigned long long) scan.hold_segments,
            (unsigned long long) scan.hold_ticks,
            (unsigned long long) scan.hold_max_ticks,
            (unsigned long long) scan.hold_clock_backwards, scan.hold_valid,
            scan.object_peak, scan.zombie_peak);
    }
#endif

#ifdef CONFIG_DEBUG_INJECT
    kstats_put(&o, "mmapfd.debug_setname_done=%u\n",
               vm_fd_debug_setname_done());
#endif

    /* The TLB and I-cache counters come from the same kernel call as the pools:
     * left out, not shown as zeros, when it failed (soul.error says so).
     */
    if (rc == EOK)
        kstats_put(&o,
                   "tlb.remote_shootdowns=%llu\ntlb.load_starts=%llu\n"
                   "tlb.load_windows=%llu\ntlb.load_shootdowns=%llu\n"
                   "tlb.load_shootdowns_max=%u\ntlb.load_icache=%llu\n"
                   "tlb.load_icache_max=%u\ntlb.load_over_half=%llu\n"
                   "icache.remote_syncs=%llu\ntlb.remote_extra_targets=%llu\n"
                   "tlb.refresh_breaks=%llu\ntlb.refresh_xfer_marked=%llu\n"
                   "tlb.refresh_flush_timeouts=%llu\n"
                   "tlb.refresh_drain_timeouts=%llu\n",
                   (unsigned long long) ks.tlb.remote_shootdowns,
                   (unsigned long long) ks.tlb.load_starts,
                   (unsigned long long) ks.tlb.load_windows,
                   (unsigned long long) ks.tlb.load_shootdowns,
                   (unsigned) ks.tlb.load_shootdowns_max,
                   (unsigned long long) ks.tlb.load_icache,
                   (unsigned) ks.tlb.load_icache_max,
                   (unsigned long long) ks.tlb.load_over_half,
                   (unsigned long long) ks.tlb.icache_remote_syncs,
                   (unsigned long long) ks.tlb.remote_extra_targets,
                   (unsigned long long) ks.tlb.refresh_breaks,
                   (unsigned long long) ks.tlb.refresh_xfer_marked,
                   (unsigned long long) ks.tlb.refresh_flush_timeouts,
                   (unsigned long long) ks.tlb.refresh_drain_timeouts);
    {
        unsigned long loads, msgs, fds, fd_calls;
        unsigned msgs_max;

        loader_image_stats(&loads, &msgs, &msgs_max);
        loader_fd_stats(&fds, &fd_calls);
        kstats_put(&o,
                   "loader.images=%lu\nloader.image_msgs=%lu\n"
                   "loader.image_msgs_max=%u\nloader.fds=%lu\n"
                   "loader.fd_calls=%lu\n",
                   loads, msgs, msgs_max, fds, fd_calls);
    }
    {
        uint64_t reap_max, reap_slow, repeats;

        proc_exit_reap_stats(&reap_max, &reap_slow, &repeats);
        kstats_put(&o,
                   "exit.reap_max_ns=%llu\nexit.reap_over_100ms=%llu\n"
                   "exit.terminate_repeats=%llu\nexit.lost_notices=%llu\n",
                   (unsigned long long) reap_max,
                   (unsigned long long) reap_slow, (unsigned long long) repeats,
                   (unsigned long long) proc_reaper_lost());
    }
    if (rc == EOK) {
        const struct kstat_timer_expiry *e = &ks.expiry;

        kstats_put(&o,
                   "timer.expiry.seq=%llu\ntimer.expiry.torn=%u\n"
                   "timer.expiry.slots=%u\ntimer.expiry.timers=%u\n"
                   "timer.expiry.fires=%u\ntimer.expiry.capped=%u\n"
                   "timer.expiry.others=%u\n"
                   "timer.expiry.rebuild_slots=%u\n"
                   "timer.expiry.rebuild_entries=%u\n"
                   "timer.expiry.rebuild_lowers=%u\n"
                   "timer.expiry.walk_instret=%llu\n"
                   "timer.expiry.recompute_instret=%llu\n"
                   "timer.expiry.drain_instret=%llu\n",
                   (unsigned long long) e->seq, e->torn, e->slots, e->timers,
                   e->fires, e->capped, e->others, e->rebuild_slots,
                   e->rebuild_entries, e->rebuild_lowers,
                   (unsigned long long) e->walk_instret,
                   (unsigned long long) e->recompute_instret,
                   (unsigned long long) e->drain_instret);
    }
    timer_count = ks.timer_count;
    if (rc == EOK && timer_count > CONFIG_PROCESSORS_MAX)
        timer_count = CONFIG_PROCESSORS_MAX;
    for (unsigned h = 0; rc == EOK && h < timer_count; h++)
        kstats_put(&o, "timer.%u.intr=%llu\n", h,
                   (unsigned long long) timer_intr[h]);

    /* The space held back from room takes this line. */
    if (o.truncated && o.room) {
        memcpy(buf + o.len, SYSFS_KSTATS_TRUNCATED,
               sizeof SYSFS_KSTATS_TRUNCATED);
        o.len += sizeof SYSFS_KSTATS_TRUNCATED - 1;
    }
    return o.len;
}

static size_t synth_ioserv_accounting(char *buf, size_t cap)
{
    return namespace_accounting_snapshot(buf, cap);
}

/* Static directory listing. Order matters — readdir walks it.
 *
 * An entry is either *static* (content_ptr/content_len_ptr point to a post-init
 * buffer that lives forever, e.g. /sys/version) or *dynamic* (synth()
 * materialises a snapshot into a per-open buffer at open time). When synth is
 * non-NULL, content_ptr and content_len_ptr are ignored. dyn_bufsz must be set
 * to a comfortable upper bound on the synthesized output.
 *
 * A *stream* entry (stream_read non-NULL) is too big to snapshot. Open records
 * the window the ring holds, and each read pulls at most dyn_bufsz bytes from
 * it through stream_read into the per-open dyn_buf. mode is the permission
 * bits; open fails with EACCES for a non-root caller unless others may read.
 * stat reaches the same open path, so it fails the same way: intended, there is
 * no separate metadata gate.
 */
struct sysfs_entry {
    const char *name;
    const char *const *content_ptr;
    const size_t *content_len_ptr;
    size_t (*synth)(char *buf, size_t cap);
    size_t dyn_bufsz;
    unsigned mode;
    ssize_t (*stream_read)(char *dst, uint64_t *seq, uint64_t limit, size_t n);
};

static const struct sysfs_entry sysfs_entries[] = {
    {"board", &sysfs_board_ptr, &sysfs_board_len, NULL, 0, 0444, NULL},
    {"cmdline", &sysfs_cmdline_ptr, &sysfs_cmdline_len, NULL, 0, 0444, NULL},
    {"namespace-stats", NULL, NULL, synth_namespace_stats,
     SYSFS_NAMESPACE_STATS_BUFSZ, 0444, NULL},
    {"ioserv-accounting", NULL, NULL, synth_ioserv_accounting,
     SYSFS_IOSERV_ACCOUNTING_BUFSZ, 0444, NULL},
    {"kernelversion", &sysfs_kernelversion_ptr, &sysfs_kernelversion_len, NULL,
     0, 0444, NULL},
    {"kstats", NULL, NULL, synth_kstats, SYSFS_KSTATS_BUFSZ, 0444, NULL},
    {"log", NULL, NULL, NULL, ROOT_LOG_READ_MAX, 0400, root_log_read},
    {"version", &sysfs_version_ptr, &sysfs_version_len, NULL, 0, 0444, NULL},
};
#define SYSFS_NENTRIES \
    ((int) (sizeof(sysfs_entries) / sizeof(sysfs_entries[0])))

/* Resolve a path relative to /sys. On success returns the kind:
 *   0 — not found
 *   1 — root directory
 *   2 — known file (sets *idx_out to the entry index)
 *
 * Caller is expected to inspect sysfs_entries[*idx_out].synth to decide whether
 * the entry is static or dynamic.
 */
static int resolve_path(const char *path, int *idx_out)
{
    /* "/sys" itself, or "/sys/" — the root directory */
    if (path[0] == '\0' || (path[0] == '/' && path[1] == '\0'))
        return 1;

    if (path[0] == '/')
        path++;

    for (int i = 0; i < SYSFS_NENTRIES; i++) {
        if (!strcmp(path, sysfs_entries[i].name)) {
            *idx_out = i;
            return 2;
        }
    }
    return 0;
}

/* Take a fresh ring window for a stream entry: everything the ring holds now.
 */
static void stream_resample(struct sysfs_ocb *ocb)
{
    root_log_bounds(&ocb->start_seq, &ocb->end_seq);
    ocb->size = (size_t) (ocb->end_seq - ocb->start_seq);
}

/* Give back an OCB that sysfs_open set up, with its buffer. */
static void sysfs_ocb_release(struct sysfs_ocb *ocb)
{
    free(ocb->dyn_buf);
    ocb->dyn_buf = NULL;
    (void) pthread_mutex_destroy(&ocb->pos_lock);
    sysfs_ocb_free(ocb);
}

/* Connect functions */
static int sysfs_open(ioserv_context_t *ctp,
                      io_open_t *msg,
                      void *extra,
                      void *reserved)
{
    int kind, idx = -1;
    struct sysfs_ocb *ocb;

    (void) extra;
    (void) reserved;
    kind = resolve_path(msg->connect.path, &idx);
    if (kind == 0)
        return ENOENT;

    if (!(ocb = sysfs_ocb_alloc()))
        return ENOMEM;
    if (root_mutex_init_pi_r(&ocb->pos_lock) != EOK) {
        sysfs_ocb_free(ocb);
        return ENOMEM;
    }

    if (kind == 1) {
        ocb->mode = S_IFDIR | 0555;
        ocb->idx = -1;
    } else {
        const struct sysfs_entry *e = &sysfs_entries[idx];

        if (!(e->mode & 0004) && !proc_isaccess(0, &ctp->info)) {
            sysfs_ocb_release(ocb);
            return EACCES;
        }
        ocb->mode = S_IFREG | e->mode;
        ocb->idx = idx;
        if (e->stream_read) {
            ocb->dyn_buf = malloc(e->dyn_bufsz);
            if (!ocb->dyn_buf) {
                sysfs_ocb_release(ocb);
                return ENOMEM;
            }
            stream_resample(ocb);
        } else if (e->synth) {
            /* Dynamic — snapshot into a per-open buffer. */
            ocb->dyn_buf = malloc(e->dyn_bufsz);
            if (!ocb->dyn_buf) {
                sysfs_ocb_release(ocb);
                return ENOMEM;
            }
            ocb->size = e->synth(ocb->dyn_buf, e->dyn_bufsz);
            ocb->data = ocb->dyn_buf;
        } else {
            ocb->data = *e->content_ptr;
            ocb->size = *e->content_len_ptr;
        }
    }
    ocb->pos = 0;

    if (ioserv_open_bind(ctp, ocb, 0) == -1) {
        int err = errno;

        sysfs_ocb_release(ocb);
        return err;
    }
    return EOK;
}

/* Lock the offset of ocb. A description with a buffer of its own (dyn_buf) is
 * held while a read copies to its reader, which may need another worker of
 * roottask for the reader's pages, so a waiter takes a spare one first and
 * fails with EAGAIN when there is none; other holders do not wait under it.
 */
static int sysfs_pos_lock(struct sysfs_ocb *ocb)
{
    if (ocb->dyn_buf)
        return root_mutex_lock_spare(&ocb->pos_lock);
    root_mutex_lock(&ocb->pos_lock);
    return EOK;
}

static int sysfs_fdinfo(ioserv_context_t *ctp, io_fdinfo_t *msg, void *handle)
{
    struct sysfs_ocb *ocb = handle;
    char path[64];
    off_t pos;
    size_t size;
    int status;

    if (!ocb)
        return EBADF;

    /* A read or a seek may be moving the offset, and a seek remaking the
     * snapshot, which changes the size.
     */
    status = sysfs_pos_lock(ocb);
    if (status != EOK)
        return status;
    pos = ocb->pos;
    size = ocb->size;
    pthread_mutex_unlock(&ocb->pos_lock);
    if (ocb->idx < 0)
        snprintf(path, sizeof path, "/sys");
    else
        snprintf(path, sizeof path, "/sys/%s", sysfs_entries[ocb->idx].name);
    return ioserv_fdinfo_reply(ctp, msg, ocb->mode, (uint64_t) pos,
                               (uint64_t) size, path);
}

/* IO functions */
static int sysfs_readdir(ioserv_context_t *ctp, io_read_t *msg, void *handle)
{
    struct sysfs_ocb *ocb = handle;
    struct dirent *dp = (struct dirent *) (void *) msg;
    size_t used = 0;
    size_t max = min((size_t) msg->i.nbytes, ioserv_msg_room(ctp));
    off_t pos;

    /* The entries go out in this worker's own message buffer, so the lock ends
     * with the walk.
     */
    root_mutex_lock(&ocb->pos_lock);
    for (pos = ocb->pos; pos < SYSFS_NENTRIES; pos++) {
        const char *name = sysfs_entries[pos].name;

        if (ioserv_dirent_add(dp, max, &used, (ino_t) (pos + 2), 0, name,
                              strlen(name)) < 0)
            break;
    }
    proc_pgrp_loader_window(PGRP_WINDOW_FILE_POS, ctp->info.pid);
    ocb->pos = pos;
    pthread_mutex_unlock(&ocb->pos_lock);
    if (used == 0 && pos < SYSFS_NENTRIES)
        return EINVAL; /* the next entry does not fit */

    _IO_SET_READ_NBYTES(ctp, used);
    if (used > 0) {
        SETIOV(ctp->iov, dp, used);
        return IOSERV_NPARTS(1);
    }
    return EOK;
}

/* A read at the offset of the open file description, or, for pread, at an
 * offset of its own that leaves the description's alone. The lock is held from
 * reading the offset to storing the new one and, for a dynamic entry, until the
 * bytes of dyn_buf are copied to the client: the next read of a stream refills
 * it, and a seek to the start of a snapshot remakes it.
 */
static int sysfs_read(ioserv_context_t *ctp, io_read_t *msg, void *handle)
{
    struct sysfs_ocb *ocb = handle;
    const char *src = NULL;
    size_t nbytes = 0;
    bool at_offset = false; /* reads and moves the offset of ocb */
    bool copied = false;    /* the bytes are with the client already */
    off_t pos = 0;
    int status;

    if (!ocb)
        return EBADF;

    /* A directory has only its cursor: a pread fails, and neither reads from
     * the cursor nor moves it.
     */
    if (S_ISDIR(ocb->mode))
        return (msg->i.xtype & _IO_XTYPE_MASK) == _IO_XTYPE_NONE
                   ? sysfs_readdir(ctp, msg, handle)
                   : EISDIR;

    status = ioserv_read_at(ctp, msg, &at_offset, &pos);
    if (status != EOK)
        return status;
    status = sysfs_pos_lock(ocb);
    if (status != EOK)
        return status;
    if (at_offset)
        pos = ocb->pos;

    if (pos < (off_t) ocb->size)
        nbytes = min((size_t) msg->i.nbytes, ocb->size - (size_t) pos);

    if (nbytes && sysfs_entries[ocb->idx].stream_read) {
        uint64_t seq = ocb->start_seq + (uint64_t) pos;
        ssize_t got = sysfs_entries[ocb->idx].stream_read(ocb->dyn_buf, &seq,
                                                          ocb->end_seq, nbytes);

        /* The ring wrapped past this open's window: the caller must reopen. */
        if (got < 0)
            status = (int) -got;
        nbytes = got < 0 ? 0 : (size_t) got;
        src = ocb->dyn_buf;
    } else if (nbytes) {
        src = ocb->data + pos;
    }
    if (at_offset)
        proc_pgrp_loader_window(PGRP_WINDOW_FILE_POS, ctp->info.pid);

    /* Bytes of dyn_buf go to the client now, under the lock; within a combined
     * message, which has no client to write to yet, into this worker's own
     * buffer, as many as fit, for the reply.
     */
    if (status == EOK && nbytes && ocb->dyn_buf) {
        if (ctp->rcvid == 0) {
            nbytes = min(nbytes, ioserv_msg_room(ctp));
            memcpy(msg, src, nbytes);
            src = (const char *) msg;
        } else {
            int sent = ioserv_msgwrite(ctp, src, (int) nbytes, 0);

            /* A reply buffer shorter than the read asked for takes less. */
            if (sent == -1)
                status = errno;
            else
                nbytes = (size_t) sent;
            copied = sent != -1;
        }
    }
    if (status == EOK && at_offset)
        ocb->pos = pos + (off_t) nbytes;
    pthread_mutex_unlock(&ocb->pos_lock);
    if (status != EOK)
        return status;

    _IO_SET_READ_NBYTES(ctp, nbytes);
    if (nbytes == 0 || copied)
        return EOK;
    SETIOV(ctp->iov, (void *) src, nbytes);
    return IOSERV_NPARTS(1);
}

static int sysfs_stat(ioserv_context_t *ctp, io_stat_t *msg, void *handle)
{
    struct sysfs_ocb *ocb = handle;
    int status;

    if (!ocb)
        return EBADF;

    memset(&msg->o, 0, sizeof(msg->o));
    msg->o.st_mode = ocb->mode;
    status = sysfs_pos_lock(ocb); /* a seek may be remaking the snapshot */
    if (status != EOK)
        return status;
    msg->o.st_size = (off_t) ocb->size;
    pthread_mutex_unlock(&ocb->pos_lock);
    msg->o.st_nlink = 1;
    msg->o.st_dev = (ctp->info.srcnd << RTMUX_NODE_BITS) | sysfs_devno;
    msg->o.st_ino = (ino_t) (ocb->idx + 2);
    return IOSERV_PTR(ctp, &msg->o, sizeof(msg->o));
}

static int sysfs_lseek(ioserv_context_t *ctp, io_lseek_t *msg, void *handle)
{
    struct sysfs_ocb *ocb = handle;
    off_t newpos = 0;
    int err = EOK;
    int status;

    if (!ocb)
        return EBADF;

    /* The snapshot a seek to the start remakes may be on its way to a reader.
     */
    status = sysfs_pos_lock(ocb);
    if (status != EOK)
        return status;
    err = ioserv_seek_pos(msg, ocb->pos, (off_t) ocb->size, &newpos);
    if (err != EOK) {
        pthread_mutex_unlock(&ocb->pos_lock);
        return err;
    }

    /* A seek to the start of a synthesized file takes a fresh snapshot, so one
     * open descriptor can be resampled without opening a new connection.
     */
    if (msg->i.whence == SEEK_SET && newpos == 0 && ocb->dyn_buf &&
        ocb->idx >= 0) {
        if (sysfs_entries[ocb->idx].stream_read)
            stream_resample(ocb);
        else
            ocb->size = sysfs_entries[ocb->idx].synth(
                ocb->dyn_buf, sysfs_entries[ocb->idx].dyn_bufsz);
    }

    ocb->pos = newpos;
    pthread_mutex_unlock(&ocb->pos_lock);
    return ioserv_seek_reply(ctp, msg, newpos);
}

static int sysfs_close_ocb(ioserv_context_t *ctp, void *reserved, void *handle)
{
    (void) ctp;
    (void) reserved;
    if (handle)
        sysfs_ocb_release(handle);
    return EOK;
}

static int sysfs_devctl(ioserv_context_t *ctp, io_devctl_t *msg, void *handle)
{
    (void) handle;

    if (msg->i.devctl_cmd == DEVCTL_SET_FLAGS)
        return EOK;

    if (msg->i.devctl_cmd == DEVCTL_GET_MOUNT_FLAGS) {
        int flags = _MOUNT_READONLY | _MOUNT_NOEXEC;
        return ioserv_devctl_reply(ctp, msg, &flags, sizeof flags);
    }
    return ENOSYS;
}

static const ioserv_ops_t sysfs_io_funcs = {
    .nfuncs = IOSERV_IO_NFUNCS,
    .read = sysfs_read,
    .close_ocb = sysfs_close_ocb,
    .stat = sysfs_stat,
    .devctl = sysfs_devctl,
    .fdinfo = sysfs_fdinfo,
    .lseek = sysfs_lseek,
};

static const ioserv_connect_ops_t sysfs_connect_funcs = {
    .nfuncs = IOSERV_CONNECT_NFUNCS,
    .open = sysfs_open,
};

int sysfs_init(void)
{
    ioserv_attr_t rattr;
    const char *cmd;
    int n;

    sysfs_ocb_init();

    /* Pull cmdline out of syspage and tack on a trailing newline so "cat
     * /sys/cmdline" looks right at the shell. The kernel populates it in
     * set_syspage_cmdline() during startup.
     */
    cmd = SYSPAGE_ENTRY(cmdline)->data;
    n = snprintf(sysfs_cmdline, sizeof(sysfs_cmdline), "%s\n", cmd);
    if (n < 0 || n >= (int) sizeof(sysfs_cmdline))
        n = 0;
    sysfs_cmdline_ptr = sysfs_cmdline;
    sysfs_cmdline_len = (size_t) n;

    /* Materialise the version string. */
    n = snprintf(sysfs_version, sizeof(sysfs_version), "%s %s\n",
                 RTMUX_VERSION_STRING, RTMUX_BUILD_DATE);
    if (n < 0 || n >= (int) sizeof(sysfs_version))
        n = 0;
    sysfs_version_ptr = sysfs_version;
    sysfs_version_len = (size_t) n;

    /* The kernel's own release and build id, as it published them. */
    {
        const struct build_info_entry *bi = syspage_build_info();

        n = snprintf(sysfs_kernelversion, sizeof(sysfs_kernelversion),
                     "%.63s %.15s\n", bi ? bi->release : "unknown",
                     bi ? bi->build_id : "unknown");
        if (n < 0 || n >= (int) sizeof(sysfs_kernelversion))
            n = 0;
        sysfs_kernelversion_ptr = sysfs_kernelversion;
        sysfs_kernelversion_len = (size_t) n;
    }

    /* And the FDT /compatible string from the syspage. */
    {
        const char *board = SYSPAGE_ENTRY(board)->data;
        n = snprintf(sysfs_board, sizeof(sysfs_board), "%s\n",
                     (board && *board) ? board : "unknown");
        if (n < 0 || n >= (int) sizeof(sysfs_board))
            n = 0;
        sysfs_board_ptr = sysfs_board;
        sysfs_board_len = (size_t) n;
    }

    memset(&rattr, 0, sizeof(rattr));
    if (ioserv_attach(dpp, &rattr, "/sys", 0, IOSERV_FLAG_DIR,
                      &sysfs_connect_funcs, &sysfs_io_funcs, 0) == -1) {
        root_log("sysfs: ioserv_attach failed\n");
        return -1;
    }

    hwres_proc_devno("sys", &sysfs_devno, -1, 0);
    return 0;
}
