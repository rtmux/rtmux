#!/bin/sh
# RTMux is freely redistributable under the Apache License. See the file
# "LICENSE" for information on usage and redistribution of this file.
#
# SPDX-License-Identifier: Apache-2.0
#
# Add the file permission fixtures of tests/userland/perm.c under
# <tree>/share/perm, and print the <path>:<uid>:<gid> ownership the image
# builder must give them, since an unprivileged build cannot chown the tree.
# Everything else in an image is owned by root.
#
# Usage: gen-perm-fixtures.sh <tree>
set -eu

[ $# -eq 1 ] || {
    echo "usage: $0 <tree>" >&2
    exit 2
}

# A group no account has; the test gives it as a supplementary group.
gid=4242
dir=$1/share/perm

mkdir -p "$dir/group-dir" "$dir/private-dir"
echo "group data" >"$dir/group-file"
echo "inner data" >"$dir/group-dir/inner"
echo "inner data" >"$dir/private-dir/inner"
ln -sf //share/perm/private-dir/inner "$dir/slash-link"
ln -sf /.//share/perm/private-dir/inner "$dir/dot-link"
chmod 755 "$1/share" "$dir"
chmod 640 "$dir/group-file"
chmod 644 "$dir/group-dir/inner" "$dir/private-dir/inner"
chmod 710 "$dir/group-dir"
chmod 700 "$dir/private-dir"

echo "share/perm/group-file:0:$gid share/perm/group-dir:0:$gid"
