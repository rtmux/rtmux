#!/bin/sh
# Confirm the gate rejects index and key-ordering mutations.
# SPDX-License-Identifier: Apache-2.0
set -eu

root=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
tmp=$(mktemp -d "${TMPDIR:-/tmp}/fdmem-index-mutation.XXXXXX")
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
ulimit -c 0
if [ "$#" -eq 0 ]; then
    set -- cc
fi
cp "$root/servers/roottask/include/fdmem-index.h" "$tmp/fdmem-index.h"
cp "$root/servers/roottask/include/fdmem-key.h" "$tmp/fdmem-key.h"
cp "$root/servers/roottask/include/vector-limit.h" "$tmp/vector-limit.h"
"$@" -std=c11 -O2 -I"$tmp" "$root/tests/host/test-fdmem-index.c" -o "$tmp/test"
# Only the modes the mutants run: the host gate runs the full test itself.
for test_arg in --churn-only --identity-only --key-only; do
    if ! "$tmp/test" $test_arg >"$tmp/result" 2>&1; then
        echo "fdmem-index mutation: unmodified $test_arg baseline failed" >&2
        cat "$tmp/result" >&2
        exit 1
    fi
done
# Change only the production limit, without updating the evidence fixture.
# It must fail for the explicit drift assertion, not an unrelated compiler error.
"${PYTHON:-python3}" - "$tmp/vector-limit.h" <<'PY'
import pathlib
import sys

p = pathlib.Path(sys.argv[1])
s = p.read_text()
old = '#define ROOTTASK_VECTOR_MAX (0xffffU - 1U)'
assert s.count(old) == 1
p.write_text(s.replace(old, '#define ROOTTASK_VECTOR_MAX (0xffffU - 2U)'))
PY
if "$@" -std=c11 -O2 -I"$tmp" "$root/tests/host/test-fdmem-index.c" -o "$tmp/test" >"$tmp/limit-result" 2>&1; then
    echo "fdmem-index mutation: vector limit drift was accepted" >&2
    exit 1
fi
if ! grep -Fq 'review fdmem AVL height evidence for changed vector limit' "$tmp/limit-result"; then
    echo "fdmem-index mutation: vector limit failed for an unexpected reason" >&2
    cat "$tmp/limit-result" >&2
    exit 1
fi
echo "fdmem-index mutation: detected vector limit drift"
cp "$root/servers/roottask/include/vector-limit.h" "$tmp/vector-limit.h"
for mutant in balance balance_right no_left_double no_right_double bad_height \
              bad_pop_min bad_splice duplicate_insert remove_left remove_right \
              remove_no_flag remove_no_balance pop_no_balance lookup_reverse remove_pointer \
              first identity_order server_order missing_nd missing_pid \
              missing_chid missing_dev missing_ino missing_mtime missing_size \
              signed_nd signed_pid signed_chid signed_dev signed_ino signed_mtime signed_size \
              trunc_ino nd_subtract no_server_prefix no_identity_prefix \
              fd_tiebreak fd_reverse signed_fd; do
cp "$root/servers/roottask/include/fdmem-index.h" "$tmp/fdmem-index.h"
cp "$root/servers/roottask/include/fdmem-key.h" "$tmp/fdmem-key.h"
"${PYTHON:-python3}" - "$tmp" "$mutant" <<'PY'
import pathlib
import sys

root = pathlib.Path(sys.argv[1])
mutations = {
    "balance": ("fdmem-index.h", "if (balance > 1)", "if (balance > 2)"),
    "balance_right": ("fdmem-index.h", "if (balance < -1)", "if (balance < -2)"),
    "no_left_double": ("fdmem-index.h", "            node->left = fdmem_index_rotate_left(node->left);",
                       "            (void) node->left;"),
    "no_right_double": ("fdmem-index.h", "            node->right = fdmem_index_rotate_right(node->right);",
                        "            (void) node->right;"),
    "bad_height": ("fdmem-index.h", "node->height = (unsigned char) (1 + (left > right ? left : right));",
                   "node->height = (unsigned char) (1 + (left < right ? left : right));"),
    "bad_pop_min": ("fdmem-index.h", "        return root->right;\n    }\n    root->left = fdmem_index_pop_min",
                    "        return NULL;\n    }\n    root->left = fdmem_index_pop_min"),
    "bad_splice": ("fdmem-index.h", "        replacement->right = root->right;",
                   "        replacement->right = NULL;"),
    "duplicate_insert": ("fdmem-index.h", "    else\n        return root;\n    return fdmem_index_balance(root);",
                         "    else { *inserted = 1; return root; }\n    return fdmem_index_balance(root);"),
    "remove_left": ("fdmem-index.h", "    if (order < 0)\n        root->left = fdmem_index_remove",
                    "    if (order > 0)\n        root->left = fdmem_index_remove"),
    "remove_right": ("fdmem-index.h", "    else if (order > 0)\n        root->right = fdmem_index_remove",
                     "    else if (order < 0)\n        root->right = fdmem_index_remove"),
    "remove_no_flag": ("fdmem-index.h", "        *removed = 1;", "        *removed = 0;"),
    "remove_no_balance": ("fdmem-index.h", "        root = replacement;\n    }\n    return fdmem_index_balance(root);",
                          "        root = replacement;\n    }\n    return root;"),
    "pop_no_balance": ("fdmem-index.h", "    root->left = fdmem_index_pop_min(root->left, min);\n    return fdmem_index_balance(root);",
                       "    root->left = fdmem_index_pop_min(root->left, min);\n    return root;"),
    "lookup_reverse": ("fdmem-index.h", "        root = order < 0 ? root->left : root->right;",
                       "        root = order < 0 ? root->right : root->left;"),
    "remove_pointer": ("fdmem-index.h", "    else {\n        struct fdmem_index_node *replacement;",
                       "    else {\n        struct fdmem_index_node *replacement;\n        if (root != node) return root;"),
    "first": ("fdmem-index.h", "root = order <= 0 ? root->left : root->right;",
              "root = order < 0 ? root->left : root->right;"),
    "identity_order": ("fdmem-key.h", "    FDMEM_KEY_CMP(mtime);\n    FDMEM_KEY_CMP(size);",
                       "    FDMEM_KEY_CMP(size);\n    FDMEM_KEY_CMP(mtime);"),
    "server_order": ("fdmem-key.h", "    FDMEM_KEY_CMP(pid);\n    FDMEM_KEY_CMP(chid);",
                     "    FDMEM_KEY_CMP(chid);\n    FDMEM_KEY_CMP(pid);"),
    "missing_nd": ("fdmem-key.h", "    FDMEM_KEY_CMP(nd);", "    /* omitted */"),
    "missing_size": ("fdmem-key.h", "    FDMEM_KEY_CMP(size);", "    /* omitted */"),
    "missing_pid": ("fdmem-key.h", "    FDMEM_KEY_CMP(pid);", "    /* omitted */"),
    "missing_chid": ("fdmem-key.h", "    FDMEM_KEY_CMP(chid);", "    /* omitted */"),
    "missing_dev": ("fdmem-key.h", "    FDMEM_KEY_CMP(dev);", "    /* omitted */"),
    "missing_ino": ("fdmem-key.h", "    FDMEM_KEY_CMP(ino);", "    /* omitted */"),
    "missing_mtime": ("fdmem-key.h", "    FDMEM_KEY_CMP(mtime);", "    /* omitted */"),
    "signed_nd": ("fdmem-key.h", "    FDMEM_KEY_CMP(nd);",
                  "    if (left->nd != right->nd) return "
                  "(int32_t) left->nd < (int32_t) right->nd ? -1 : 1;"),
    "signed_pid": ("fdmem-key.h", "    FDMEM_KEY_CMP(pid);",
                   "    if (left->pid != right->pid) return "
                   "(uint32_t) left->pid < (uint32_t) right->pid ? -1 : 1;"),
    "signed_chid": ("fdmem-key.h", "    FDMEM_KEY_CMP(chid);",
                    "    if (left->chid != right->chid) return "
                    "(uint32_t) left->chid < (uint32_t) right->chid ? -1 : 1;"),
    "signed_dev": ("fdmem-key.h", "    FDMEM_KEY_CMP(dev);",
                   "    if (left->dev != right->dev) return "
                   "(int32_t) left->dev < (int32_t) right->dev ? -1 : 1;"),
    "signed_ino": ("fdmem-key.h", "    FDMEM_KEY_CMP(ino);",
                   "    if (left->ino != right->ino) return "
                   "(int64_t) left->ino < (int64_t) right->ino ? -1 : 1;"),
    "signed_mtime": ("fdmem-key.h", "    FDMEM_KEY_CMP(mtime);",
                     "    if (left->mtime != right->mtime) return "
                     "(uint64_t) left->mtime < (uint64_t) right->mtime ? -1 : 1;"),
    "signed_size": ("fdmem-key.h", "    FDMEM_KEY_CMP(size);",
                    "    if (left->size != right->size) return "
                    "(uint64_t) left->size < (uint64_t) right->size ? -1 : 1;"),
    "trunc_ino": ("fdmem-key.h", "    FDMEM_KEY_CMP(ino);",
                  "    if ((uint32_t) left->ino != (uint32_t) right->ino) return "
                  "(uint32_t) left->ino < (uint32_t) right->ino ? -1 : 1;"),
    "nd_subtract": ("fdmem-key.h", "    FDMEM_KEY_CMP(nd);",
                    "    if (left->nd != right->nd) return (int32_t) (left->nd - right->nd);"),
    "no_server_prefix": ("fdmem-key.h", "    int order = fdmem_key_server_cmp(left, right);",
                         "    int order = 0;"),
    "no_identity_prefix": ("fdmem-key.h", "    int order = fdmem_key_identity_cmp(left, right);",
                           "    int order = fdmem_key_server_cmp(left, right);"),
    "fd_tiebreak": ("fdmem-key.h", "    return (left_fd > right_fd) - (left_fd < right_fd);",
                    "    (void) left_fd; (void) right_fd; return 0;"),
    "fd_reverse": ("fdmem-key.h", "    return (left_fd > right_fd) - (left_fd < right_fd);",
                   "    return (left_fd < right_fd) - (left_fd > right_fd);"),
    "signed_fd": ("fdmem-key.h", "    return (left_fd > right_fd) - (left_fd < right_fd);",
                  "    return ((uint32_t) left_fd > (uint32_t) right_fd) - "
                  "((uint32_t) left_fd < (uint32_t) right_fd);"),
}
path, old, new = mutations[sys.argv[2]]
path = root / path
source = path.read_text()
if source.count(old) != 1:
    raise SystemExit(f"fdmem-index mutation: {sys.argv[2]} predicate changed")
path.write_text(source.replace(old, new))
PY
"$@" -std=c11 -O2 -I"$tmp" "$root/tests/host/test-fdmem-index.c" -o "$tmp/test"
case "$mutant" in
    balance|balance_right|no_left_double|no_right_double|bad_height|bad_pop_min|bad_splice|duplicate_insert|remove_left|remove_right|remove_no_flag|remove_no_balance|pop_no_balance|lookup_reverse|remove_pointer) test_arg=--churn-only ;;
    first) test_arg=--identity-only ;;
    *) test_arg=--key-only ;;
esac
if "$tmp/test" $test_arg >"$tmp/result" 2>&1; then
    echo "fdmem-index mutation: $mutant survived" >&2
    exit 1
fi
echo "fdmem-index mutation: detected $mutant"
done
