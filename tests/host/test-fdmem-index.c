/* Exercise the actual parentless AVL implementation, including the largest
 * roottask vector and adversarial insertion/removal orders.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fdmem-index.h"
#include "fdmem-key.h"
#include "vector-limit.h"

#ifdef NDEBUG
#error "fdmem-index tests require assertions"
#endif

/* Changing the production limit requires reviewing the 22-node AVL evidence. */
_Static_assert(ROOTTASK_VECTOR_MAX == 65534U,
               "review fdmem AVL height evidence for changed vector limit");
enum { MAX_OBJECTS = ROOTTASK_VECTOR_MAX, MAX_DEPTH = 32 };

struct entry {
    struct fdmem_index_node node;
    uint32_t nd;
    int32_t pid, chid, fd;
    uint32_t dev;
    uint64_t ino;
    int64_t mtime, size;
};

static const struct entry *entry_of(const struct fdmem_index_node *node)
{
    return (const struct entry *) ((const char *) node - offsetof(struct entry, node));
}

static struct fdmem_key entry_key(const struct entry *entry)
{
    return (struct fdmem_key) {.nd = entry->nd, .pid = entry->pid, .chid = entry->chid,
                               .dev = entry->dev, .ino = entry->ino,
                               .mtime = entry->mtime, .size = entry->size};
}

static int compare(const struct fdmem_index_node *a, const struct fdmem_index_node *b)
{
    const struct entry *x = entry_of(a), *y = entry_of(b);
    const struct fdmem_key left = entry_key(x), right = entry_key(y);

    return fdmem_key_node_cmp(&left, x->fd, &right, y->fd);
}

static unsigned validate(const struct fdmem_index_node *node,
                         const struct fdmem_index_node *low,
                         const struct fdmem_index_node *high, unsigned *count)
{
    unsigned l, r;

    if (!node)
        return 0;
    assert((!low || compare(low, node) < 0) && (!high || compare(node, high) < 0));
    l = validate(node->left, low, node, count);
    r = validate(node->right, node, high, count);
    assert(l <= r + 1 && r <= l + 1);
    assert(node->height == 1 + (l > r ? l : r));
    (*count)++;
    return node->height;
}

static void check_tree(const struct fdmem_index_node *root, unsigned expected)
{
    unsigned count = 0;
    unsigned height = validate(root, NULL, NULL, &count);

    assert(count == expected && height <= MAX_DEPTH);
}

static int compare_key(const void *key, const struct fdmem_index_node *node)
{
    return compare(&((const struct entry *) key)->node, node);
}

static int compare_server(const void *key, const struct fdmem_index_node *node)
{
    const struct entry *x = key, *y = entry_of(node);
    const struct fdmem_key left = entry_key(x), right = entry_key(y);

    return fdmem_key_server_cmp(&left, &right);
}

static int compare_identity(const void *key, const struct fdmem_index_node *node)
{
    const struct entry *x = key, *y = entry_of(node);
    const struct fdmem_key left = entry_key(x), right = entry_key(y);

    return fdmem_key_identity_cmp(&left, &right);
}

/* Construct the sparsest AVL tree of this height independently of insertion.
 * Keeping its taller child on the left makes the minimum key a deepest leaf.
 */
static struct fdmem_index_node *minimum_avl(struct entry *entries, unsigned height,
                                            unsigned *next)
{
    struct fdmem_index_node *left, *node;
    unsigned index;

    if (!height)
        return NULL;
    left = minimum_avl(entries, height - 1, next);
    index = (*next)++;
    node = &entries[index].node;
    node->left = left;
    node->right = minimum_avl(entries, height > 1 ? height - 2 : 0, next);
    node->height = (unsigned char) height;
    return node;
}

static void test_maximum_avl_height(void)
{
    struct entry *entries = calloc(MAX_OBJECTS, sizeof *entries);
    struct fdmem_index_node *root;
    struct entry absent = {0};
    unsigned count = 0, steps = 0;

    assert(entries);
    root = minimum_avl(entries, 22, &count);
    assert(count == 46367 && count <= MAX_OBJECTS);
    for (unsigned i = 0; i < count; i++) {
        entries[i].nd = i + 1;
        entries[i].fd = (int32_t) i;
    }
    check_tree(root, count);
    assert(!fdmem_index_lookup(root, &absent, compare_server, &steps));
    assert(steps == 22);
    assert(!fdmem_index_lookup(root, &absent, compare_identity, &steps));
    assert(steps == 22);
    assert(!fdmem_index_first(root, &absent, compare_identity, &steps));
    assert(steps == 22);
    /* Equal identities exercise the lowest-fd prefix search to the same leaf. */
    for (unsigned i = 0; i < count; i++)
        entries[i].nd = 0;
    check_tree(root, count);
    assert(fdmem_index_first(root, &absent, compare_identity, &steps) ==
           &entries[0].node);
    assert(steps == 22);
    /* A height-23 AVL requires N(22) + N(21) + 1 = 75024 nodes. */
    assert(46367U + 28656U + 1U > MAX_OBJECTS);
    free(entries);
}

/* Independent lexicographic oracle, not the comparator implementation under
 * test. prefixes: 3 fields for server, 7 for identity, 8 including fd. */
static int reference_compare(const struct entry *a, const struct entry *b, unsigned fields)
{
#define REF(field, index) do { \
    if (fields > (index) && a->field != b->field) \
        return a->field < b->field ? -1 : 1; \
} while (0)
    REF(nd, 0);
    REF(pid, 1);
    REF(chid, 2);
    REF(dev, 3);
    REF(ino, 4);
    REF(mtime, 5);
    REF(size, 6);
    REF(fd, 7);
#undef REF
    return 0;
}

static void test_key_order(void)
{
    struct entry entries[24] = {0};
    unsigned n = 1;

    entries[n++].nd = UINT32_MAX;
    entries[n++].pid = INT32_MIN;
    entries[n++].pid = INT32_MAX;
    entries[n++].chid = INT32_MIN;
    entries[n++].chid = INT32_MAX;
    entries[n++].dev = UINT32_MAX;
    entries[n++].ino = UINT64_MAX;
    entries[n++].ino = UINT64_C(1) << 40;
    entries[n++].mtime = INT64_MIN;
    entries[n++].mtime = INT64_MAX;
    entries[n++].size = INT64_MIN;
    entries[n++].size = INT64_MAX;
    entries[n++].fd = INT32_MIN;
    entries[n++].fd = INT32_MAX;
    /* Opposing fields verify that the earlier field wins lexicographically. */
    entries[n].nd = 1; entries[n++].pid = INT32_MIN;
    entries[n].pid = 1; entries[n++].chid = INT32_MIN;
    entries[n].dev = 1; entries[n++].ino = 0;
    entries[n].ino = 1; entries[n++].mtime = INT64_MIN;
    entries[n].mtime = 1; entries[n++].size = INT64_MIN;
    entries[n].size = 1; entries[n++].fd = INT32_MIN;
    assert(n <= sizeof entries / sizeof entries[0]);
    for (unsigned i = 0; i < n; i++) {
        for (unsigned j = 0; j < n; j++) {
            assert(compare_server(&entries[i], &entries[j].node) ==
                   reference_compare(&entries[i], &entries[j], 3));
            assert(compare_identity(&entries[i], &entries[j].node) ==
                   reference_compare(&entries[i], &entries[j], 7));
            assert(compare(&entries[i].node, &entries[j].node) ==
                   reference_compare(&entries[i], &entries[j], 8));
        }
    }
}


static uint32_t random_word(uint32_t *state)
{
    *state ^= *state << 13;
    *state ^= *state >> 17;
    *state ^= *state << 5;
    return *state;
}

static void run_order(struct entry *entries, unsigned *order, unsigned n)
{
    struct fdmem_index_node *root = NULL;
    unsigned max_steps = 0;

    for (unsigned i = 0; i < n; i++) {
        int inserted = 0;

        root = fdmem_index_insert(root, &entries[order[i]].node, compare, &inserted);
        assert(inserted);
        if ((i & 4095U) == 0 || i + 1 == n)
            check_tree(root, i + 1);
    }
    {
        struct entry duplicate = entries[order[0]];
        int inserted = 0;

        root = fdmem_index_insert(root, &duplicate.node, compare, &inserted);
        assert(!inserted);
        check_tree(root, n);
    }
    {
        struct entry absent = {.nd = UINT32_MAX, .pid = -1, .chid = -2, .fd = -1};
        int removed = 0;
        unsigned steps = 0;

        assert(!fdmem_index_has_key(root, &absent, compare_key, &steps));
        assert(steps <= MAX_DEPTH);
        root = fdmem_index_remove(root, &absent.node, compare, &removed);
        assert(!removed);
        check_tree(root, n);
    }
    if (compare_identity(&entries[0], &entries[n - 1].node) == 0) {
        unsigned steps = 0;

        assert(fdmem_index_first(root, &entries[0], compare_identity, &steps) ==
               &entries[0].node);
        assert(steps <= MAX_DEPTH);
    }
    for (unsigned i = 0; i < n; i++) {
        unsigned steps = 0;
        const struct fdmem_index_node *found;

        found = fdmem_index_lookup(root, &entries[i], compare_key, &steps);
        assert(found == &entries[i].node);
        assert(steps && steps <= MAX_DEPTH);
        if (steps > max_steps)
            max_steps = steps;
        found = fdmem_index_lookup(root, &entries[i], compare_server, &steps);
        assert(found && compare_server(&entries[i], found) == 0);
        assert(steps && steps <= MAX_DEPTH);
        found = fdmem_index_lookup(root, &entries[i], compare_identity, &steps);
        assert(found && compare_identity(&entries[i], found) == 0);
        assert(steps && steps <= MAX_DEPTH);
    }
    /* Remove in a different deterministic order from insertion. */
    {
        uint32_t state = 0x13579bdfU;

        for (unsigned i = n - 1; i > 0; i--) {
            unsigned j = random_word(&state) % (i + 1);
            unsigned tmp = order[i];

            order[i] = order[j];
            order[j] = tmp;
        }
    }
    for (unsigned i = 0; i < n; i++) {
        int removed = 0;

        root = fdmem_index_remove(root, &entries[order[i]].node, compare, &removed);
        assert(removed);
        if ((i & 4095U) == 0 || i + 1 == n)
            check_tree(root, n - i - 1);
    }
    assert(!root);
    printf("fdmem-index: nodes=%u max_lookup_steps=%u bound=%u\n", n, max_steps, MAX_DEPTH);
}

static void test_mixed_prefixes(void)
{
    struct entry entries[18] = {0};
    struct fdmem_index_node *root = NULL;
    unsigned steps;

    for (unsigned i = 0; i < 18; i++) {
        unsigned server = i / 6, identity = (i / 2) % 3;
        int inserted = 0;

        entries[i].nd = server + 10;
        entries[i].pid = (int32_t) server - 2;
        entries[i].chid = (int32_t) server - 3;
        entries[i].dev = 0x80000000U + identity;
        entries[i].ino = (uint64_t) (identity + 1) << 40;
        entries[i].mtime = (int64_t) identity - 2;
        entries[i].size = (int64_t) (identity + 1) << 40;
        entries[i].fd = (int32_t) i;
        root = fdmem_index_insert(root, &entries[i].node, compare, &inserted);
        assert(inserted);
        check_tree(root, i + 1);
    }
    for (unsigned i = 0; i < 18; i++) {
        struct entry absent = entries[i];
        const struct fdmem_index_node *found;
        int removed = 0, inserted = 0;

        found = fdmem_index_lookup(root, &entries[i], compare_identity, &steps);
        assert(found && compare_identity(&entries[i], found) == 0);
        found = fdmem_index_first(root, &entries[i], compare_identity, &steps);
        assert(found == &entries[i & ~1U].node);
        found = fdmem_index_lookup(root, &entries[i], compare_server, &steps);
        assert(found && compare_server(&entries[i], found) == 0);
        absent.ino++;
        assert(!fdmem_index_has_key(root, &absent, compare_identity, &steps));
        absent = entries[i];
        absent.nd = 20;
        assert(!fdmem_index_has_key(root, &absent, compare_server, &steps));
        root = fdmem_index_remove(root, &entries[i].node, compare, &removed);
        assert(removed);
        assert(!fdmem_index_has_key(root, &entries[i], compare_key, &steps));
        check_tree(root, 17);
        root = fdmem_index_insert(root, &entries[i].node, compare, &inserted);
        assert(inserted);
        check_tree(root, 18);
    }
}

static void test_first_identity(void)
{
    static const unsigned permutations[6][3] = {
        {0, 1, 2}, {0, 2, 1}, {1, 0, 2},
        {1, 2, 0}, {2, 0, 1}, {2, 1, 0},
    };
    static const int fds[3] = {9, 3, 7};

    for (unsigned p = 0; p < 6; p++) {
        struct entry entries[3] = {0};
        struct fdmem_index_node *root = NULL;
        unsigned steps;

        for (unsigned i = 0; i < 3; i++) {
            unsigned n = permutations[p][i];
            int inserted = 0;

            entries[n].ino = 1;
            entries[n].fd = fds[n];
            root = fdmem_index_insert(root, &entries[n].node, compare, &inserted);
            assert(inserted);
        }
        assert(fdmem_index_first(root, &entries[0], compare_identity, &steps) ==
               &entries[1].node);
        assert(steps <= MAX_DEPTH);
        {
            int removed = 0;

            root = fdmem_index_remove(root, &entries[1].node, compare, &removed);
            assert(removed);
            assert(fdmem_index_first(root, &entries[0], compare_identity, &steps) ==
                   &entries[2].node);
        }
        {
            int removed = 0;

            root = fdmem_index_remove(root, &entries[2].node, compare, &removed);
            assert(removed);
            assert(fdmem_index_first(root, &entries[0], compare_identity, &steps) ==
                   &entries[0].node);
        }
    }
}

static void test_equal_key_removal(void)
{
    struct entry entries[15] = {0};
    struct entry same_key;
    struct fdmem_index_node *root = NULL;
    const struct fdmem_index_node *target;
    unsigned steps;
    int removed = 0;

    for (unsigned i = 0; i < 15; i++) {
        int inserted = 0;

        entries[i].ino = 1;
        entries[i].fd = (int32_t) i;
        root = fdmem_index_insert(root, &entries[i].node, compare, &inserted);
        assert(inserted);
    }
    /* A non-root query with two children exercises the successor splice. */
    target = root->left;
    assert(target && target->left && target->right);
    same_key = *entry_of(target);
    same_key.node.left = same_key.node.right = (struct fdmem_index_node *) (uintptr_t) 1;
    root = fdmem_index_remove(root, &same_key.node, compare, &removed);
    assert(removed);
    check_tree(root, 14);
    assert(!fdmem_index_lookup(root, &same_key, compare_key, &steps));
}

/* Model cache churn, where insertions and removals alternate rather than
 * happening in two batches. Validate the tree and an independent presence
 * map after every mutation, including duplicate inserts and absent removes. */
static void test_interleaved_churn(void)
{
    enum { ENTRIES = 192, OPERATIONS = 12000 };
    struct entry entries[ENTRIES] = {0};
    unsigned char present[ENTRIES] = {0};
    struct fdmem_index_node *root = NULL;
    uint32_t state = 0xc7012e95U;
    unsigned count = 0;
    unsigned inserts = 0, removes = 0, duplicates = 0, absent = 0, two_children = 0;

    for (unsigned i = 0; i < ENTRIES; i++) {
        unsigned group = i / 4;

        entries[i].nd = group % 5;
        entries[i].pid = (int32_t) (group % 11) - 5;
        entries[i].chid = (int32_t) (group % 7) - 3;
        entries[i].dev = group % 3;
        entries[i].ino = (uint64_t) ((group % 17) + 1) << 33;
        entries[i].mtime = (int64_t) (group % 9) - 4;
        entries[i].size = (int64_t) (group % 13) << 34;
        entries[i].fd = (int32_t) i;
    }
    for (unsigned op = 0; op < OPERATIONS; op++) {
        unsigned i = random_word(&state) % ENTRIES;
        int changed = 0;

        if (random_word(&state) & 1U) {
            root = fdmem_index_insert(root, &entries[i].node, compare, &changed);
            assert(changed == !present[i]);
            if (changed) {
                present[i] = 1;
                count++;
                inserts++;
            } else {
                duplicates++;
            }
        } else {
            if (present[i] && entries[i].node.left && entries[i].node.right)
                two_children++;
            root = fdmem_index_remove(root, &entries[i].node, compare, &changed);
            assert(changed == !!present[i]);
            if (changed) {
                present[i] = 0;
                count--;
                removes++;
                /* Reinsertion must initialize all links and height. */
                entries[i].node.left = entries[i].node.right =
                    (struct fdmem_index_node *) (uintptr_t) 1;
                entries[i].node.height = 255;
            } else {
                absent++;
            }
        }
        check_tree(root, count);
        for (unsigned j = 0; j < ENTRIES; j++) {
            unsigned steps = 0;
            const struct fdmem_index_node *found =
                fdmem_index_lookup(root, &entries[j], compare_key, &steps);

            assert(found == (present[j] ? &entries[j].node : NULL));
            assert(steps <= MAX_DEPTH);
        }
        /* Prefix searches may return any matching entry. Independently
         * determine whether at least one member of each prefix exists. */
        if (op % 97U == 0) {
            for (unsigned j = 0; j < ENTRIES; j++) {
                int have_server = 0, have_identity = 0;
                const struct fdmem_index_node *lowest = NULL;
                unsigned steps = 0;
                const struct fdmem_index_node *found;

                for (unsigned k = 0; k < ENTRIES; k++) {
                    if (!present[k])
                        continue;
                    have_server |= reference_compare(&entries[j], &entries[k], 3) == 0;
                    have_identity |= reference_compare(&entries[j], &entries[k], 7) == 0;
                    if (reference_compare(&entries[j], &entries[k], 7) == 0 &&
                        (!lowest || entries[k].fd < entry_of(lowest)->fd))
                        lowest = &entries[k].node;
                }
                found = fdmem_index_lookup(root, &entries[j], compare_server, &steps);
                assert(!!found == have_server);
                assert(!found || compare_server(&entries[j], found) == 0);
                assert(steps <= MAX_DEPTH);
                found = fdmem_index_lookup(root, &entries[j], compare_identity, &steps);
                assert(!!found == have_identity);
                assert(!found || compare_identity(&entries[j], found) == 0);
                assert(steps <= MAX_DEPTH);
                found = fdmem_index_first(root, &entries[j], compare_identity, &steps);
                assert(found == lowest);
                assert(steps <= MAX_DEPTH);
            }
        }
    }
    assert(inserts && removes && duplicates && absent && two_children);
    for (unsigned i = 0; i < ENTRIES; i++) {
        int removed = 0;

        if (!present[i])
            continue;
        root = fdmem_index_remove(root, &entries[i].node, compare, &removed);
        assert(removed);
        check_tree(root, --count);
    }
    assert(!root && count == 0);
}

int main(int argc, char **argv)
{
    struct entry *entries;
    unsigned *order;
    uint32_t state = 0x9e3779b9U;

    if (argc == 2 && !strcmp(argv[1], "--key-only")) {
        test_key_order();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--identity-only")) {
        test_mixed_prefixes();
        test_first_identity();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--churn-only")) {
        test_mixed_prefixes();
        test_first_identity();
        test_equal_key_removal();
        test_interleaved_churn();
        return 0;
    }
    assert(argc == 1);
    entries = calloc(MAX_OBJECTS, sizeof *entries);
    order = malloc(MAX_OBJECTS * sizeof *order);
    assert(entries && order);
    test_key_order();
    test_mixed_prefixes();
    test_first_identity();
    test_equal_key_removal();
    test_interleaved_churn();
    test_maximum_avl_height();
    /* All entries share a server prefix; ascending fd order forces rotations. */
    for (unsigned i = 0; i < MAX_OBJECTS; i++) {
        entries[i].nd = UINT32_MAX;
        entries[i].pid = -1;
        entries[i].chid = -2;
        entries[i].ino = 1;
        entries[i].fd = (int32_t) i;
        order[i] = i;
    }
    run_order(entries, order, MAX_OBJECTS);
    for (unsigned i = 0; i < MAX_OBJECTS; i++)
        order[i] = MAX_OBJECTS - 1 - i;
    run_order(entries, order, MAX_OBJECTS);
    for (unsigned i = MAX_OBJECTS - 1; i > 0; i--) {
        unsigned j = random_word(&state) % (i + 1);
        unsigned tmp = order[i];
        uint64_t high, low;

        order[i] = order[j];
        order[j] = tmp;
        entries[i].nd = random_word(&state);
        entries[i].pid = (int32_t) random_word(&state);
        entries[i].chid = (int32_t) random_word(&state);
        entries[i].dev = random_word(&state);
        high = random_word(&state);
        low = random_word(&state);
        entries[i].ino = (high << 32) | low;
        high = random_word(&state);
        low = random_word(&state);
        entries[i].mtime = (int64_t) ((high << 32) | low);
        high = random_word(&state);
        low = random_word(&state);
        entries[i].size = (int64_t) ((high << 32) | low);
    }
    run_order(entries, order, MAX_OBJECTS);
    free(order);
    free(entries);
    puts("fdmem-index: OK");
    return 0;
}
