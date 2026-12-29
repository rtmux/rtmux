/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Kernel access to the two words of a user sync_t. sync_probe checks them once
 * at the start of a call, and another thread may unmap them at any point after:
 * the interrupts-on gaps between a call's locks answer the unmap's TLB
 * shootdown, and a translation this hart does not hold needs none. So every
 * later access may fault. Each one here is a single instruction listed in the
 * sync_word table; the trap handler skips it (sync_word_fault), which leaves
 * the result set beforehand: a store is dropped, a load or a fetch reads as
 * "gone" (the caller's choice for a load, else SYNC_WORD_GONE), and a
 * compare-and-swap fails.
 *
 * A dropped store needs no other handling. User space can write these words at
 * any time, so the kernel already takes nothing in them on trust.
 *
 * The words must be aligned (sync_probe), or an atomic traps for that instead.
 */

#ifndef _SYNC_WORD_H
#define _SYNC_WORD_H

#include <stdbool.h>
#include <stdint.h>

/* Reads as no owner, no special word and no semaphore value the kernel or libc
 * stores: those are 32 bits wide, or not negative.
 */
#define SYNC_WORD_GONE ((unsigned long) -2L)

/* An entry is the instruction's distance from the entry itself. */
#define SYNC_WORD_ENTRY(insn)         \
    ".pushsection sync_word, \"a\"\n" \
    ".word " insn                     \
    " - .\n"                          \
    ".popsection\n"

static inline unsigned long sync_word_load(const volatile void *word,
                                           unsigned long gone)
{
    unsigned long v = gone;

    __asm__ volatile("1: ld %0, (%1)\n" SYNC_WORD_ENTRY("1b")
                     : "+&r"(v)
                     : "r"(word)
                     : "memory");
    return v;
}

static inline void sync_word_store(volatile void *word, unsigned long v)
{
    __asm__ volatile("1: sd %1, (%0)\n" SYNC_WORD_ENTRY("1b")
                     :
                     : "r"(word), "r"(v)
                     : "memory");
}

static inline unsigned long sync_word_or(volatile void *word,
                                         unsigned long bits)
{
    unsigned long old = SYNC_WORD_GONE;

    __asm__ volatile("1: amoor.d.aqrl %0, %2, (%1)\n" SYNC_WORD_ENTRY("1b")
                     : "+&r"(old)
                     : "r"(word), "r"(bits)
                     : "memory");
    return old;
}

static inline void sync_word_clear(volatile void *word, unsigned long bits)
{
    __asm__ volatile("1: amoand.d.aqrl zero, %1, (%0)\n" SYNC_WORD_ENTRY("1b")
                     :
                     : "r"(word), "r"(~bits)
                     : "memory");
}

static inline unsigned long sync_word_add(volatile void *word, unsigned long n)
{
    unsigned long old = SYNC_WORD_GONE;

    __asm__ volatile("1: amoadd.d.aqrl %0, %2, (%1)\n" SYNC_WORD_ENTRY("1b")
                     : "+&r"(old)
                     : "r"(word), "r"(n)
                     : "memory");
    return old;
}

/* The value found: old if the swap was made, never old if the word is gone. A
 * page unmapped between the two instructions fails the store, and the retry's
 * load then finds it gone.
 */
static inline unsigned long sync_word_cas(volatile void *word,
                                          unsigned long old,
                                          unsigned long new)
{
    unsigned long prev, fail;

    __asm__ volatile(
        "0: not %0, %3\n"
        "   li %1, 1\n"
        "1: lr.d.aq %0, (%2)\n"
        "   bne %0, %3, 3f\n"
        "2: sc.d.rl %1, %4, (%2)\n"
        "   bnez %1, 0b\n"
        "3:\n" SYNC_WORD_ENTRY("1b") SYNC_WORD_ENTRY("2b")
        : "=&r"(prev), "=&r"(fail)
        : "r"(word), "r"(old), "r"(new)
        : "memory");
    return prev;
}

/* Whether pc is one of the accesses above, all uncompressed: the handler of its
 * page fault resumes after it.
 */
bool sync_word_fault(uintptr_t pc);

#endif
