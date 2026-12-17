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

/* Bytes a copy of the queried object may take (a channel: its channel_t). */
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
            /* No lock orders this against slot publication, so the type may not
             * be set yet: take the smaller.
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


/* Find an object for query_object and copy at most min(objsize, its size) into
 * objbuf. An interrupt attachment is a whole struct interrupt_query_entry or
 * nothing: a smaller buffer gets *err = ERANGE and NULL, so the caller can tell
 * it from the end of the list.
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
                /* subtype indexes the 4-entry vec_offset[] */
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

            /* procfs layout; event zeroed when the attachment has none */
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
