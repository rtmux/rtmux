/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * byte-fifo.h - a byte FIFO between one producer and one consumer.
 *
 * The buffer size is a power of two. in and out run free and wrap as unsigned:
 * in - out is the fill level even across a wrap, and a position p names byte
 * buf[p & mask]. Only the producer writes in and only the consumer writes out.
 * Each side loads the other's index relaxed and publishes its own with release
 * after its copy. The consumer orders its copy out after its load of in with an
 * acquire fence. The producer's write over freed space is ordered after its
 * load of out only by the control dependency on the room computed from it, as
 * in Linux's kfifo; C11 does not guarantee this.
 *
 * The calls of each side must not overlap and must be ordered, as they are on
 * one thread. No lock is taken: a FIFO with more producers or more consumers
 * needs the caller's own serialization on that side.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _SYS_BYTE_FIFO_H
#define _SYS_BYTE_FIFO_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

struct byte_fifo {
    uint8_t *buf;
    unsigned mask; /* size - 1 */
    _Atomic unsigned in;
    _Atomic unsigned out;
};

/**
 * BYTE_FIFO_SIZE_OK - whether a size can back a byte FIFO
 * @size: the buffer size in bytes
 *
 * True when @size is a nonzero power of two.
 */
#define BYTE_FIFO_SIZE_OK(size) ((size) != 0 && ((size) & ((size) - 1)) == 0)

/**
 * BYTE_FIFO_INIT - static initializer for an empty FIFO
 * @array: a uint8_t array whose size passes BYTE_FIFO_SIZE_OK()
 */
#define BYTE_FIFO_INIT(array) {.buf = (array), .mask = sizeof(array) - 1}

/**
 * byte_fifo_init - make an empty FIFO over a buffer
 * @f: the FIFO
 * @buf: its storage, which must outlive the FIFO
 * @size: the size of @buf in bytes; must pass BYTE_FIFO_SIZE_OK()
 *
 * Call before either side uses @f, and publish @f to them with a release (or
 * create their threads after this call).
 */
static inline void byte_fifo_init(struct byte_fifo *f,
                                  uint8_t *buf,
                                  size_t size)
{
    f->buf = buf;
    f->mask = (unsigned) size - 1;
    atomic_init(&f->in, 0);
    atomic_init(&f->out, 0);
}

/**
 * byte_fifo_put - copy bytes in
 * @f: the FIFO
 * @buf: the bytes to copy
 * @len: how many bytes @buf holds
 *
 * Copies as much of @buf as there is room for, from its start; the rest is left
 * to the caller, which counts it as dropped if it does not retry.
 *
 * Producer only.
 *
 * Return: the number of bytes copied, from 0 to @len.
 */
static inline size_t byte_fifo_put(struct byte_fifo *f,
                                   const void *buf,
                                   size_t len)
{
    unsigned in = atomic_load_explicit(&f->in, memory_order_relaxed);
    unsigned out = atomic_load_explicit(&f->out, memory_order_relaxed);
    size_t room = f->mask + 1 - (in - out);
    size_t n = len < room ? len : room;
    size_t off = in & f->mask;
    size_t first = n < f->mask + 1 - off ? n : f->mask + 1 - off;

    memcpy(f->buf + off, buf, first);
    memcpy(f->buf, (const uint8_t *) buf + first, n - first);
    atomic_store_explicit(&f->in, in + (unsigned) n, memory_order_release);
    return n;
}

/**
 * byte_fifo_get - copy the oldest bytes out
 * @f: the FIFO
 * @buf: where to copy them
 * @len: the most bytes @buf takes
 *
 * Copies up to @len of the oldest bytes and frees their space for the producer.
 *
 * Consumer only.
 *
 * Return: the number of bytes copied, from 0 (empty) to @len.
 */
static inline size_t byte_fifo_get(struct byte_fifo *f, void *buf, size_t len)
{
    unsigned out = atomic_load_explicit(&f->out, memory_order_relaxed);
    unsigned in = atomic_load_explicit(&f->in, memory_order_relaxed);
    size_t n = len < in - out ? len : in - out;
    size_t off = out & f->mask;
    size_t first = n < f->mask + 1 - off ? n : f->mask + 1 - off;

    atomic_thread_fence(memory_order_acquire);
    memcpy(buf, f->buf + off, first);
    memcpy((uint8_t *) buf + first, f->buf, n - first);
    atomic_store_explicit(&f->out, out + (unsigned) n, memory_order_release);
    return n;
}

/**
 * byte_fifo_skip_to - discard the bytes before a position
 * @f: the FIFO
 * @pos: a value of in that the producer has published, read by any thread
 *
 * Frees the bytes from out up to @pos without copying them. A @pos at or behind
 * out, or past the in this side sees, is ignored, so out never moves backward
 * or past in. A @pos handed over from another thread should be read there with
 * an acquire of in and passed on with release and acquire, so the consumer sees
 * in at least at @pos and does not ignore it.
 *
 * Consumer only.
 */
static inline void byte_fifo_skip_to(struct byte_fifo *f, unsigned pos)
{
    unsigned out = atomic_load_explicit(&f->out, memory_order_relaxed);
    unsigned in = atomic_load_explicit(&f->in, memory_order_relaxed);
    unsigned ahead = pos - out;

    if (ahead != 0 && ahead <= in - out)
        atomic_store_explicit(&f->out, pos, memory_order_release);
}

#endif /* _SYS_BYTE_FIFO_H */
