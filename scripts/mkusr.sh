#!/bin/sh
# RTMux is freely redistributable under the Apache License. See the file
# "LICENSE" for information on usage and redistribution of this file.
#
# SPDX-License-Identifier: Apache-2.0
#
# Build the romfs image that /sbin/init mounts on /usr from mainfs=.
#
# Usage: mkusr.sh [-s <MiB>] [-a <src>:<dst>]... <mkromfs> <out.romfs>
#   -s  image size (default 16)
#   -a  also copy <src> to <dst>, relative to /usr
set -eu

usage()
{
    echo "usage: $0 [-s <MiB>] [-a <src>:<dst>]... <mkromfs> <out.romfs>" >&2
    exit 2
}

size=16
while getopts s:a: opt; do
    case $opt in
    s)
        # At most 4 digits: mkromfs parses it with atoi.
        case $OPTARG in
        '' | 0* | *[!0-9]* | ?????*) usage ;;
        esac
        size=$OPTARG
        ;;
    a)
        # Split at the last ":", since src may contain one.
        src=${OPTARG%:*}
        dst=${OPTARG##*:}
        [ "$src" != "$OPTARG" ] && [ -n "$src" ] || usage
        # dst is an exact file path inside /usr.
        case /$dst/ in
        *//* | */../* | */./*) usage ;;
        esac
        ;;
    *) usage ;;
    esac
done
[ $(($# - OPTIND + 1)) -eq 2 ] || usage

top=$(cd "$(dirname "$0")/.." && pwd)
root=$(mktemp -d)
trap 'rm -rf "$root"' EXIT

mkdir -p "$root/bin" "$root/sbin/sysinit" "$root/conf/sysinit" \
    "$root/home/rtmuxuser" "$root/share"
cp "$top/userland/utils/sysinit/level1.sh" "$root/sbin/sysinit/level1.sh"
chmod +x "$root/sbin/sysinit/level1.sh"
echo "RTMux /usr starter tree." > "$root/share/README"

# Zone files for geographic TZ names (libc reads /usr/share/zoneinfo).
"$top/scripts/gen-zoneinfo.sh" "$root/share/zoneinfo"

cat > "$root/home/rtmuxuser/.profile" <<'EOF'
# rtmuxuser default login profile.
echo
echo "Welcome to RTMux!"
echo
EOF

# /usr/conf/{passwd,shadow,group} — credentials shipped with the dev image so
# toolbox login can authenticate against them. Hashes produced on the host
# with `mkpasswd -m sha-512 -S <salt> <pw>`, bit-compatible with RTMux libc's
# crypt(3) output.
#   root    -> RTMux
#   rtmuxuser -> rtmux
#   sigprobe  -> rtmux; its shell, tests/userland/sigdisp.c, reports the
#                dispositions it starts with and exits (tty-jobctl-test.py)
cat > "$root/conf/passwd" <<'EOF'
root:x:0:0:root:/root:/bin/sh
rtmuxuser:x:1000:1000:RTMux default user:/home/rtmuxuser:/bin/sh
sigprobe:x:1001:1001:signal disposition probe:/:/bin/sigdisp
EOF
cat > "$root/conf/shadow" <<'EOF'
root:$6$rtmuxtest1$Y9rQ.8S6PpteL5Hq1H2pCsyW5HcfMZB7bhQUG4wBa7rikBXOvQhY5gAUOBgC4Qs0AzS9nGxW2B8Mk0wxjQs7E.:::::::
rtmuxuser:$6$rtmuxtest2$v0STB0rbO2isO/Se.Beh5t2V7vxpLykb6moB5vN8hwqYUWVevhXsaAGIVuf4agv69sbgVHi1XnppWNUlnrlff.:::::::
sigprobe:$6$rtmuxtest2$v0STB0rbO2isO/Se.Beh5t2V7vxpLykb6moB5vN8hwqYUWVevhXsaAGIVuf4agv69sbgVHi1XnppWNUlnrlff.:::::::
EOF
cat > "$root/conf/group" <<'EOF'
root:x:0:
rtmuxuser:x:1000:
sigprobe:x:1001:
EOF

# The commands that cannot run as they are, for the exec status cases of
# tests/userland/sh-posix/gaps.sh: noexec is not executable (0644 below, as a+rX
# leaves a file nobody may execute), noshebang is a script with no #!, and
# badelf is a binary the loader refuses (sh-posix test.sh); bin/noexec is an
# executable of the same name later in a search.
mkdir -p "$root/share/sh-exec/bin"
printf '%s\n' 'echo found' > "$root/share/sh-exec/bin/noexec"
printf '%s\n' 'echo noexec ran' > "$root/share/sh-exec/noexec"
printf '%s\n' 'echo ok "$@"' > "$root/share/sh-exec/noshebang"
chmod 0644 "$root/share/sh-exec/noexec"
printf '\177ELF\002\001\000echo ran\n' > "$root/share/sh-exec/badelf"
chmod 0755 "$root/share/sh-exec/noshebang" "$root/share/sh-exec/badelf" \
    "$root/share/sh-exec/bin/noexec"

# A directory about 600 bytes deep, for the exec path cases of
# tests/userland/exec-path-max.c (PM_PART and PM_DEPTH there): 11 components
# of 53 bytes under /usr/share/deep. Made before the -a files, so that one placed on
# its path fails as a directory destination below.
deep=$root/share/deep
for i in 01 02 03 04 05 06 07 08 09 10 11; do
    deep=$deep/d$i-abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvw
done
mkdir -p "$deep"

# Last, so that an -a file wins over a built-in one.
OPTIND=1
while getopts s:a: opt; do
    [ "$opt" = a ] || continue
    src=${OPTARG%:*}
    dst=${OPTARG##*:}
    if [ -d "$root/$dst" ]; then
        echo "$0: -a destination $dst is a directory" >&2
        exit 1
    fi
    mkdir -p "$root/$(dirname "$dst")"
    cp "$src" "$root/$dst"
done
shift $((OPTIND - 1))

# romfs enforces these modes, so none may depend on the builder's umask or on an
# -a source: everything is readable and nothing writable by group or others,
# except the password hashes, for root alone.
chmod -R a+rX,go-w "$root"
chmod 600 "$root/conf/shadow"

# The permission fixtures, and the ownership they need.
owners=$("$top/scripts/gen-perm-fixtures.sh" "$root")
opts=
for spec in $owners; do
    opts="$opts -o $spec"
done

# $opts is split on purpose: no spec holds a space.
"$1" -s "$size" $opts "$2" "$root" >/dev/null
