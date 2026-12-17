/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _MEMCLASS_H_
#define _MEMCLASS_H_

#ifndef __PLATFORM_H_INCLUDED
#include <sys/platform.h>
#endif

#include <limits.h>
#include <stdint.h>

/* Size of memory-class and partition quantities: always 64 bits */
#ifndef _MEMSIZE_T_
#define _MEMSIZE_T_ uint64_t
typedef _MEMSIZE_T_ memsize_t;
#endif

/* No maximum of its own: limits come from partitions higher up */
#define memsize_t_INFINITY ((_MEMSIZE_T_) ULLONG_MAX)

/* Read-only allocator limits of a memory class */
typedef struct memclass_limits_s {
    struct {
        struct {
            _MEMSIZE_T_ min; /* minimum size of an allocation unit */
            _MEMSIZE_T_ max; /* maximum size of an allocation unit */
        } size;
    } alloc;

} memclass_limits_t;

typedef struct memclass_attr_s {
    _MEMSIZE_T_ size;         /* the amount of available memory */
    memclass_limits_t limits; /* limits as defined above */
} memclass_attr_t;

#endif /* _MEMCLASS_H_ */
