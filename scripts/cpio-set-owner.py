#!/usr/bin/env python3
# RTMux is freely redistributable under the Apache License. See the file
# "LICENSE" for information on usage and redistribution of this file.
#
# SPDX-License-Identifier: Apache-2.0
"""Set the ownership of every entry of a newc cpio archive, in place.

Each entry becomes owned by root, whoever built the tree, except those named by
a <path>:<uid>:<gid> argument. A path the archive does not hold is an error, and
so is an entry of PRIVATE that group or others may access.

Usage: cpio-set-owner.py <archive> [<path>:<uid>:<gid>]...
"""

import sys

MAGIC = b"070701"
HEADER = 110
MODE = 14
UID = 22
GID = 30
FILESIZE = 54
NAMESIZE = 94

# The /usr image holds the password hashes: whoever can read it as a file can
# read them, whatever the modes inside it.
PRIVATE = ("usr.romfs",)


def align4(n):
    return (n + 3) & ~3


def set_owners(data, owners):
    """Rewrite the owners in data (a bytearray); return the paths not found."""
    missing = set(owners)
    off = 0
    while True:
        if data[off : off + 6] != MAGIC or off + HEADER > len(data):
            raise ValueError("bad newc header at offset %d" % off)
        filesize = int(data[off + FILESIZE : off + FILESIZE + 8], 16)
        namesize = int(data[off + NAMESIZE : off + NAMESIZE + 8], 16)
        name = bytes(data[off + HEADER : off + HEADER + namesize - 1]).decode()
        if name == "TRAILER!!!":
            return missing
        while name.startswith("./"):
            name = name[2:]
        if name in PRIVATE and int(data[off + MODE : off + MODE + 8], 16) & 0o077:
            raise ValueError("%s is open to group or others" % name)
        uid, gid = owners.get(name, (0, 0))
        missing.discard(name)
        data[off + UID : off + UID + 8] = b"%08x" % uid
        data[off + GID : off + GID + 8] = b"%08x" % gid
        off = align4(align4(off + HEADER + namesize) + filesize)


def main(argv):
    if len(argv) < 2:
        sys.exit(__doc__)
    owners = {}
    for spec in argv[2:]:
        path, uid, gid = spec.rsplit(":", 2)
        owners[path] = (int(uid), int(gid))
    with open(argv[1], "rb") as f:
        data = bytearray(f.read())
    try:
        missing = set_owners(data, owners)
    except ValueError as e:
        sys.exit("cpio-set-owner: %s" % e)
    if missing:
        sys.exit("cpio-set-owner: not in the archive: " + " ".join(sorted(missing)))
    with open(argv[1], "wb") as f:
        f.write(data)


if __name__ == "__main__":
    main(sys.argv)
