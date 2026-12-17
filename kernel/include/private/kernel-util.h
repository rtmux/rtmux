/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * kernel-util.h — the kernel utility subset roottask shares (souls, vectors,
 * small helpers). Roottask must not include decls.h, whose kernel object types
 * are incomplete in U-mode. Only pure helpers without kernel-pointer arguments
 * belong here; anything touching kernel state goes through a kernel extension.
 */

#ifndef _SYS_RTMUX_KERLIB_H
#define _SYS_RTMUX_KERLIB_H

#include <stddef.h>
#include <stdint.h>

/* Bodies in objects.h; process_t is deliberately not declared. */
struct soul_entry;
struct vector_entry;

typedef struct soul_entry soul_t;
typedef struct vector_entry vector_t;

/* Souls (object pool allocator) — roottask owns only roottask-private souls. */
extern void *object_alloc(soul_t *soulp);
extern void object_free(soul_t *soulp, void *ptr);

/* Vectors, for roottask's own tables */
extern void *vector_lookup(vector_t *vec, unsigned id);
extern int vector_add(vector_t *vec, void *object, unsigned index);
extern void *vector_rem(vector_t *vec, unsigned index);
extern void vector_free(vector_t *vec);

/* Iterate the syspage asinfo entries */
struct asinfo_entry;
extern int walk_asinfo(const char *name,
                       int (*func)(struct asinfo_entry *, char *, void *),
                       void *data);

/* STRLCPY: strlcpy() without a return value; truncation is reported unless
 * NDEBUG.
 */

#include <string.h>

/* roottask's root-log.h redefines STR_OVERFLOW on top of root_warn. */
#ifndef STR_OVERFLOW
#ifndef NDEBUG
extern int kprintf(const char *fmt, ...);
#define STR_OVERFLOW(f, line, s, d, l)                          \
    kprintf(                                                    \
        "%s:%u - strncpy overflow, src truncated to %d bytes\n" \
        "\tsrc - '%s'\n\tdst - '%s'\n",                         \
        (f), (line), (l) - 1, (s), (d))
#else
#define STR_OVERFLOW(f, line, s, d, l)
#endif
#endif

#ifndef CRASHCHECK
#define CRASHCHECK(cond)                                                     \
    do {                                                                     \
        if (cond) {                                                          \
            extern void crash_halt(const char *fmt, ...);                    \
            crash_halt("CRASHCHECK: " __FILE__ ":%d %s\n", __LINE__, #cond); \
        }                                                                    \
    } while (0)
#endif

#ifndef STRINGIZE
#define _RTMUX_STRINGIZE_(x) #x
#define STRINGIZE(x) _RTMUX_STRINGIZE_(x)
#endif

#define STRLCPY(d, s, l)                                                     \
    ({                                                                       \
        CRASHCHECK((size_t) (l) > 4096);                                     \
        if (!memccpy((d), (s), '\0', (l))) {                                 \
            (d)[((l) > 0) ? (l) - 1 : (l)] = '\0';                           \
            STR_OVERFLOW(STRINGIZE(__BASE_FILE__), __LINE__, (s), (d), (l)); \
        }                                                                    \
    })

#endif /* _SYS_RTMUX_KERLIB_H */
