#!/bin/sh
# The serial RX ring's free-running indices need a power-of-two size: rx-ring.h
# must compile at 256 and 128 (also written 64 * 2) and refuse 0, 255, 64 * 3
# and a size the unsigned indices cannot count, on its named assertion.
#
# Usage: HOST_CC=cc check-serial-rx-ring-size.sh
# SPDX-License-Identifier: Apache-2.0
set -eu
root=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
cc=${HOST_CC:-cc}
header=$root/userland/dev-serial-common/rx-ring.h
msg='RTMUX_SERIAL_RXBUF_SIZE must be a nonzero power of two'

# Included, not compiled as the main file, whose unused static functions a
# compiler may warn about.
for size in '' 128 '64 * 2'; do
    : | $cc -std=c11 -Wall -Wextra -Werror -fsyntax-only \
        ${size:+"-DRTMUX_SERIAL_RXBUF_SIZE=$size"} -include "$header" -x c -
done
for size in 0 255 '(UINT_MAX / 2 + 1) * 2ULL' '64 * 3'; do
    if out=$(: | $cc -std=c11 -fsyntax-only "-DRTMUX_SERIAL_RXBUF_SIZE=$size" \
             -include "$header" -x c - 2>&1); then
        echo "check-serial-rx-ring-size: FAIL a size of $size compiled" >&2
        exit 1
    fi
    if ! printf '%s\n' "$out" | grep -qF "$msg"; then
        printf '%s\n' "$out" >&2
        echo "check-serial-rx-ring-size: FAIL $size was refused, but not by the size assertion" >&2
        exit 1
    fi
done
