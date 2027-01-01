/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Physical memory allocator. Roottask reaches it through the kext_pa_* bodies
 * at the end of this file.
 */

#define EXTERN

#include <alloca.h>
#include <core/globals.h>
#include "as.h"
#include "pa-priv.h"
#include "mm-xboundary.h"
#include "log.h"
#include "user-slice.h"
#include <private/pa-pq-op.h>
#include <private/priv-args.h>

#define root_dbg(fmt, ...) LOGF_D(fmt, ##__VA_ARGS__)

#define TAIL_CALC(_runsize) (-((_runsize) - 1))
#define SET_TAIL(_qp, _runsize) \
    if ((_qp)->run > 1)         \
    ((_qp)[(_qp)->run - 1].run = (_runsize))
#define NON_HEAD_QUANTUM (0)
#define IS_BACKQ(run) (run < NON_HEAD_QUANTUM)
#define IS_HEADQ(run) (run > NON_HEAD_QUANTUM)

/* Bits preserved when a quantum is freed */
#define PAQ_FLAG_PRESERVE_BITS (PAQ_FLAG_INIT_REQUIRED | PAQ_FLAG_COLOUR_MASK)

struct sysram_entry {
    paddr_t start;
    paddr_t end;
};

struct sysram_list {
    unsigned count;
    struct sysram_entry list[1]; /* variable size */
};

struct block_head **blk_head;
static unsigned blk_count; /* entries of blk_head[] before its NULL */
/* Every quantum pa_init laid out: each block's, and the zero-size one. */
static struct pa_quantum *quanta_base;
static size_t quanta_count;
static paddr_t sysram_end;
paddr_t mem_free_size;
memsize_t mem_reserved_size;
static memsize_t mem_reserved_configured;
paddr_t last_paddr;
struct pa_restrict *restrict_proc;
struct pa_restrict *restrict_user;
struct vaddr_range system_heap_vaddr;

void pa_free(struct pa_quantum *paq, size_t num, paddr_t resv_size);

static memclass_attr_t sysram_attr = {
    .size = 0, /* set by pa_init() */
    .limits = {.alloc = {.size = {.min = __PAGESIZE,
                                  .max = memsize_t_INFINITY}}},
};

static const struct kdump_private kdump_private = {
    &blk_head,
    NULL,
    offsetof(address_t, cpu.ptroot_paddr),
    sizeof(paddr_t),
};

#define verify_blk(a1)
#define verify_all()

/* One-shot allocation for pa_init, before the allocator exists: the base of the
 * largest sysram region below CPU_SYSTEM_PADDR_END.
 */
static void *early_alloc(struct sysram_list *sl, size_t size)
{
    unsigned max = 0;
    paddr_t max_size = 0;
    paddr_t curr;
    paddr_t end;
    unsigned i;

    size = ROUNDUP(size, sizeof(uint64_t));

#if CPU_SYSTEM_PADDR_START != 0
#error code does not support CPU_SYSTEM_PADDR_START != 0
#endif

    for (i = 0; i < sl->count; ++i) {
        if (sl->list[i].start < CPU_SYSTEM_PADDR_END) {
            end = sl->list[i].end;
            if (end > CPU_SYSTEM_PADDR_END)
                end = CPU_SYSTEM_PADDR_END;
            curr = end - sl->list[i].start;
            if (curr > max_size) {
                max_size = curr;
                max = i;
            }
        }
    }
    if (size > max_size) {
        crash();
    }

    /* The direct map is live by pa_init. */
    (void) size;
    return (void *) (sl->list[max].start + KERNEL_VIRT_BASE);
}

#define TOP_PADDR (~(paddr_t) 0)

/* walk_asinfo callback: last_paddr from the first AS_NULL_OFF entry. */
static int find_last_paddr(struct asinfo_entry *as, char *name, void *data)
{
    paddr64_t end;

    if (as->owner == AS_NULL_OFF) {
        end = as->end;
        if (end > TOP_PADDR)
            end = TOP_PADDR;
        last_paddr = end;
        return 0;
    }
    return 1;
}

/* walk_asinfo callback: insert each quantum-rounded sysram range into d in
 * descending start order.
 */
static int make_sysram_list(struct asinfo_entry *as, char *name, void *d)
{
    struct sysram_list *data = d;
    unsigned i;
    struct sysram_entry se;
    paddr64_t start_addr;
    paddr64_t end_addr;

    start_addr = as->start;
    if (start_addr <= last_paddr) {
        end_addr = as->end;
        if (end_addr > last_paddr)
            end_addr = last_paddr;

        se.start = ROUNDUP(start_addr, QUANTUM_SIZE);
        se.end = ROUNDDOWN(end_addr + 1, QUANTUM_SIZE) - 1;

        if (se.start < se.end) {
            i = data->count;
            for (;;) {
                if (i == 0)
                    break;
                if (data->list[i - 1].start > se.start)
                    break;
                data->list[i] = data->list[i - 1];
                --i;
            }
            data->list[i] = se;
            data->count++;
            if ((se.start < (CPU_SYSTEM_PADDR_END + 1)) &&
                (se.end > CPU_SYSTEM_PADDR_END)) {
                /* Split a block straddling CPU_SYSTEM_PADDR_END, so a user
                 * allocation need not run a long free list of system memory.
                 * The list has room: it holds one entry per asinfo, and not
                 * every asinfo is sysram.
                 */
                data->list[i].end = CPU_SYSTEM_PADDR_END;
                se.start = CPU_SYSTEM_PADDR_END + 1;
                ++i;
                memmove(&data->list[i + 1], &data->list[i],
                        (data->count - i) * sizeof(se));
                data->list[i] = se;
                data->count++;
            }
            if (se.end > sysram_end)
                sysram_end = se.end;
        }
    }

    return 1;
}

static struct pa_quantum *dequeue_run(struct block_head *bh,
                                      struct pa_quantum *rtf)
{
    rtf->u.flink.prev->u.flink.next = rtf->u.flink.next;
    rtf->u.flink.next->u.flink.prev = rtf->u.flink.prev;

    return rtf;
}

/* Small runs go to their fixed-size queue; larger runs to the head of the
 * default queue when at least the cached max_free_run (largest first serves
 * large requests), else to its tail.
 */
static void enqueue_run(struct block_head *bh, struct pa_quantum *rtq)
{
    int32_t run = rtq->run;

    if (run < PA_FREE_QUEUES) {
        rtq->u.flink.next = bh->free[run].next;
        rtq->u.flink.prev = FREE_LIST_END(bh, run);
        bh->free[run].next->u.flink.prev = rtq;
        bh->free[run].next = rtq;
    } else {
        if (run >= bh->max_free_run) {
            rtq->u.flink.next = bh->free[PA_DEFAULT_QUEUE].next;
            rtq->u.flink.prev = FREE_LIST_END(bh, PA_DEFAULT_QUEUE);
            bh->free[PA_DEFAULT_QUEUE].next->u.flink.prev = rtq;
            bh->free[PA_DEFAULT_QUEUE].next = rtq;

            bh->max_free_run = (size_t) run;
        } else {
            rtq->u.flink.next = FREE_LIST_END(bh, PA_DEFAULT_QUEUE);
            rtq->u.flink.prev = bh->free[PA_DEFAULT_QUEUE].prev;
            bh->free[PA_DEFAULT_QUEUE].prev->u.flink.next = rtq;
            bh->free[PA_DEFAULT_QUEUE].prev = rtq;
        }
    }
    return;
}

/* Set up block blk_idx as one free run; returns its number of quanta. */
static size_t init_block(struct block_head **bhp,
                         unsigned blk_idx,
                         struct sysram_entry *se,
                         struct pa_quantum *quanta)
{
    size_t num;
    struct pa_quantum *pq;
    unsigned i;
    paddr_t block_size;
    struct block_head *bh = bhp[blk_idx];

    bh->start.paddr = se->start;
    bh->end.paddr = se->end;
    block_size = (bh->end.paddr - bh->start.paddr) + 1;
    mem_free_size += block_size;
    sysram_attr.size += block_size;

    bh->generation = 0;
    num = block_size >> QUANTUM_BITS;
    bh->num_to_clean = num;
    bh->num_quanta = num;
    bh->quanta = quanta;
    pq = quanta;
    for (i = 0; i < num; ++i, ++pq) {
        if (((i % 1024) == 0) && (bhp == blk_head)) {
        }
        pq->flags = PAQ_COLOUR_NONE;
        pq->blk = (uint16_t) blk_idx;
        pq->u.flink.next = NULL;
        pq->u.flink.prev = NULL;
        pq->run = NON_HEAD_QUANTUM;
    }

    quanta->run = (int32_t) num;

    /* The tail holds a negative displacement back to the run head. */
    SET_TAIL(quanta, TAIL_CALC(quanta->run));

    for (i = 0; i < PA_FREE_QUEUES; i++) {
        bh->free[i].next = FREE_LIST_END(bh, i);
        bh->free[i].prev = FREE_LIST_END(bh, i);
    }

    enqueue_run(bh, quanta);
    bh->max_free_run = num;

    return num;
}

/* Initialize the allocator from the system page; its own structures come from
 * one early allocation, then marked in use.
 */
void pa_init(unsigned colors)
{
    struct sysram_list *sl;
    unsigned num_asinfos;
    unsigned i;
    size_t num_quanta;
    struct pa_quantum *quanta;
    struct pa_restrict *res;
    void *early;
    void *early_start;
    size_t early_size;
    paddr_t early_paddr;
    struct block_head *blk;

#define ADVANCE_EARLY(size) (early = (uint8_t *) early + (size))

    if (colors >= PAQ_FLAG_COLOUR_MASK) {
        kprintf("%d exceeds supported color limit\n", colors);
        crash();
    }

    walk_asinfo("memory", find_last_paddr, NULL);
    root_dbg("pa_init: last_paddr=%lx\n", (unsigned long) last_paddr);

    num_asinfos = _syspage_ptr->asinfo.entry_size / sizeof(struct asinfo_entry);
    sl = _alloca(sizeof(*sl) + sizeof(sl->list[0]) * num_asinfos);
    sl->count = 0;
    walk_asinfo("sysram", make_sysram_list, sl);

    root_dbg("pa_init: %u sysram blocks\n", sl->count);

    /* One extra quantum for zero-sized allocations */
    num_quanta = 1;
    for (i = 0; i < sl->count; ++i) {
        num_quanta +=
            ((sl->list[i].end - sl->list[i].start) + 1) >> QUANTUM_BITS;
    }

    /* quanta, block head array, block heads, restrict_proc + restrict_user */
    early_size = num_quanta * sizeof(*quanta);
    early_size += (sl->count + 1) * sizeof(*blk_head);
    early_size += sl->count * sizeof(**blk_head);
    early_size += sizeof(*res) * ((2 - CPU_SYSTEM_PADDR_MUST) + 1);

    early = early_start = early_alloc(sl, early_size);

    res = early;
    ADVANCE_EARLY(sizeof(*res) * (2 - CPU_SYSTEM_PADDR_MUST));
    restrict_proc = res;
    res->start = CPU_SYSTEM_PADDR_START;
    res->end = CPU_SYSTEM_PADDR_END;
    res->checker = 0;
#if !CPU_SYSTEM_PADDR_MUST
    res->next = &res[1];
    ++res;
    res->start = 0;
    res->end = ~(paddr_t) 0;
    res->checker = 0;
#endif
    res->next = NULL;

#if CPU_SYSTEM_PADDR_START != 0
#error code does not support CPU_SYSTEM_PADDR_START != 0
#endif
    res = early;
    ADVANCE_EARLY(sizeof(*res));
    restrict_user = res;

    res->start = 0;
    res->end = last_paddr;
    res->checker = 0;
    res->next = NULL;

    quanta = early;
    ADVANCE_EARLY(num_quanta * sizeof(*quanta));
    quanta_base = quanta;
    quanta_count = num_quanta;

    blk = early;
    ADVANCE_EARLY(sl->count * sizeof(**blk_head));
    blk_head = early;
    i = 0;
    do {
        blk_head[i] = blk++;
    } while (++i < sl->count);
    blk_head[i] = NULL;
    blk_count = i;
    CRASHCHECK(((uint8_t *) &blk_head[i] - (uint8_t *) early_start) >
               early_size);

    for (i = 0; i < sl->count; ++i) {
        quanta += init_block(blk_head, i, &sl->list[i], quanta);
        if (i == 0) { /* the zero-size quantum, after the first block */
            quanta->flags = PAQ_COLOUR_NONE;
            quanta->blk = 0;
            quanta->u.flink.next = NULL;
            quanta->u.flink.prev = NULL;
            quanta->run = 0;
            ++quanta;
        }
    }
    CRASHCHECK((void *) quanta > (void *) blk_head[0]);

    /* The early area lies in a block: mark it allocated. */
    (void) cpu_as_vaddrinfo(NULL, (uintptr_t) early_start, &early_paddr, NULL);
    quanta = pa_paddr_to_quantum(early_paddr);
    CRASHCHECK(!quanta);
    (void) pa_alloc_given(quanta, LEN_TO_NQUANTUM(early_size), NULL);
    quanta->flags |= PAQ_FLAG_SYSTEM;
    system_heap_vaddr.lo = (uintptr_t) early_start;
    system_heap_vaddr.hi = (uintptr_t) early_start + early_size - 1;

    verify_all();
}

/* No background scrubber: allocations report PAA_STATUS_NOT_ZEROED and callers
 * clear pages before exposing them.
 */
void pa_start_background(void)
{
    (void) kdump_private;
}

/* Run arithmetic uses paddr_t offsets: a run can exceed 2 GiB. */
paddr_t pa_quantum_to_paddr(struct pa_quantum *pq)
{
    struct block_head *bh;

    if (pq->blk == PAQ_BLK_FAKE) {
        return ((struct pa_quantum_fake *) pq)->paddr;
    }

    bh = blk_head[pq->blk];
    return PQ_TO_PADDR(bh, pq);
}

/* The quantum holding paddr, or NULL; the search resumes at the last hit. */
struct pa_quantum *pa_paddr_to_quantum(paddr_t paddr)
{
    struct block_head *bh;
    struct block_head **bhp;
    struct block_head **rover;
    struct block_head **start;
    static unsigned last_blk;

    bhp = blk_head;
    start = rover = bhp + last_blk;
    do {
        bh = *rover;
        if ((paddr >= bh->start.paddr) && (paddr <= bh->end.paddr)) {
            last_blk = (unsigned) (rover - bhp);
            return &bh->quanta[((paddr_t) (paddr - bh->start.paddr)) >>
                               QUANTUM_BITS];
        }
        if (!*++rover)
            rover = bhp;
    } while (rover != start);

    return NULL;
}

static struct pa_quantum *pa_getrunhead(struct pa_quantum *pq)
{
    struct pa_quantum *curr = pq;

    if (IS_BACKQ(curr->run))
        return curr + curr->run;
    if (IS_HEADQ(curr->run))
        return curr;

    for (curr--; curr->run == NON_HEAD_QUANTUM; curr--) {
    }
    return curr;
}

/* Make the len bytes at start (anywhere in free run head) an in-use run,
 * re-enqueueing the remainders on either side.
 *
 * Returns PAA_STATUS_* bits.
 */
static unsigned pa_carve(struct block_head *bhp,
                         struct pa_quantum *head,
                         struct pa_quantum *start,
                         size_t len,
                         unsigned *color)
{
    struct pa_quantum *lhs;
    struct pa_quantum *rhs;
    int32_t total_runlen;
    int32_t nrun;
    unsigned status = 0;

    verify_all();

    CRASHCHECK(!start);

    len = ROUNDUP(len, QUANTUM_SIZE);
    nrun = (int32_t) (len >> QUANTUM_BITS);

    /* only a run head carries valid flags */
    CRASHCHECK(head->flags & PAQ_FLAG_INUSE);

    total_runlen = head->run;

    /* Three shapes: cut the top, the end, or the middle of the run. */
    (void) dequeue_run(bhp, head);

    if (IS_HEADQ(start->run)) {
        start->run = nrun;
        SET_TAIL(start, TAIL_CALC(start->run));

        if (total_runlen == nrun) {
        } else {
            rhs = start + nrun;

            rhs->run = total_runlen - nrun;
            /* rhs was interior, so its stale INUSE bit must go */
            rhs->flags &= (uint16_t) ~PAQ_FLAG_INUSE;
            SET_TAIL(rhs, TAIL_CALC(rhs->run));

            enqueue_run(bhp, rhs);
        }

    } else if (&head[head->run] == &start[nrun]) {
        head->run -= nrun;
        start->run = nrun;
        SET_TAIL(start, TAIL_CALC(start->run));
        SET_TAIL(head, TAIL_CALC(head->run));

        enqueue_run(bhp, head);
    } else {
        lhs = head;
        rhs = start + nrun;
        lhs->run = (int32_t) (start - lhs);
        SET_TAIL(lhs, TAIL_CALC(lhs->run));

        start->run = nrun;
        SET_TAIL(start, TAIL_CALC(start->run));

        rhs->run = total_runlen - (lhs->run + nrun);
        SET_TAIL(rhs, TAIL_CALC(rhs->run));

        enqueue_run(bhp, rhs);
        enqueue_run(bhp, lhs);
    }

    atomic_add(&bhp->generation, 1);

    start->u.flink.next = NULL;
    start->u.flink.prev = NULL;
    start->flags |= PAQ_FLAG_INUSE;

    verify_blk(blk_head[start->blk]);

    /* Interior quanta keep no zero state, so assume dirty and miscoloured. */
    status |= PAA_STATUS_NOT_ZEROED | PAA_STATUS_COLOUR_MISMATCH;

    return status;
}

/* Largest power of two no greater than size. */
static paddr_t pa_largest_pow2(paddr_t size)
{
    paddr_t max;

    for (max = ((size >> 32) & 0xffffffffU)
                   ? ((paddr_t) 0x1 << (_PADDR_BITS - 1))
                   : ((paddr_t) 0x1 << 32);
         !(max & size); max >>= 1) {
    }
    return max;
}

/* Allocated memory is within the restriction list and meets the contiguity,
 * alignment and size asked for. Colour and zeroing are correctable, so they are
 * only reported (PAA_STATUS_COLOUR_MISMATCH, PAA_STATUS_NOT_ZEROED) for the
 * caller to deal with.
 */

/* Whether p is a restriction entry of the kernel's own (restrict_proc's or
 * restrict_user's), which roottask has from pa_init and may hand back.
 */
static bool pa_restrict_is_kernel(const struct pa_restrict *p)
{
    const struct pa_restrict *k;

    if (p == restrict_user)
        return true;
    for (k = restrict_proc; k; k = k->next)
        if (p == k)
            return true;
    return false;
}

/* Copy the restriction entry p into *dst: one of the kernel's own, or read
 * through a user slice. EOK or EFAULT.
 */
static int pa_restrict_get(thread_t *act,
                           const struct pa_restrict *p,
                           struct pa_restrict *dst)
{
    if (pa_restrict_is_kernel(p)) {
        *dst = *p;
        return EOK;
    }
    return user_slice_get(act, dst, p, sizeof(*dst)) == EOK ? EOK : EFAULT;
}

/* Copy the caller's restriction list p into res[PA_RESTRICT_MAX], linked in
 * order, so that the allocator walks only kernel memory and reads each entry
 * once.
 *
 * Returns EOK, EINVAL (p is NULL, or the list is longer than PA_RESTRICT_MAX,
 * which a cycle is) or EFAULT (an entry the caller cannot read).
 */
static int pa_restrict_copyin(thread_t *act,
                              const struct pa_restrict *p,
                              struct pa_restrict *res)
{
    size_t i;

    if (!p)
        return EINVAL;
    for (i = 0; p && i < PA_RESTRICT_MAX; i++) {
        if (pa_restrict_get(act, p, &res[i]) != EOK)
            return EFAULT;
        p = res[i].next;
        res[i].next = p ? &res[i + 1] : NULL;
    }
    return p ? EINVAL : EOK;
}

/* pa_alloc for roottask, then OR quantum_flags_or into the new run's flags. The
 * argument block is the caller's memory, so each input is read once and the run
 * is flagged through the kernel's own pointer to it.
 */
void kext_pa_alloc_full(void *d)
{
    struct kcall_args_pa_alloc *kap = d;
    thread_t *act = get_active_thread(get_cpunum());
    struct pa_restrict res[PA_RESTRICT_MAX];
    paddr_t size = kap->size;
    unsigned qflags = kap->quantum_flags_or;
    struct pa_quantum *pq;
    unsigned status = 0;
    int r = EOK;

    /* A size of 0 takes the zero-size quantum and reads no restriction. */
    if (size != 0)
        r = pa_restrict_copyin(act, kap->restriction, res);
    if (r != EOK) {
        kap->alloc = NULL;
        kap->status = 0;
        SETKSTATUS(act, r);
        return;
    }
    pq = pa_alloc(size, kap->align, kap->color, kap->flags, &status,
                  size != 0 ? res : NULL, kap->resv_size);
    if (pq && qflags != 0)
        pq->flags |= (uint16_t) qflags;
    kap->alloc = pq;
    kap->status = status;
    kap->state |= PAS_DONE;
    SETKSTATUS(act, EOK);
}

static void pa_alloc_body(void *d)
{
    struct kcall_args_pa_alloc *kap = d;
    paddr_t size = kap->size;
    const paddr_t resv_size = kap->resv_size;
    paddr_t curr_resv_size = resv_size;
    paddr_t align = kap->align;
    unsigned color = kap->color;
    unsigned flags = kap->flags;
    struct pa_restrict *curr_res;
    struct pa_quantum *qp, *rq_start, *rq_end;
    struct pa_quantum *prev_qp;
    struct pa_quantum *mod_rq_start, *mod_rq_end;
    struct pa_quantum *qblk_start, *qblk_end;
    struct pa_quantum *found_run, **tail;
    struct block_head *bhp;
    struct block_head **rover;
    paddr_t curr_size, rp_start, rp_end;
    paddr_t size_left;
    int valid_restrict;
    size_t current_q;
    struct pa_quantum *free_list_end;
    size_t max_blk_free_run;

    verify_all();

    /* pa_slock is held across the whole body: search, carve and the
     * mem_free_size update must be atomic against a concurrent allocation
     * (which could carve the same run) or pa_free (which would corrupt the free
     * chains). The single exit is the "done:" tail.
     */
    kext_assert_kcall();
    kspinlock_lock(&pa_slock);

    tail = &kap->alloc;
    while (*tail) {
        tail = &(*tail)->u.flink.next;
    }

    if (mem_reserved_size < resv_size)
        goto fail; /* must be first */
    if (mem_free_size < (size - resv_size))
        goto fail;

    CRASHCHECK(flags & MAP_RESERVMASK);

    size_left = size;

    for (curr_res = kap->restriction; curr_res; curr_res = curr_res->next) {
        rq_start = pa_paddr_to_quantum(curr_res->start);
        rq_end = pa_paddr_to_quantum(curr_res->end);

        /* Non-contiguous requests go in power-of-two chunks, to keep large-page
         * alignment where possible.
         */
        for (curr_size = (flags & PAA_FLAG_CONTIG) ? size_left
                                                   : pa_largest_pow2(size_left);
             curr_size >= QUANTUM_SIZE; curr_size >>= 1) {
            size_t nquants = LEN_TO_NQUANTUM(curr_size);

            if (curr_size > size_left)
                continue;

            valid_restrict = 0;
            rover = blk_head;
            for (;;) {
                bhp = *rover++;
                if (!bhp)
                    break;

                /* Compare paddrs: quanta are ordered only within a block. */
                if ((curr_res->start > bhp->end.paddr) ||
                    (curr_res->end < bhp->start.paddr)) {
                    continue;
                }

                valid_restrict = 1;

                if (bhp->max_free_run < nquants) {
                    continue;
                }

                found_run = NULL;
                qblk_start = bhp->quanta;
                qblk_end = &bhp->quanta[bhp->num_quanta - 1];
                mod_rq_start = rq_start;
                mod_rq_end = rq_end;

                /* Clamp the restriction to this block. */
                if ((!mod_rq_end) || (mod_rq_end > qblk_end) ||
                    (mod_rq_end->blk != qblk_end->blk)) {
                    mod_rq_end = qblk_end;
                }

                if ((!mod_rq_start) || (mod_rq_start < qblk_start) ||
                    (mod_rq_start->blk != qblk_start->blk)) {
                    mod_rq_start = qblk_start;
                }

                if (!((mod_rq_start >= qblk_start) &&
                      (mod_rq_end <= qblk_end))) {
                    continue;
                }

                /* Single-size queues from nquants up, then the default. */
                if (nquants < PA_FREE_QUEUES) {
                    current_q = nquants;
                    while (FREE_LIST_EMPTY(bhp, current_q)) {
                        current_q++;
                        if (current_q >= PA_FREE_QUEUES) {
                            current_q = PA_DEFAULT_QUEUE;
                            break;
                        }
                    }
                } else {
                    current_q = PA_DEFAULT_QUEUE;
                }
                qp = bhp->free[current_q].next;
                free_list_end = FREE_LIST_END(bhp, current_q);

                /* Not every single-size queue is examined, so the true maximum
                 * is never taken below the largest of them.
                 */
                max_blk_free_run = PA_FREE_QUEUES - 1;

                rp_start = pa_quantum_to_paddr(mod_rq_start);
                rp_end = pa_quantum_to_paddr(mod_rq_end);

                for (;;) {
                    paddr_t s, e, c; /* start, end, cut at */
                    paddr_t coloured_c, nox64k_c;
                    struct pa_quantum *qp_end;

                    if (qp == free_list_end) {
                        if (current_q != PA_DEFAULT_QUEUE) {
                            current_q++;
                            if (current_q >= PA_FREE_QUEUES) {
                                current_q = PA_DEFAULT_QUEUE;
                            }

                            qp = bhp->free[current_q].next;
                            free_list_end = FREE_LIST_END(bhp, current_q);
                            continue;
                        }

                        /* Every run seen: a carve never lowers the cached
                         * max_free_run, so set the true value now.
                         */
                        bhp->max_free_run = max_blk_free_run;
                        break;
                    }

                    CRASHCHECK(qp->run > (int32_t) bhp->max_free_run);
                    if ((size_t) qp->run > max_blk_free_run) {
                        max_blk_free_run = (size_t) qp->run;
                    }

                    prev_qp = qp->u.flink.prev;
                    CRASHCHECK(qp->flags & PAQ_FLAG_INUSE);

                    qp_end = qp + qp->run - 1;

                    if ((qp->run < LEN_TO_NQUANTUM(curr_size)) ||
                        ((qp_end < mod_rq_start) || (qp > mod_rq_end))) {
                        qp = qp->u.flink.next;
                        continue;
                    }

                    s = pa_quantum_to_paddr(qp);

                    /* Cut from the end of the run or of the restriction. */
                    e = (qp_end >= mod_rq_end) ? rp_end
                                               : pa_quantum_to_paddr(qp_end);

                    /* e is the paddr of the last quantum qp[run - 1], since a
                     * pointer past the run may not be valid; the cut below adds
                     * QUANTUM_SIZE - 1 back to reach the run's true end.
                     */

                    coloured_c = nox64k_c = 0;

                    c = ROUNDDOWN(((e + (QUANTUM_SIZE - 1)) - (curr_size - 1)),
                                  align);

                    coloured_c =
                        COLOUR_ADJUST_PA(c, (color << ADDR_OFFSET_BITS));
                    if (coloured_c > c) {
                        qp = qp->u.flink.next;
                        continue;
                    }
                    c = coloured_c;

                    /* NOX64K: back up by what crosses a 64K boundary */
                    if ((flags & PAA_FLAG_NOX64K) &&
                        ((c + curr_size) > PADDR_NEXT64K(c))) {
                        nox64k_c =
                            c -
                            ROUNDUP((c + curr_size - PADDR_NEXT64K(c)), align);

                        /* more than 64K must start 64K aligned */
                        if ((curr_size > ALIGN_64K) &&
                            (nox64k_c & (ALIGN_64K - 1))) {
                            nox64k_c = PADDR_PREV64K(nox64k_c);
                        }

                        if ((nox64k_c > c) || (nox64k_c < s) ||
                            (nox64k_c < rp_start)) {
                            qp = qp->u.flink.next;
                            continue;
                        }
                        c = nox64k_c;
                    }

                    /* The adjustments can move c below the run or, by wrapping,
                     * above it.
                     */
                    if ((c < s) || (c < rp_start) ||
                        ((c + curr_size - QUANTUM_SIZE) > rp_end)) {
                        qp = qp->u.flink.next;
                        continue;
                    }

                    found_run = qp + (LEN_TO_NQUANTUM(c - s));

                    CRASHCHECK((found_run < qp) ||
                               ((found_run + LEN_TO_NQUANTUM(curr_size)) >
                                qp + qp->run));

                    kap->status |=
                        pa_carve(bhp, qp, found_run, curr_size, &color);
                    (void) color;
                    if (curr_size <= curr_resv_size) {
                        mem_reserved_size -= curr_size;
                        curr_resv_size -= curr_size;
                    } else {
                        mem_reserved_size -= curr_resv_size;
                        mem_free_size -= (curr_size - curr_resv_size);
                        curr_resv_size = 0;
                    }
                    size_left -= curr_size;

                    kap->size = size_left;
                    kap->resv_size = curr_resv_size;
                    CRASHCHECK(!(found_run->flags & PAQ_FLAG_INUSE));

                    /* The carve relinked qp; resume from its predecessor. */
                    qp = prev_qp->u.flink.next;

                    found_run->u.flink.next = NULL;
                    found_run->u.flink.prev = NULL;
                    *tail = found_run;
                    tail = &found_run->u.flink.next;

                    if (size_left == 0)
                        goto done;

                    kap->retries = 0; /* forward progress */

                    if (size_left < curr_size)
                        break;
                } /* for each free run */

                if ((found_run) && (size_left < curr_size)) {
                    break;
                }

            } /* for each blkhead */

            if (!valid_restrict || (flags & PAA_FLAG_CONTIG)) {
                break; /* no block fits: no smaller size will either */
            }

        } /* for each size */

    } /* for each restriction */

    CRASHCHECK(size_left == 0);

fail:
    kap->state |= PAS_EFREE; /* trigger a pa_free outside */

done:
    found_run = kap->alloc;
    if (found_run) {
        if (!found_run->u.flink.next) {
            kap->status |= PAA_STATUS_ISCONTIG;
        }
    }

    kap->status |= (PAA_STATUS_NOT_ZEROED | PAA_STATUS_COLOUR_MISMATCH);

    verify_all();
    kap->state |= PAS_DONE;
    kspinlock_unlock(&pa_slock);
}

/* Allocate size bytes (align 0 means __PAGESIZE); NULL on failure, partial
 * results freed.
 */
struct pa_quantum *pa_alloc(paddr_t size,
                            paddr_t align,
                            unsigned color,
                            unsigned flags,
                            unsigned *status_p,
                            struct pa_restrict *restriction,
                            paddr_t resv_size)
{
    struct kcall_args_pa_alloc data;

    if (size == 0) {
        if (status_p)
            *status_p = PAA_STATUS_ISCONTIG;
        return &blk_head[0]->quanta[blk_head[0]->num_quanta];
    }

    for (;;) {
        if (restriction->start < sysram_end)
            break;
        restriction = restriction->next;
        if (!restriction)
            return NULL;
    }

    /* ROUNDUP must not wrap to a tiny run. */
    if (size > (~(paddr_t) 0) - (QUANTUM_SIZE - 1))
        return NULL;
    size = ROUNDUP(size, QUANTUM_SIZE);
    if (size == QUANTUM_SIZE)
        flags |= PAA_FLAG_CONTIG;

    if ((flags & PAA_FLAG_CONTIG) && (align != 0))
        align = ROUNDUP(align, QUANTUM_SIZE);
    if (align == 0)
        align = __PAGESIZE;

    data.size = size;
    data.resv_size = resv_size;
    data.align = align;
    data.color = color;
    data.flags = flags;
    data.restriction = restriction;
    data.status = 0;
    data.alloc = NULL;
    data.retries = 0;
    data.state = 0;

    pa_alloc_body(&data);

    if (status_p)
        *status_p = data.status;
    if (data.state & PAS_EFREE) {
        pa_free_list(data.alloc, resv_size);
        return NULL;
    }
    return data.alloc;
}

/* Allocate the given quanta, which must lie in one free run. */
int pa_alloc_given(struct pa_quantum *pq, size_t num, unsigned *status_p)
{
    unsigned tmp_status;
    struct pa_quantum *start;
    struct pa_quantum *next;
    struct pa_quantum *pq_end;

    start = pq;
    while (start->run == 0) {
        --start;
    }
    if (start->run < 0)
        start += start->run;
    if (start->flags & PAQ_FLAG_INUSE)
        return ENXIO;
    next = start + start->run;
    pq_end = pq + num;
    if (pq_end > next)
        return ENXIO;

    /* pa_slock makes the carve and counter update atomic against a concurrent
     * allocate or free.
     */
    kspinlock_lock(&pa_slock);
    tmp_status =
        pa_carve(blk_head[start->blk], start, pq, num << QUANTUM_BITS, NULL);
    mem_free_size -= NQUANTUM_TO_LEN(num);
    pq->u.inuse.next = NULL;
    kspinlock_unlock(&pa_slock);
    if (status_p)
        *status_p = tmp_status;
    return EOK;
}

void pa_free(struct pa_quantum *paq, size_t num, paddr_t resv_size)
{
    struct pa_quantum *prev = NULL;
    struct pa_quantum *curr;
    struct pa_quantum *next;
    struct pa_quantum *run_start;
    struct pa_quantum *paq_end;
    struct block_head *bh;
    int coalesed = 0;
    unsigned i;

    if (num == 0) {
        return;
    }

#ifndef NDEBUG
    if (!paq)
        crash();
    if (paq->blk == PAQ_BLK_FAKE)
        crash();
    run_start = pa_getrunhead(paq);
    if (!(run_start->flags & PAQ_FLAG_INUSE)) {
        kprintf(
            "paq %p paq_head %p, paq->run %d, runhead r/f/bl = %d/%08x/%d\n",
            paq, run_start, paq->run, run_start->run, run_start->flags,
            run_start[run_start->run - 1].run);
        crash();
    }
#endif

    bh = blk_head[paq->blk];

    /* pa_slock covers the whole body: a concurrent alloc or free would corrupt
     * the free chains under the merge.
     */
    kspinlock_lock(&pa_slock);

#ifdef CONFIG_TRACKPMEM
    kprintf("PMEM FREE  0x%x for %d [free=0x%x]\n", (uintptr_t) paq, num,
            (unsigned) mem_free_size);
#endif

    for (i = 0; i < num; ++i) {
        paq[i].flags &= PAQ_FLAG_PRESERVE_BITS;
    }

    atomic_add(&bh->generation, 1);

    run_start = paq;
    paq_end = paq + num;

    /* The range may cover only part of an allocation run. */
    if (IS_HEADQ(paq->run)) {
        curr = paq;
        next = &curr[curr->run];

        if (curr > bh->quanta) {
            prev = pa_getrunhead(curr - 1);

            /* coalesce with a free previous run */
            if (!(prev->flags & PAQ_FLAG_INUSE)) {
                dequeue_run(bh, prev);
                SET_TAIL(prev, 0);
                curr->run = 0;
                prev->run += (int32_t) num;
                SET_TAIL(prev, TAIL_CALC(prev->run));
                run_start = prev;
                coalesed = 1;
            }
        }
    } else {
        /* From the middle: the quanta in front become their own run. */
        curr = pa_getrunhead(paq);
        next = &curr[curr->run];
        curr->run = (int32_t) (paq - curr);
        SET_TAIL(curr, TAIL_CALC(curr->run));
    }

    if (!coalesed) {
        paq->run = (int32_t) num;
        SET_TAIL(paq, TAIL_CALC(paq->run));
    }

    /* next is the start of the following run */
    if (paq_end < next) {
        /* The trailing quanta stay an in-use run. */
        paq_end->run = (int32_t) (next - paq_end);
        paq_end->flags |= PAQ_FLAG_INUSE;
        SET_TAIL(paq_end, TAIL_CALC(paq_end->run));
#ifndef NDEBUG
    } else if (paq_end > next) {
        crash();
#endif

    } else if ((next < &bh->quanta[bh->num_quanta]) &&
               !(next->flags & PAQ_FLAG_INUSE)) {
        /* The next run is in bounds and free: coalesce with it. */
        dequeue_run(bh, next);
        SET_TAIL(run_start, 0);
        run_start->run += next->run;
        next->run = NON_HEAD_QUANTUM;
        SET_TAIL(run_start, TAIL_CALC(run_start->run));
        coalesed = 1;
    }

    enqueue_run(bh, run_start);

    verify_all();

    {
        paddr_t amount_freed = (paddr_t) num << QUANTUM_BITS;
#ifndef NDEBUG
        if (amount_freed < resv_size) {
            kprintf("amount_freed = %P, resv_size = %P\n",
                    (paddr_t) amount_freed, (paddr_t) resv_size);
        }
#endif /* NDEBUG */
        mem_reserved_size += resv_size;
        mem_free_size += (amount_freed - resv_size);
    }
    kspinlock_unlock(&pa_slock);
}

/* Adjacent pages need not be one allocation run (a system heap unmap can span
 * several), so free run by run, each only the quanta it owns.
 */
void pa_free_paddr(paddr_t p, paddr_t s, paddr_t resv_size)
{
    int num = (int) LEN_TO_NQUANTUM(s);

    while (num > 0) {
        struct pa_quantum *paq = pa_paddr_to_quantum(p);
        int num_to_free;
        paddr_t free_size;

        CRASHCHECK(!paq);
        num_to_free = min_int(paq->run, num);
        free_size = NQUANTUM_TO_LEN(num_to_free);
        pa_free(paq, (size_t) num_to_free, min(resv_size, free_size));
        num -= num_to_free;
        p += free_size;
        if (resv_size >= free_size)
            resv_size -= free_size;

        CRASHCHECK(num < 0);
        CRASHCHECK((resv_size & (NQUANTUM_TO_LEN(1) - 1)) != 0);
    }
}

/* Free a chain of runs linked via u.flink.next. */
void pa_free_list(struct pa_quantum *qp, paddr_t resv_size)
{
    struct pa_quantum *np;

    while (qp) {
        np = qp->u.flink.next;
        pa_free(qp, (size_t) qp->run, resv_size);
        qp = np;
    }
}

/* Does the restriction overlap any sysram block? */
int pa_sysram_overlap(struct pa_restrict *res)
{
    struct block_head *bh;
    struct block_head **bhp;

    bhp = blk_head;
    for (;;) {
        bh = *bhp++;
        if (!bh)
            break;
        if (!((res->end < bh->start.paddr) || (res->start > bh->end.paddr))) {
            return 1;
        }
    }
    return 0;
}

/* Is all of [start, start+len) inside one sysram block? sysram is the RAM the
 * allocator manages; RAM startup took with alloc_ram (including the avoid list)
 * is not in it.
 */
int pa_sysram_contains(paddr_t start, paddr_t len)
{
    struct block_head *bh;
    struct block_head **bhp;
    paddr_t end;

    if (len == 0 || start + len < start)
        return 0;
    end = start + len - 1;
    for (bhp = blk_head; (bh = *bhp); bhp++) {
        if (start >= bh->start.paddr && end <= bh->end.paddr)
            return 1;
    }
    return 0;
}

/* Set by startup from the first /memory range in the FDT. */
extern paddr_t ram_phys_start, ram_phys_end;

/* Is all of [start, start+len) RAM, allocator-managed or not? Works before
 * pa_init. RAM is assumed to be the one first /memory range; RAM in another
 * range is reported as not RAM.
 */
int pa_ram_contains(paddr_t start, paddr_t len)
{
    paddr_t last = start + len - 1;

    if (len == 0 || last < start)
        return 0;
    return start >= ram_phys_start && last < ram_phys_end;
}

static void pa_get_sizes(memsize_t *used, memsize_t *free_unreserved)
{
    memsize_t resv_free = mem_reserved_size;
    memsize_t resv_used = mem_reserved_configured - resv_free;
    memsize_t unresv_free = mem_free_size;
    memsize_t unresv_used =
        sysram_attr.size - (resv_used + unresv_free + resv_free);
    if (used)
        *used = resv_used + unresv_used;
    if (free_unreserved)
        *free_unreserved = unresv_free;
}

memsize_t pa_free_size(void)
{
    return mem_free_size;
}

/* Kernel extension entry points, reached via syscall_priv from roottask. */

void kext_pa_alloc_given(void *data)
{
    struct kcall_args_pa_alloc_given *kap = data;
    int r = pa_alloc_given(kap->pq, kap->num, kap->status);
    kext_status(NULL, r);
}

void kext_pa_free(void *data)
{
    struct kcall_args_pa_free *kap = data;
    pa_free(kap->paq, kap->num, kap->resv_size);
    kext_status(NULL, 0);
}

/* Whether pq, roottask's walk cursor in free queue freeq of bh, is a place that
 * walk can be: the queue's end marker or a quantum of bh's own array. A cursor
 * past the last queue is never dereferenced.
 */
static bool free_info_cursor_ok(struct block_head *bh,
                                const struct pa_quantum *pq,
                                unsigned freeq)
{
    if (freeq >= PA_FREE_QUEUES || pq == FREE_LIST_END(bh, freeq))
        return true;
    return pa_pq_in_array((uintptr_t) bh->quanta, bh->num_quanta, sizeof(*pq),
                          (uintptr_t) pq);
}

/* One step of a walk over the free runs of block blk_head[ka.blk], under
 * pa_slock; a generation change restarts the walk, and so does a cursor that
 * points outside the block (roottask hands back the one the last step gave it).
 * Status: PA_FREE_INFO_RUN (with the next run), PA_FREE_INFO_DONE or
 * PA_FREE_INFO_NO_BLOCK.
 */
void kext_pa_free_info(void *data)
{
    struct kcall_args_pa_free_info *kap = data;
    struct kcall_args_pa_free_info ka = *kap;
    struct block_head *bh;
    int result = PA_FREE_INFO_NO_BLOCK;

    kspinlock_lock(&pa_slock);
    bh = ka.blk < blk_count ? blk_head[ka.blk] : NULL;
    if (bh) {
        if (!ka.pq || ka.generation != bh->generation ||
            !free_info_cursor_ok(bh, ka.pq, ka.freeq)) {
            ka.generation = bh->generation;
            ka.freeq = 0;
            ka.pq = bh->free[0].next;
            ka.total = 0;
            ka.contig = 0;
        }
        while (ka.freeq < PA_FREE_QUEUES &&
               ka.pq == FREE_LIST_END(bh, ka.freeq))
            if (++ka.freeq < PA_FREE_QUEUES)
                ka.pq = bh->free[ka.freeq].next;
        result = PA_FREE_INFO_DONE;
        if (ka.freeq < PA_FREE_QUEUES) {
            ka.run_start = PQ_TO_PADDR(bh, ka.pq);
            ka.run_end = ka.run_start + NQUANTUM_TO_LEN(ka.pq->run) - 1;
            ka.pq = ka.pq->u.flink.next;
            result = PA_FREE_INFO_RUN;
        }
    }
    kspinlock_unlock(&pa_slock);
    *kap = ka;
    kext_status(NULL, result);
}

/* Run pa_init once for roottask and hand back the values it caches. */
void kext_pa_init(void *data)
{
    struct kcall_args_pa_init *kap = data;
    pa_init(kap->colors);
    kap->last_paddr_out = last_paddr;
    kap->restrict_proc_out = restrict_proc;
    kap->restrict_user_out = restrict_user;
    kap->system_heap_vaddr_out = system_heap_vaddr;
    kext_status(NULL, 0);
}

_Static_assert(sizeof(struct pa_quantum) == PA_PQ_SIZE,
               "PA_PQ_SIZE disagrees with struct pa_quantum");

/* The range ops of kext_pa_pq_op: flags of up to PA_PQ_RANGE_MAX consecutive
 * quanta of the kernel's array, read into a user array, changed in place, or
 * both. The whole range is checked before the first quantum is touched, and the
 * one user write comes before the first change, so a refused call has changed
 * nothing.
 */
static void pa_pq_range_op(struct kcall_args_pa_pq_op *kap,
                           thread_t *act,
                           unsigned op,
                           struct pa_quantum *pq)
{
    size_t n = kap->n;
    uint16_t *buf = kap->buf;
    size_t max = op == PA_PQ_MODIFY_FLAGS_RANGE && buf ? PA_PQ_RANGE_BOTH_MAX
                                                       : PA_PQ_RANGE_MAX;
    /* Read before the user write, which may reach the arguments themselves. */
    uint16_t set = (uint16_t) kap->set, clr = (uint16_t) kap->clr;
    uint16_t tmask = (uint16_t) kap->tmask, tval = (uint16_t) kap->tval;
    uint16_t tmp[PA_PQ_RANGE_MAX];
    struct user_slice out;
    size_t i;

    kap->result = 0;
    if (n == 0 || n > max ||
        !pa_pq_range_in_array((uintptr_t) quanta_base, quanta_count,
                              sizeof(*pq), (uintptr_t) pq, n)) {
        SETKSTATUS(act, EINVAL);
        return;
    }

    if (op == PA_PQ_GET_FLAGS_RANGE || buf) {
        for (i = 0; i < n; i++)
            tmp[i] = pq[i].flags;

        /* Probed, not user_slice_put: EFAULT must have stored nothing. The
         * array is under a page, so the two bytes probed cover its pages.
         */
        if (user_slice_init(act, buf, n * sizeof(tmp[0]), sizeof(tmp),
                            USER_SLICE_WR, &out) ||
            user_slice_copyout(&out, tmp)) {
            SETKSTATUS(act, EFAULT);
            return;
        }
    }
    if (op == PA_PQ_MODIFY_FLAGS_RANGE) {
        size_t changed = 0;

        for (i = 0; i < n; i++) {
            uint16_t old = pq[i].flags;

            if ((old & tmask) != tval)
                continue;
            pq[i].flags = (uint16_t) ((old & ~clr) | set);
            changed++;
        }
        kap->result = changed;
    }
    SETKSTATUS(act, EOK);
}

/* The fields of pq a chain walk reads, into roottask's node. */
static inline void pa_pq_node_out(struct pa_pq_node *node,
                                  const struct pa_quantum *pq)
{
    node->next = (uintptr_t) pq->u.inuse.next;
    node->qpos = pq->u.inuse.qpos;
    node->run = pq->run;
    node->flags = pq->flags;
    node->blk = pq->blk;
}

/* Get or set one pa_quantum field for roottask, which cannot read the kernel
 * heap.
 *
 * pq comes from roottask: either a quantum of the kernel's array, used in
 * place, or a fake quantum (pa_alloc_fake) in roottask's own heap, copied in
 * and back through a user slice so that no other pointer is dereferenced.
 */
void kext_pa_pq_op(void *data)
{
    struct kcall_args_pa_pq_op *kap = data;
    thread_t *act = get_active_thread(get_cpunum());
    struct pa_quantum *pq = kap->pq;
    struct pa_quantum *user_pq = NULL;
    struct pa_quantum_fake copy;
    uintptr_t result = 0;
    size_t field = 0, field_len = 0; /* the member a set op wrote */
    unsigned op = kap->op;           /* roottask memory: read once */

    if (op == PA_PQ_GET_FLAGS_RANGE || op == PA_PQ_MODIFY_FLAGS_RANGE) {
        pa_pq_range_op(kap, act, op, pq);
        return;
    }
    if (!pq) {
        kap->result = 0;
        SETKSTATUS(act, EINVAL);
        return;
    }
    if (!pa_pq_in_array((uintptr_t) quanta_base, quanta_count, sizeof(*pq),
                        (uintptr_t) pq)) {
        size_t len = op == PA_PQ_GET_FAKE_PADDR ? sizeof(copy) : sizeof(copy.q);

        if (user_slice_get(act, &copy, pq, len) != EOK) {
            kap->result = 0;
            SETKSTATUS(act, EFAULT);
            return;
        }
        user_pq = pq;
        pq = &copy.q;
    }

    switch (op) {
    case PA_PQ_GET_FLAGS:
        result = pq->flags;
        break;
    case PA_PQ_MODIFY_FLAGS: {
        unsigned old = pq->flags;
        pq->flags = (uint16_t) ((old & ~kap->clr) | kap->set);
        result = old;
        field = offsetof(struct pa_quantum, flags);
        field_len = sizeof(pq->flags);
        break;
    }
    case PA_PQ_GET_BLK:
        result = pq->blk;
        break;
    case PA_PQ_GET_RUN:
        result = (uintptr_t) (intptr_t) (int32_t) pq->run;
        break;
    case PA_PQ_SET_RUN:
        pq->run = (int32_t) kap->set;
        field = offsetof(struct pa_quantum, run);
        field_len = sizeof(pq->run);
        break;
    case PA_PQ_GET_INUSE_QPOS:
        result = pq->u.inuse.qpos;
        break;
    case PA_PQ_SET_INUSE_QPOS: {
        struct pa_quantum *link = (struct pa_quantum *) kap->clr;

        pa_pq_node_out(&kap->node, pq);
        pq->u.inuse.qpos = (uint32_t) kap->set;
        if (link && !pq->u.inuse.next) {
            pq->u.inuse.next = link;
            field = offsetof(struct pa_quantum, u.inuse);
            field_len = sizeof(pq->u.inuse);
            break;
        }
        field = offsetof(struct pa_quantum, u.inuse.qpos);
        field_len = sizeof(pq->u.inuse.qpos);
        break;
    }
    case PA_PQ_GET_INUSE_NEXT:
        result = (uintptr_t) pq->u.inuse.next;
        break;
    case PA_PQ_SET_INUSE_NEXT:
        pq->u.inuse.next = (struct pa_quantum *) kap->set;
        field = offsetof(struct pa_quantum, u.inuse.next);
        field_len = sizeof(pq->u.inuse.next);
        break;
    case PA_PQ_GET_NODE:
        pa_pq_node_out(&kap->node, pq);
        break;
    case PA_PQ_GET_FAKE_PADDR:
        if (pq->blk == PAQ_BLK_FAKE) {
            result = (uintptr_t) ((struct pa_quantum_fake *) pq)->paddr;
        }
        break;
    default:
        kap->result = 0;
        SETKSTATUS(act, EINVAL);
        return;
    }

    /* Write back only the member set, so a concurrent update of another member
     * of the same fake quantum is not undone.
     */
    if (field_len && user_pq &&
        user_slice_put(act, (char *) user_pq + field, (char *) pq + field,
                       field_len) != EOK) {
        kap->result = 0;
        SETKSTATUS(act, EFAULT);
        return;
    }
    kap->result = result;
    SETKSTATUS(act, EOK);
}

/* Pointer/paddr results go in a0 via SETREGSTATUS: SETKSTATUS narrows to int.
 */
void kext_pa_quantum_to_paddr(void *data)
{
    struct pa_quantum *pq = data;
    paddr_t r = pa_quantum_to_paddr(pq);
    SETREGSTATUS(&get_active_thread(get_cpunum())->reg, r);
}

void kext_pa_paddr_to_quantum(void *data)
{
    paddr_t paddr = (paddr_t) (uintptr_t) data;
    struct pa_quantum *pq = pa_paddr_to_quantum(paddr);
    SETREGSTATUS(&get_active_thread(get_cpunum())->reg, pq);
}

void kext_pa_start_background(void *data)
{
    (void) data;
    pa_start_background();
    kext_status(NULL, 0);
}

void kext_pa_free_paddr(void *data)
{
    struct kcall_args_pa_free_paddr *kap = data;
    pa_free_paddr(kap->p, kap->s, kap->resv_size);
    kext_status(NULL, 0);
}

struct kcall_args_pa_free_list {
    struct pa_quantum *qp;
    paddr_t resv_size;
};

void kext_pa_free_list(void *data)
{
    struct kcall_args_pa_free_list *kap = data;
    pa_free_list(kap->qp, kap->resv_size);
    kext_status(NULL, 0);
}

/* Whether the one restriction entry data overlaps sysram: 1 or 0, or -EINVAL
 * for NULL and -EFAULT for an entry the caller cannot read.
 */
void kext_pa_sysram_overlap(void *data)
{
    thread_t *act = get_active_thread(get_cpunum());
    const struct pa_restrict *p = data;
    struct pa_restrict res;

    if (!p || pa_restrict_get(act, p, &res) != EOK) {
        kcall_err(act, p ? EFAULT : EINVAL);
        return;
    }
    kext_status(act, pa_sysram_overlap(&res));
}


/* Bytes of the longest free run: the largest contiguous allocation that can
 * succeed now. The walk is under pa_slock with interrupts off and any
 * /sys/kstats reader may cause it, so it visits at most PA_LARGEST_RUN_VISITS
 * default-queue runs. It skips a block whose max_free_run (an upper bound: a
 * carve never lowers it) cannot beat the best, and stops at a run meeting the
 * bound, which enqueue_run puts first. So the result is exact unless memory
 * holds more large free runs than the cap, and then a lower bound.
 */
#define PA_LARGEST_RUN_VISITS 256
_Static_assert(PA_DEFAULT_QUEUE == 0,
               "pa_largest_free_run scans queues 1 .. PA_FREE_QUEUES - 1");
static memsize_t pa_largest_free_run(void)
{
    struct block_head **rover, *bh;
    size_t best = 0;
    unsigned visits = PA_LARGEST_RUN_VISITS;

    kspinlock_lock(&pa_slock);
    for (rover = blk_head; (bh = *rover); rover++) {
        struct pa_quantum *qp;

        if (bh->max_free_run <= best)
            continue;
        for (qp = bh->free[PA_DEFAULT_QUEUE].next;
             qp != FREE_LIST_END(bh, PA_DEFAULT_QUEUE) &&
             best < bh->max_free_run && visits;
             qp = qp->u.flink.next, visits--)
            if (qp->run > 0 && (size_t) qp->run > best)
                best = (size_t) qp->run;
        for (size_t q = PA_FREE_QUEUES - 1; q > best; q--)
            if (!FREE_LIST_EMPTY(bh, q)) {
                best = q;
                break;
            }
    }
    kspinlock_unlock(&pa_slock);
    return NQUANTUM_TO_LEN((memsize_t) best);
}

/* Memory totals; largest_free_run only when asked, since only a kstats read
 * wants its walk.
 */
void kext_pa_get_sizes(void *data)
{
    struct kcall_args_pa_sizes *kap = data;
    unsigned flags = kap->flags;

    if (flags & ~PA_SIZES_LARGEST_RUN) {
        kcall_err(get_active_thread(get_cpunum()), EINVAL);
        return;
    }
    pa_get_sizes(&kap->used, &kap->free_unreserved);
    kap->reserved = mem_reserved_size;
    kap->total = sysram_attr.size;
    kap->largest_free_run =
        (flags & PA_SIZES_LARGEST_RUN) ? pa_largest_free_run() : 0;
    kext_status(NULL, 0);
}
