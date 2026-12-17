#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Who frees a server connection: the unfixed model must show the leak and the
# double frees, the fixed one must pass every scenario, and removing any part of
# the fix must bring a violation back.
set -eu

command -v spin >/dev/null 2>&1 || { echo 'channel-teardown-race: spin not found' >&2; exit 1; }
CC=${CC:-cc}
command -v "$CC" >/dev/null 2>&1 || { echo "channel-teardown-race: '$CC' not found" >&2; exit 1; }
root=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

run() { # name, expected assertion fragment (empty for control), options
    name=$1 expected=$2
    shift 2
    mkdir "$work/$name"
    cp "$root/tests/spin/channel-teardown-drop.pml" "$work/$name/m.pml"
    if ! (cd "$work/$name" && spin -a "$@" m.pml) >"$work/$name.spin" 2>&1; then
        cat "$work/$name.spin" >&2
        echo "channel-teardown-race: Spin failed for $name" >&2
        exit 1
    fi
    if ! (cd "$work/$name" && "$CC" -O2 -o pan pan.c) >"$work/$name.cc" 2>&1; then
        cat "$work/$name.cc" >&2
        echo "channel-teardown-race: compiler failed for $name" >&2
        exit 1
    fi
    if ! (cd "$work/$name" && ./pan -m10000 -c0) >"$work/$name.out" 2>&1; then
        cat "$work/$name.out" >&2
        echo "channel-teardown-race: pan failed for $name" >&2
        exit 1
    fi
    if grep -Ei 'search depth too small|out of memory' "$work/$name.out" >/dev/null ||
       { [ -z "$expected" ] && grep -i 'search not completed' "$work/$name.out" >/dev/null; }; then
        echo "channel-teardown-race: incomplete search for $name" >&2
        exit 1
    fi
    errors=$(sed -n 's/.*errors: \([0-9][0-9]*\).*/\1/p' "$work/$name.out" | head -n 1)
    states=$(sed -n 's/^ *\([0-9][0-9]*\) states, stored.*/\1/p' "$work/$name.out" | head -n 1)
    if [ -z "$states" ] || [ "$states" -eq 0 ]; then
        echo "channel-teardown-race: no states explored for $name" >&2
        exit 1
    fi
    if [ -n "$expected" ]; then
        if [ -z "$errors" ] || [ "$errors" = 0 ] ||
           ! grep -F "assertion violated $expected" "$work/$name.out" >/dev/null; then
            cat "$work/$name.out" >&2
            echo "channel-teardown-race: expected violation missing for $name" >&2
            exit 1
        fi
    elif [ "$errors" != 0 ]; then
        cat "$work/$name.out" >&2
        echo "channel-teardown-race: control failed for $name" >&2
        exit 1
    fi
}

leak='(((freed==1)||slot)||(links!=0))'
double='(freed<=1)'

# The races as the code had them.
run orphan "$leak" -DWITH_C -DWITH_D
run orphan_notice "$leak" -DWITH_C -DWITH_D -DNOTICE
run double_reply "$double" -DWITH_R -DWITH_D
run double_server "$double" -DWITH_R -DWITH_S

# The fix, against every pairing and the three-way ones.
run fix_c_d '' -DFIX -DWITH_C -DWITH_D
run fix_c_d_notice '' -DFIX -DWITH_C -DWITH_D -DNOTICE
run fix_r_d '' -DFIX -DWITH_R -DWITH_D
run fix_r_d_notice '' -DFIX -DWITH_R -DWITH_D -DNOTICE
run fix_r_s '' -DFIX -DWITH_R -DWITH_S
run fix_c_s_notice '' -DFIX -DWITH_C -DWITH_S -DNOTICE
run fix_r_d_s '' -DFIX -DWITH_R -DWITH_D -DWITH_S
run fix_c_d_s_notice '' -DFIX -DWITH_C -DWITH_D -DWITH_S -DNOTICE
run fix_r_d_s_notice '' -DFIX -DWITH_R -DWITH_D -DWITH_S -DNOTICE
run fix_d_s '' -DFIX -DWITH_D -DWITH_S -DCLIENT_GONE

# The reclaiming attach, against the drop, the destroy, the server's detach and
# the reply-side drop.
run fix_c_a '' -DFIX -DWITH_C -DWITH_A
run fix_c_a_d '' -DFIX -DWITH_C -DWITH_D -DWITH_A
run fix_c_a_s '' -DFIX -DWITH_C -DWITH_S -DWITH_A
run fix_r_a '' -DFIX -DWITH_R -DWITH_A
run fix_r_a_d '' -DFIX -DWITH_R -DWITH_D -DWITH_A

# Each part of the fix is needed.
run no_sync_a '(freed==0)' -DFIX -DNO_SYNC -DWITH_C -DWITH_A
run no_slotown_a "$double" -DFIX -DNO_SLOTOWN -DWITH_R -DWITH_A
run no_reread "$leak" -DFIX -DNO_REREAD -DWITH_C -DWITH_D -DNOTICE
run no_claim "$double" -DFIX -DNO_CLAIM -DWITH_C -DWITH_D
run no_slotown "$double" -DFIX -DNO_SLOTOWN -DWITH_R -DWITH_S

# Single actors.
run client '' -DWITH_C
run reply '' -DWITH_R
run destroy '' -DWITH_D
echo 'channel-teardown-race: unfixed races reproduce; the fix passes; each part is needed'
