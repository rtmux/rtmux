/*
 * Ordering for immutable file-backed mapping identities.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef FDMEM_KEY_H
#define FDMEM_KEY_H

#include <stdint.h>

/* Fixed widths match RTMux's LP64 ABI; production asserts each source type. */
struct fdmem_key {
    uint32_t nd;
    int32_t pid;
    int32_t chid;
    uint32_t dev;
    uint64_t ino;
    int64_t mtime;
    int64_t size;
};

#define FDMEM_KEY_CMP(field)                            \
    do {                                                \
        if (left->field != right->field)                \
            return left->field < right->field ? -1 : 1; \
    } while (0)

static inline int fdmem_key_server_cmp(const struct fdmem_key *left,
                                       const struct fdmem_key *right)
{
    FDMEM_KEY_CMP(nd);
    FDMEM_KEY_CMP(pid);
    FDMEM_KEY_CMP(chid);
    return 0;
}

static inline int fdmem_key_identity_cmp(const struct fdmem_key *left,
                                         const struct fdmem_key *right)
{
    int order = fdmem_key_server_cmp(left, right);

    if (order)
        return order;
    FDMEM_KEY_CMP(dev);
    FDMEM_KEY_CMP(ino);
    FDMEM_KEY_CMP(mtime);
    FDMEM_KEY_CMP(size);
#undef FDMEM_KEY_CMP
    return 0;
}

static inline int fdmem_key_node_cmp(const struct fdmem_key *left,
                                     int32_t left_fd,
                                     const struct fdmem_key *right,
                                     int32_t right_fd)
{
    int order = fdmem_key_identity_cmp(left, right);

    if (order)
        return order;
    return (left_fd > right_fd) - (left_fd < right_fd);
}

#endif
