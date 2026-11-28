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


void *nano_query(unsigned type,
                 unsigned index1,
                 int subtype,
                 unsigned index2,
                 unsigned *next,
                 void *objbuf,
                 size_t objsize)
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
            int has_event = 0;

            obj = interrupt_query_snapshot(index1, next ? &found : NULL,
                                           objbuf ? &snap : NULL, &has_event);
            if (obj && next)
                *next = found;
            if (obj && objbuf) {
                struct interrupt_query_entry *iqep = objbuf;

                /* The kernel object fills iqep->info; procfs reads the extra
                 * user-visible fields (pid, tid, vector, event).
                 */
                memcpy(&iqep->info, &snap.info, sizeof(snap.info));
                iqep->event = snap.event; /* zeroed when it has none */
                iqep->pid = snap.pid;
                iqep->tid = snap.tid;
                iqep->vector = snap.vector;
            }
            return obj;
        }
        default:
            obj = vector_search(vecp, index1, next);
            break;
        }

        if (obj && objbuf) {
            memcpy(objbuf, obj, objsize);
        }

        return obj;
    }

    return NULL;
}
