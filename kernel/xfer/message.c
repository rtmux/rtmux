/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <unistd.h>
#include <core/globals.h>
#include <page-refresh.h>

#define XFER_CHUNKSIZE 4096

static void xfer_cpy(thread_t *thp, char *dst, char *src, size_t nbytes)
{
    size_t size;

    do {
        xfer_memcpy(dst, src, size = min_size(nbytes, XFER_CHUNKSIZE));
        thp->args.ms.msglen += (uint32_t) size;
        src += size;
        dst += size;
    } while (nbytes -= size);
}

/* Snapshot the entry once, so the checked base and length are the pair used
 * even if another thread rewrites it. It must lie inside bound (0: no check)
 * with off not past its end.
 *
 * Returns 0 or fault.
 */
static int xfer_entry(const iov_t *e,
                      uintptr_t bound,
                      size_t off,
                      int fault,
                      char **addr,
                      size_t *len)
{
    iov_t snap = *e;
    uintptr_t base = (uintptr_t) GETIOVBASE(&snap), last;
    size_t n = GETIOVLEN(&snap);

    if (off > n)
        return fault;
    if (bound && n) {
        last = base + n - 1;
        if (last < base || !WITHIN_BOUNDARY(base, last, bound))
            return fault;
    }
    *addr = (char *) base;
    *len = n;
    return 0;
}

/* Break the mark of the page w->dst maps, if mm_map_xfer noted one there, just
 * before the walk's first byte into it: PTE_W only, which fails the refresh,
 * and the record of the bytes copied gives PTE_D (mm_xfer_stored). A part the
 * walk does not reach is left marked, so its page takes the refresh.
 */
static void xfer_break_marked(struct xfer_walk *w)
{
    ptrdiff_t i = w->dst - w->dfirst;

    if (i < 0 || i >= XFER_MARKED_MAX || !(w->dmarked & (1u << i)))
        return;
    w->dmarked &= ~(1u << i);
    mm_refresh_break(w->dprp, (uintptr_t) GETIOVBASE(&w->duva[i]) + w->doff,
                     PTE_W);
}

/* Move data until a vector runs out or a bounded walk's step is done. On a
 * fault in_copy says whether a copy or an entry read stopped; on XFER_YIELD w
 * holds the resume position and msglen the bytes moved.
 */
static int xferiov_walk(thread_t *sthp, struct xfer_walk *w)
{
    char *dbase, *sbase;
    size_t dtot, stot, n;
    struct xfer_spent *sp = w->spent;
    int ret;

    if ((ret = xfer_entry(w->dst, w->dbound, w->doff, XFER_DST_FAULT, &dbase,
                          &dtot)) ||
        (ret = xfer_entry(w->src, w->sbound, w->soff, XFER_SRC_FAULT, &sbase,
                          &stot)))
        return ret;

    for (;;) {
        bool dnext, snext;

        n = min_size(dtot - w->doff, stot - w->soff);
        if (sp)
            n = min_size(n, XFER_STEP_BYTES - sp->bytes);

        /* One byte of the source is read before a break, with in_copy still
         * clear: a source that faults there stops the walk as an entry read,
         * which marks no byte, before the page loses its mark.
         */
        if (w->dmarked && n) {
            (void) *(volatile const char *) (sbase + w->soff);
            xfer_break_marked(w);
        }
        w->in_copy = true;
        __atomic_signal_fence(__ATOMIC_SEQ_CST); /* a fault must find it set */
        xfer_cpy(sthp, dbase + w->doff, sbase + w->soff, n);
        __atomic_signal_fence(__ATOMIC_SEQ_CST);
        w->in_copy = false;
        w->doff += n;
        w->soff += n;
        if (sp)
            sp->bytes += (unsigned) n;

        dnext = w->doff == dtot;
        snext = w->soff == stot;
        if (dnext) {
            ++w->dst;
            w->doff = 0;
            if (--w->dparts == 0)
                return 0;
        }
        if (snext) {
            ++w->src;
            w->soff = 0;
            if (--w->sparts == 0)
                return 0;
        }
        if (sp) {
            sp->ents += dnext + snext;
            if (xfer_step_over(sp))
                return XFER_YIELD;
        }
        if (dnext && (ret = xfer_entry(w->dst, w->dbound, 0, XFER_DST_FAULT,
                                       &dbase, &dtot)))
            return ret;
        if (snext && (ret = xfer_entry(w->src, w->sbound, 0, XFER_SRC_FAULT,
                                       &sbase, &stot)))
            return ret;
    }
}

/* Copy between two iov vectors from w. The caller arms the fault handlers; the
 * env armed here turns a fault anywhere in the walk into its status.
 */
int(xferiov)(thread_t *sthp, struct xfer_walk *w)
{
    jmp_buf env, *old_env = GET_XFER_ENV();
    int status;

    SET_XFER_ENV(&env);
    if ((status = xfer_setjmp(*GET_XFER_ENV()))) {
        SET_XFER_ENV(old_env);
        return status;
    }
    status = xferiov_walk(sthp, w);
    SET_XFER_ENV(old_env);
    return status;
}
