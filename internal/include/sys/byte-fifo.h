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

/* Copy len bytes to or from position pos, split across the end of the buffer.
 * len is at most the buffer size.
 */
static inline void __byte_fifo_copy_in(struct byte_fifo *f,
                                       unsigned pos,
                                       const void *buf,
                                       size_t len)
{
    size_t off = pos & f->mask;
    size_t first = len < f->mask + 1 - off ? len : f->mask + 1 - off;

    memcpy(f->buf + off, buf, first);
    memcpy(f->buf, (const uint8_t *) buf + first, len - first);
}

static inline void __byte_fifo_copy_out(const struct byte_fifo *f,
                                        unsigned pos,
                                        void *buf,
                                        size_t len)
{
    size_t off = pos & f->mask;
    size_t first = len < f->mask + 1 - off ? len : f->mask + 1 - off;

    memcpy(buf, f->buf + off, first);
    memcpy((uint8_t *) buf + first, f->buf, len - first);
}

/**
 * byte_fifo_len - bytes queued
 * @f: the FIFO
 *
 * The producer can only add to it, so the bytes seen stay queued until the
 * consumer frees them. The count does not order reading them;
 * byte_fifo_out_prepare() does. byte_fifo_room() also calls it on the producer
 * side, where it is at most the bytes queued.
 *
 * Consumer only.
 *
 * Return: the number of bytes the consumer can read, from 0 (empty) to the
 * size.
 */
static inline size_t byte_fifo_len(const struct byte_fifo *f)
{
    unsigned out = atomic_load_explicit(&f->out, memory_order_relaxed);
    unsigned in = atomic_load_explicit(&f->in, memory_order_relaxed);

    return in - out;
}

/**
 * byte_fifo_room - free space
 * @f: the FIFO
 *
 * The consumer can only add to it, so the room seen stays free until the
 * producer publishes.
 *
 * Producer only.
 *
 * Return: the number of bytes the producer can write, from 0 (full) to the
 * size.
 */
static inline size_t byte_fifo_room(const struct byte_fifo *f)
{
    return f->mask + 1 - byte_fifo_len(f);
}

/**
 * byte_fifo_in_prepare - copy bytes in without publishing them
 * @f: the FIFO
 * @off: where to start, in bytes past in
 * @buf: the bytes to copy
 * @len: how many bytes @buf holds
 *
 * The consumer does not see the bytes until byte_fifo_in_finish() covers them.
 * @off + @len must be at most byte_fifo_room(), called before this; the control
 * dependency on that count orders the write after room()'s load of out.
 *
 * Producer only.
 */
static inline void byte_fifo_in_prepare(struct byte_fifo *f,
                                        size_t off,
                                        const void *buf,
                                        size_t len)
{
    unsigned in = atomic_load_explicit(&f->in, memory_order_relaxed);

    __byte_fifo_copy_in(f, in + (unsigned) off, buf, len);
}

/**
 * byte_fifo_in_finish - hand written bytes to the consumer
 * @f: the FIFO
 * @n: how many bytes past in to publish
 *
 * Publishes at once the @n bytes from in, which byte_fifo_in_prepare() must
 * already have written. @n must be at most byte_fifo_room().
 *
 * Producer only.
 */
static inline void byte_fifo_in_finish(struct byte_fifo *f, size_t n)
{
    unsigned in = atomic_load_explicit(&f->in, memory_order_relaxed);

    atomic_store_explicit(&f->in, in + (unsigned) n, memory_order_release);
}

/**
 * byte_fifo_out_prepare - copy bytes out without consuming them
 * @f: the FIFO
 * @off: where to start, in bytes past out
 * @buf: where to copy them
 * @len: the most bytes @buf takes
 *
 * Consumer only.
 *
 * Return: the number of bytes copied, from 0 (none queued past @off) to @len.
 */
static inline size_t byte_fifo_out_prepare(const struct byte_fifo *f,
                                           size_t off,
                                           void *buf,
                                           size_t len)
{
    size_t fill = byte_fifo_len(f);
    unsigned out = atomic_load_explicit(&f->out, memory_order_relaxed);

    if (off >= fill)
        return 0;
    if (len > fill - off)
        len = fill - off;
    atomic_thread_fence(memory_order_acquire);
    __byte_fifo_copy_out(f, out + (unsigned) off, buf, len);
    return len;
}

/**
 * byte_fifo_out_finish - free the oldest bytes for the producer
 * @f: the FIFO
 * @n: how many bytes past out to free
 *
 * Frees at once the @n bytes from out, which byte_fifo_out_prepare() may have
 * copied. @n must be at most byte_fifo_len().
 *
 * Consumer only.
 */
static inline void byte_fifo_out_finish(struct byte_fifo *f, size_t n)
{
    unsigned out = atomic_load_explicit(&f->out, memory_order_relaxed);

    atomic_store_explicit(&f->out, out + (unsigned) n, memory_order_release);
}

/**
 * byte_fifo_skip - consume the oldest bytes without copying them
 * @f: the FIFO
 * @n: how many bytes to free for the producer
 *
 * Frees at most what is queued.
 *
 * Consumer only.
 *
 * Return: the number of bytes freed, from 0 to @n.
 */
static inline size_t byte_fifo_skip(struct byte_fifo *f, size_t n)
{
    size_t fill = byte_fifo_len(f);

    if (n > fill)
        n = fill;
    byte_fifo_out_finish(f, n);
    return n;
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
    size_t room = byte_fifo_room(f);
    size_t n = len < room ? len : room;

    byte_fifo_in_prepare(f, 0, buf, n);
    byte_fifo_in_finish(f, n);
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
    size_t n = byte_fifo_out_prepare(f, 0, buf, len);

    byte_fifo_out_finish(f, n);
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
