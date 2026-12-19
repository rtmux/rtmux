/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _PAGE_MERGE_H
#define _PAGE_MERGE_H

/* Change bytes of a page that others may be storing to, and lose none of their
 * stores: each byte that still holds what the caller took it for becomes the
 * new one, and one that holds anything else is left alone. kext_kpage_merge is
 * the kernel's entry to it; tests/host/test-page-merge.c runs it on the host.
 */

#include <stddef.h>
#include <stdint.h>

/* One attempt to change *word from *cur to want: nonzero if it did, else *cur
 * is what the word held. The kernel has its own (page_merge_cas in
 * page-merge-cas.h), as GCC makes a loop of the weak compare-and-swap too on
 * RISC-V.
 */
#ifndef PAGE_MERGE_CAS
#define PAGE_MERGE_CAS(word, cur, want)                               \
    __atomic_compare_exchange_n(word, cur, want, 1, __ATOMIC_RELAXED, \
                                __ATOMIC_RELAXED)
#endif

/* One word of the page: cur with each byte in which mask is 0xff and cur equals
 * base taken from new. The bytes of mask are 0 or 0xff.
 */
static inline uint64_t page_merge_word(uint64_t cur,
                                       uint64_t base,
                                       uint64_t new,
                                       uint64_t mask)
{
    const uint64_t low7 = 0x7f7f7f7f7f7f7f7fUL;
    uint64_t diff = cur ^ base;
    /* the top bit of each byte in which cur and base differ */
    uint64_t kept = (((diff & low7) + low7) | diff) & ~low7;

    mask &= ~((kept >> 7) * 0xffUL);
    return (cur & ~mask) | (new &mask);
}

/* Merge the len bytes at page, in place: a byte that equals its byte in base
 * becomes the one in new, where base or new as NULL stands for zeros. A word
 * nothing changes in is not written; a changed word is swapped whole, its bytes
 * outside the range with the values they hold. The words are changed with a
 * compare-and-swap each, at most tries of them in all counting those that
 * another store made fail. Each is a single attempt, which does not try again
 * by itself for as long as another hart stores beside the word.
 *
 * Return value: the bytes done, from the start: less than len when the tries
 * ran out.
 */
static inline size_t page_merge(void *page,
                                const void *base,
                                const void *new,
                                size_t len,
                                unsigned tries)
{
    size_t done = 0;

    while (done < len) {
        uintptr_t at = (uintptr_t) page + done;
        uint64_t *word = (uint64_t *) (at & ~(uintptr_t) 7);
        size_t skip = at & 7;
        size_t n = len - done < 8 - skip ? len - done : 8 - skip;
        uint64_t b = 0, w = 0, cur, want;
        uint64_t mask = (n == 8 ? ~0UL : (1UL << 8 * n) - 1) << 8 * skip;

        if (base)
            __builtin_memcpy((char *) &b + skip, (const char *) base + done, n);
        if (new)
            __builtin_memcpy((char *) &w + skip, (const char *) new + done, n);
        cur = __atomic_load_n(word, __ATOMIC_RELAXED);
        while ((want = page_merge_word(cur, b, w, mask)) != cur) {
            if (!tries--)
                return done;
            if (PAGE_MERGE_CAS(word, &cur, want))
                break;
        }
        done += n;
    }
    return done;
}

#endif /* _PAGE_MERGE_H */
