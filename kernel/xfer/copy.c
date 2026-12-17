/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <unistd.h>
#include <setjmp.h>
#include <core/globals.h>

/* Fault-safe probe of "words" 32-bit words (write: read-back-write). The range
 * check before RD_PROBE_INT/WR_PROBE_INT bounds an address only from above, so
 * NULL and unmapped addresses below the boundary reach the probe, and most
 * kcalls arm no handler. With none armed a private env turns the fault into an
 * error return; an armed caller's handler is used as is.
 *
 * Only RISCV_EXC_IS_PAGE_FAULT is recovered: a misaligned pointer is safe only
 * where misaligned accesses are resolved in hardware or M-mode (QEMU virt and
 * OpenSBI; tests/userland/user-ptr-negative.c). A target trapping misaligned
 * loads to S-mode needs that recovery widened first.
 * Return value: 0 if the whole extent is accessible, otherwise the fault status
 */
int xfer_probe(void *loc, unsigned words, int write)
{
    void *old_handler;
    volatile uint32_t *p = (volatile uint32_t *) loc;
    jmp_buf *old_env = NULL;
    jmp_buf env;
    unsigned i;

    if (!(old_handler = (void *) GET_XFER_HANDLER())) {
        int status;

        old_env = GET_XFER_ENV();
        SET_XFER_ENV(&env);
        if ((status = xfer_setjmp(*GET_XFER_ENV()))) {
            SET_XFER_HANDLER(old_handler);
            SET_XFER_ENV(old_env);
            return status;
        }
        SET_XFER_HANDLER(&xfer_src_handlers);
    }

    if (write) {
        for (i = 0; i < words; i++)
            p[i] = p[i];
    } else {
        for (i = 0; i < words; i++)
            (void) p[i];
    }
    SET_XFER_HANDLER(old_handler);
    if (!old_handler) {
        /* Never leave xfer_env[cpu] pointing at this dead frame. */
        SET_XFER_ENV(old_env);
    }

    return 0;
}

/* Fault-safe access to one user word: an atomic fetch-and-OR (rmw != 0) or an
 * atomic load (rmw == 0, bits ignored). See xfer_fetch_or_user.
 */
static int xfer_user_word(volatile unsigned *uaddr,
                          unsigned bits,
                          unsigned *oldp,
                          int rmw)
{
    void *old_handler;
    jmp_buf *old_env = NULL;
    jmp_buf env;
    unsigned old;

    if ((uintptr_t) uaddr & (sizeof(unsigned) - 1))
        return EFAULT;
    if (!(old_handler = (void *) GET_XFER_HANDLER())) {
        int status;

        old_env = GET_XFER_ENV();
        SET_XFER_ENV(&env);
        if ((status = xfer_setjmp(*GET_XFER_ENV()))) {
            SET_XFER_HANDLER(old_handler);
            SET_XFER_ENV(old_env);
            return status;
        }
        SET_XFER_HANDLER(&xfer_src_handlers);
    }

    old = rmw ? __atomic_fetch_or(uaddr, bits, __ATOMIC_SEQ_CST)
              : __atomic_load_n(uaddr, __ATOMIC_ACQUIRE);

    SET_XFER_HANDLER(old_handler);
    if (!old_handler)
        SET_XFER_ENV(old_env);
    if (oldp)
        *oldp = old;
    return 0;
}

/* xfer_probe's recovery with a single atomic RMW: a read-back-write would
 * clobber a concurrent owner/count update from another hart (kernel/sync/
 * core.c), so sync_t probes use this; OR-ing 0 probes writability. A misaligned
 * AMO traps unrecovered, so misaligned addresses are refused. *oldp (may be
 * NULL) gets the value before the OR.
 */
int xfer_fetch_or_user(volatile unsigned *uaddr, unsigned bits, unsigned *oldp)
{
    return xfer_user_word(uaddr, bits, oldp, 1);
}

/* The thread's TLS flags word (PTHREAD_CANCEL_* bits), or 0 with no TLS or an
 * unreadable word. A user TLS is user memory, read by a fault-safe atomic load
 * with no write to the line. thp must be the running thread.
 */
unsigned tls_flags_load(thread_t *thp)
{
    struct _thread_local_storage *tls = thp->un.lcl.tls;
    unsigned flags = 0;

    if (!tls)
        return 0;
    if ((uintptr_t) tls >= KERNEL_VIRT_BASE)
        return tls->__flags;
    if (xfer_user_word((volatile unsigned *) &tls->__flags, 0, &flags, 0) != 0)
        return 0;
    return flags;
}

int xfer_atomic_or_user(volatile unsigned *uaddr, unsigned bits)
{
    return xfer_fetch_or_user(uaddr, bits, NULL);
}

/* A word as xfer_memcpy moves it: it may alias any object. */
typedef uintptr_t __attribute__((__may_alias__)) xfer_word_t;

/* Copy between a kernel and a user buffer; a fault returns an error. */
int xfer_memcpy(void *dst, const void *src, size_t len)
{
    void *old_handler;
    jmp_buf env, *old_env = GET_XFER_ENV();
    register uint8_t *d;
    register const uint8_t *s;

    if (!(old_handler = (void *) GET_XFER_HANDLER())) {
        int status;

        SET_XFER_ENV(&env);
        if ((status = xfer_setjmp(*GET_XFER_ENV()))) {
            /* Leave no handler armed with this dead env behind. */
            SET_XFER_HANDLER(old_handler);
            SET_XFER_ENV(old_env);
            return status;
        }
        SET_XFER_HANDLER(&xfer_src_handlers);
    }
    d = dst;
    s = src;

    /* Words when both ends share alignment: an aligned word lies in one page,
     * so a fault still stops at a page boundary with every byte before it
     * moved. Volatile keeps the compiler from turning the loops into memcpy.
     */
    if ((((uintptr_t) d ^ (uintptr_t) s) & (sizeof(xfer_word_t) - 1)) == 0) {
        while (len && ((uintptr_t) d & (sizeof(xfer_word_t) - 1))) {
            *(volatile uint8_t *) d++ = *(const volatile uint8_t *) s++;
            len--;
        }
        while (len >= sizeof(xfer_word_t)) {
            *(volatile xfer_word_t *) (void *) d =
                *(const volatile xfer_word_t *) (const void *) s;
            d += sizeof(xfer_word_t);
            s += sizeof(xfer_word_t);
            len -= sizeof(xfer_word_t);
        }
    }
    while (len--) {
        *(volatile uint8_t *) d++ = *(const volatile uint8_t *) s++;
    }

    SET_XFER_HANDLER(old_handler);
    if (!old_handler)
        SET_XFER_ENV(old_env);
    return 0;
}

/* Copy a kernel buffer to a user buffer or iov set; a fault returns an error.
 *
 * Every exit clears the handler: one left armed would outlive this frame's env,
 * and a later xfer_memcpy/xfer_probe on the hart (specialret() continues its
 * drain loop after a failure) would skip installing its own env and longjmp
 * into the dead frame.
 */
int xfer_cpy_diov(thread_t *thpd,
                  iov_t *dst,
                  uint8_t *saddr,
                  int dparts,
                  size_t slen)
{
    jmp_buf env;
    int status;
    char *daddr;
    size_t dlen;


    SET_XFER_ENV(&env);
    if ((status = xfer_setjmp(*GET_XFER_ENV()))) {
        SET_XFER_HANDLER(0);
        return status;
    }

    if (dparts < 0) {
        if (!WR_PROBE_PTR(thpd, dst, PARTS_TO_LEN(dparts))) {
            SET_XFER_HANDLER(0);
            return XFER_DST_FAULT;
        }
        SET_XFER_HANDLER(&xfer_src_handlers);
        xfer_memcpy(dst, saddr, min_size(slen, PARTS_TO_LEN(dparts)));
        SET_XFER_HANDLER(0);
        return 0;
    } else if (dparts == 0)
        return 0;

    SET_XFER_HANDLER(&xfer_dst_handlers);
    daddr = (char *) GETIOVBASE(dst);
    dlen = GETIOVLEN(dst);
    if (!WR_PROBE_PTR(thpd, daddr, dlen)) {
        SET_XFER_HANDLER(0);
        return XFER_DST_FAULT;
    }

    SET_XFER_HANDLER(&xfer_src_handlers);

    if (slen <= dlen) {
        xfer_memcpy(daddr, saddr, slen);
    } else {
        /* dparts >= 1 here and the loop breaks when it reaches zero; stated for
         * the prover, which does not read a break as a bound.
         */
        /*@ loop invariant dparts >= 1; */
        while (1) {
            xfer_memcpy(daddr, saddr, dlen);
            if (--dparts == 0) {
                break;
            }
            saddr += dlen;
            slen -= dlen;
            ++dst;
            SET_XFER_HANDLER(&xfer_dst_handlers);
            daddr = (char *) GETIOVBASE(dst);
            dlen = GETIOVLEN(dst);
            if (!WR_PROBE_PTR(thpd, daddr, dlen)) {
                SET_XFER_HANDLER(0);
                return XFER_DST_FAULT;
            }
            SET_XFER_HANDLER(&xfer_src_handlers);
            if (slen <= dlen) {
                xfer_memcpy(daddr, saddr, slen);
                break;
            }
        }
    }

    SET_XFER_HANDLER(0);
    return 0;
}

/* xfer_cpy_diov XFER_STEP_ENTRIES entries (empty ones included) at a time,
 * resuming at entry *idx with *copied bytes placed. Each entry is read once,
 * under the fault handlers.
 *
 * Returns 0 (*copied may be short of slen), XFER_YIELD with the resume position
 * saved, or a fault.
 */
int xfer_cpy_diov_step(thread_t *thpd,
                       iov_t *dst,
                       int dparts,
                       const uint8_t *saddr,
                       size_t slen,
                       unsigned *idx,
                       size_t *copied)
{
    jmp_buf env;
    unsigned i = *idx, ents = 0;
    size_t done = *copied;
    int status;

    SET_XFER_ENV(&env);
    if ((status = xfer_setjmp(*GET_XFER_ENV()))) {
        SET_XFER_HANDLER(0);
        return status;
    }
    while (done < slen && i < (unsigned) dparts) {
        char *daddr;
        size_t dlen;

        SET_XFER_HANDLER(&xfer_dst_handlers);
        daddr = (char *) GETIOVBASE(&dst[i]);
        dlen = GETIOVLEN(&dst[i]);
        i++;
        if (dlen) {
            size_t n = min_size(dlen, slen - done);

            if (!WR_PROBE_PTR(thpd, daddr, n)) {
                SET_XFER_HANDLER(0);
                return XFER_DST_FAULT;
            }
            SET_XFER_HANDLER(&xfer_src_handlers);
            xfer_memcpy(daddr, saddr + done, n);
            done += n;
        }
        if (++ents >= XFER_STEP_ENTRIES && done < slen &&
            i < (unsigned) dparts) {
            *idx = i;
            *copied = done;
            SET_XFER_HANDLER(0);
            return XFER_YIELD;
        }
    }
    *idx = i;
    *copied = done;
    SET_XFER_HANDLER(0);
    return 0;
}
