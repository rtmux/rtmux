/*
 * Intrusive parentless AVL tree for fd-backed mapping server identities.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef FDMEM_INDEX_H
#define FDMEM_INDEX_H

#include <stddef.h>

/* Nodes are owned by their containing objects. All operations require external
 * exclusion and never allocate. The owner supplies a total ordering; callers
 * initialize the inserted/removed result to zero before each operation.
 */
struct fdmem_index_node {
    struct fdmem_index_node *left;
    struct fdmem_index_node *right;
    unsigned char height;
};

typedef int (*fdmem_index_compare_t)(const struct fdmem_index_node *,
                                     const struct fdmem_index_node *);
typedef int (*fdmem_index_key_compare_t)(const void *,
                                         const struct fdmem_index_node *);

/* The search comparator may compare a leading prefix of the total node
 * ordering; its comparison must remain monotone in that ordering.
 */
static inline const struct fdmem_index_node *fdmem_index_lookup(
    const struct fdmem_index_node *root,
    const void *key,
    fdmem_index_key_compare_t cmp,
    unsigned *steps)
{
    unsigned visited = 0;

    while (root) {
        int order = cmp(key, root);

        visited++;
        if (!order) {
            *steps = visited;
            return root;
        }
        root = order < 0 ? root->left : root->right;
    }
    *steps = visited;
    return NULL;
}

static inline int fdmem_index_has_key(const struct fdmem_index_node *root,
                                      const void *key,
                                      fdmem_index_key_compare_t cmp,
                                      unsigned *steps)
{
    return fdmem_index_lookup(root, key, cmp, steps) != NULL;
}

/* Return the first node in total-order order matching a prefix. This preserves
 * the fd-vector walk's lowest-fd selection even if identities are duplicated.
 */
static inline const struct fdmem_index_node *fdmem_index_first(
    const struct fdmem_index_node *root,
    const void *key,
    fdmem_index_key_compare_t cmp,
    unsigned *steps)
{
    const struct fdmem_index_node *first = NULL;
    unsigned visited = 0;

    while (root) {
        int order = cmp(key, root);

        visited++;
        if (order == 0)
            first = root;
        root = order <= 0 ? root->left : root->right;
    }
    *steps = visited;
    return first;
}

static inline unsigned fdmem_index_height(const struct fdmem_index_node *node)
{
    return node ? node->height : 0;
}

static inline void fdmem_index_fix_height(struct fdmem_index_node *node)
{
    unsigned left = fdmem_index_height(node->left);
    unsigned right = fdmem_index_height(node->right);

    node->height = (unsigned char) (1 + (left > right ? left : right));
}

static inline struct fdmem_index_node *fdmem_index_rotate_right(
    struct fdmem_index_node *node)
{
    struct fdmem_index_node *left = node->left;

    node->left = left->right;
    left->right = node;
    fdmem_index_fix_height(node);
    fdmem_index_fix_height(left);
    return left;
}

static inline struct fdmem_index_node *fdmem_index_rotate_left(
    struct fdmem_index_node *node)
{
    struct fdmem_index_node *right = node->right;

    node->right = right->left;
    right->left = node;
    fdmem_index_fix_height(node);
    fdmem_index_fix_height(right);
    return right;
}

static inline struct fdmem_index_node *fdmem_index_balance(
    struct fdmem_index_node *node)
{
    int balance;

    fdmem_index_fix_height(node);
    balance = (int) fdmem_index_height(node->left) -
              (int) fdmem_index_height(node->right);
    if (balance > 1) {
        if (fdmem_index_height(node->left->left) <
            fdmem_index_height(node->left->right))
            node->left = fdmem_index_rotate_left(node->left);
        return fdmem_index_rotate_right(node);
    }
    if (balance < -1) {
        if (fdmem_index_height(node->right->right) <
            fdmem_index_height(node->right->left))
            node->right = fdmem_index_rotate_right(node->right);
        return fdmem_index_rotate_left(node);
    }
    return node;
}

static inline struct fdmem_index_node *fdmem_index_insert(
    struct fdmem_index_node *root,
    struct fdmem_index_node *node,
    fdmem_index_compare_t cmp,
    int *inserted)
{
    int order;

    if (!root) {
        node->left = node->right = NULL;
        node->height = 1;
        *inserted = 1;
        return node;
    }
    order = cmp(node, root);
    if (order < 0)
        root->left = fdmem_index_insert(root->left, node, cmp, inserted);
    else if (order > 0)
        root->right = fdmem_index_insert(root->right, node, cmp, inserted);
    else
        return root;
    return fdmem_index_balance(root);
}

static inline struct fdmem_index_node *fdmem_index_pop_min(
    struct fdmem_index_node *root,
    struct fdmem_index_node **min)
{
    if (!root->left) {
        *min = root;
        return root->right;
    }
    root->left = fdmem_index_pop_min(root->left, min);
    return fdmem_index_balance(root);
}

/* Remove the node with an equal total-order key. Callers must keep keys unique;
 * the query node need not be the same pointer as the node in the tree.
 */
static inline struct fdmem_index_node *fdmem_index_remove(
    struct fdmem_index_node *root,
    const struct fdmem_index_node *node,
    fdmem_index_compare_t cmp,
    int *removed)
{
    int order;

    if (!root)
        return NULL;
    order = cmp(node, root);
    if (order < 0)
        root->left = fdmem_index_remove(root->left, node, cmp, removed);
    else if (order > 0)
        root->right = fdmem_index_remove(root->right, node, cmp, removed);
    else {
        struct fdmem_index_node *replacement;

        *removed = 1;
        if (!root->left)
            return root->right;
        if (!root->right)
            return root->left;
        root->right = fdmem_index_pop_min(root->right, &replacement);
        replacement->left = root->left;
        replacement->right = root->right;
        root = replacement;
    }
    return fdmem_index_balance(root);
}

#endif
