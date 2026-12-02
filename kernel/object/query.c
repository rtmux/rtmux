/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/globals.h>

static const unsigned vec_offset[] = {
    offsetof(process_t, chancons),
    offsetof(process_t, fdcons),
    offsetof(process_t, threads),
    offsetof(process_t, timers),
};

/* The size of an object a query of type and subtype finds: as many bytes as a
 * copy of it may take. A channel with more state past its channel_t gives only
 * the channel_t.
 */
static size_t query_object_size(unsigned type, int subtype)
{
    switch (type) {
    case _QUERY_SOULS:
        return sizeof(soul_t);
    case _QUERY_PROCESS:
        switch (subtype) {
        case _QUERY_PROCESS_VECTOR:
            return sizeof(process_t);
        case _QUERY_PROCESS_CHANCONS:
            /* Channels and server connections: no lock orders this read against
             * the publication of a slot, so its type may not be set yet. Take
             * the smaller.
             */
            return sizeof(connect_t) < sizeof(channel_t) ? sizeof(connect_t)
                                                         : sizeof(channel_t);
        case _QUERY_PROCESS_FDCONS:
            return sizeof(connect_t);
        case _QUERY_PROCESS_THREADS:
            return sizeof(thread_t);
        case _QUERY_PROCESS_TIMERS:
            return sizeof(ktimer_t);
        default:
            return 0;
        }
    case _QUERY_VTHREAD:
        return SIZEOF_VTHREAD;    /* the part of thread_t a vthread soul has */
    case _QUERY_MEMORY_PARTITION: /* query_vector slot 4: global channels */
        return sizeof(global_channel_t);
    default:
        return 0;
    }
}


/* Find a kernel object for query_object, and copy it into objbuf if one is
 * given, at most objsize bytes and never more than the object has. An interrupt
 * attachment is copied as a whole snapshot (struct interrupt_query_entry): for
 * a buffer smaller than that, *err is set to ERANGE and NULL returned, so the
 * caller tells it from the end of the list.
 */
void *nano_query(unsigned type,
                 unsigned index1,
                 int subtype,
                 unsigned index2,
                 unsigned *next,
                 void *objbuf,
                 size_t objsize,
                 int *err)
{
    vector_t *vecp;
    void *obj;
    process_t *prp;

    if ((vecp = vector_search(&query_vector, type, 0))) {
        switch (type) {
        case _QUERY_PROCESS:
            if (subtype == _QUERY_PROCESS_VECTOR) {
                while (
                    (obj = prp = vector_search(vecp, PINDEX(index1), next))) {
                    if (next) {
                        if (PINDEX(prp->pid) == *next) {
                            break;
                        }
                        index1 = *next + 1;
                    } else {
                        if (prp->pid != index1) {
                            obj = 0;
                        }
                        break;
                    }
                }
            } else if (subtype >= _QUERY_PROCESS_CHANCONS &&
                       subtype <= _QUERY_PROCESS_TIMERS &&
                       (obj = prp = vector_search(vecp, PINDEX(index1), 0)) &&
                       (prp->pid == index1) && (index1 != 0)) {
                /* subtype indexes vec_offset[]; reject any value (e.g. the
                 * slot-less _QUERY_PROCESS_SYNCS, or an out-of-range one) that
                 * would read past the 4-entry table.
                 */
                obj = vector_search(
                    (vector_t
                         *) ((uintptr_t) prp +
                             vec_offset[subtype - _QUERY_PROCESS_CHANCONS]),
                    index2, next);
            } else {
                obj = NULL;
            }
            break;
        case _QUERY_INTERRUPT: {
            struct interrupt_query_entry snap;
            unsigned found = 0;

            obj = interrupt_query_snapshot(index1, next ? &found : NULL,
                                           objbuf ? &snap : NULL);
            if (obj && next)
                *next = found;

            /* The snapshot is in the layout procfs reads; its event is zeroed
             * when the attachment has none. A buffer too small for it gets
             * nothing, rather than a write past its end, and an error.
             */
            if (obj && objbuf) {
                if (objsize < sizeof(snap)) {
                    *err = ERANGE;
                    return NULL;
                }
                memcpy(objbuf, &snap, sizeof(snap));
            }
            return obj;
        }
        default:
            obj = vector_search(vecp, index1, next);
            break;
        }

        if (obj && objbuf) {
            size_t size = query_object_size(type, subtype);

            memcpy(objbuf, obj, objsize < size ? objsize : size);
        }

        return obj;
    }

    return NULL;
}
