#!/bin/sh
# Run the serial RX ring's two-thread test under ThreadSanitizer: the build
# over rx-ring.h must finish without a report, and the control built over a
# copy with every acquire and release made relaxed must get a data race
# report, so a weakened header fails here.
#
# A build without TSan support is a script that exits 77. That, or a sanitizer
# that cannot start, skips the check, unless RTMUX_REQUIRE_TSAN=1 (set by CI),
# which fails it instead. Anything else that did not start as a sanitized
# build, or a missing executable, fails.
#
# Usage: run-serial-rx-ring-tsan.sh PRODUCTION CONTROL
# SPDX-License-Identifier: Apache-2.0
set -u

prod=$1
ctl=$2
name=serial-rx-ring-tsan-test
# End with a status of its own, not the test's. The caller's TSAN_OPTIONS are
# not inherited, so no suppression can hide a race. The production run reports
# every race; the control stops at its first.
tsan_options="halt_on_error=0 exitcode=66"

skip() {
    if [ "${RTMUX_REQUIRE_TSAN:-0}" = 1 ]; then
        echo "$name: FAIL ThreadSanitizer required (RTMUX_REQUIRE_TSAN=1): $1" >&2
        exit 1
    fi
    echo "$name: SKIP TSan ($1)"
    exit 0
}

fail() {
    echo "$name: FAIL $1" >&2
    exit 1
}

# started OUTPUT: whether the test started as a sanitized build; ran OUTPUT:
# whether it started at all; unstarted OUTPUT: whether the output is the
# sanitizer runtime failing to start it (its own diagnostic, or the loader's
# for a missing GCC or Clang TSan runtime).
started() {
    printf '%s\n' "$1" | grep -q '^serial-rx-ring-test: start (tsan)$'
}
ran() {
    printf '%s\n' "$1" | grep -q '^serial-rx-ring-test: start'
}
unstarted() {
    ! ran "$1" && printf '%s\n' "$1" |
        grep -Eq '(FATAL|ERROR): ThreadSanitizer|ThreadSanitizer: CHECK failed|error while loading shared libraries: (libtsan|libclang_rt\.tsan)'
}

# run PROGRAM: leave its output in out and its status in rc. Only a build
# without TSan support or a sanitizer that failed to start may skip (and, when
# TSan is required, fails); anything else that did not start as a sanitized
# build fails. A runtime that cannot map its shadow under the host's address
# randomization is retried with randomization off; a run that started is never
# retried, so its reports stand.
run() {
    out=$(TSAN_OPTIONS=$tsan_options "$1" 2>&1)
    rc=$?
    if [ "$rc" = 77 ] &&
       [ "$out" = "$(basename "$1"): ThreadSanitizer unsupported" ]; then
        # The skip script, known by its one line and status, removed only
        # itself. A control left from the same probe would otherwise outlive
        # it and skip every later run, so the next build probes for both.
        rm -f "$ctl"
        skip "$(basename "$1") was built without it: unsupported by the host compiler"
    fi
    if unstarted "$out" && command -v setarch >/dev/null 2>&1; then
        retry=$(TSAN_OPTIONS=$tsan_options setarch "$(uname -m)" -R "$1" 2>&1)
        retry_rc=$?
        # The retry's result stands, whatever it is, unless setarch itself
        # was refused.
        if ! printf '%s\n' "$retry" | grep -q '^setarch:'; then
            out=$retry
            rc=$retry_rc
        fi
    fi
    if started "$out"; then
        return
    fi
    printf '%s\n' "$out" >&2
    if ran "$out"; then
        fail "$(basename "$1") ran without ThreadSanitizer (status $rc)"
    fi
    if unstarted "$out"; then
        skip "$(basename "$1") did not start under the sanitizer (status $rc)"
    fi
    fail "$(basename "$1") did not start (status $rc)"
}

for program in "$prod" "$ctl"; do
    if [ ! -f "$program" ] || [ ! -x "$program" ]; then
        fail "$program is missing or not executable"
    fi
done

run "$prod"
if [ "$rc" != 0 ] || printf '%s\n' "$out" | grep -q 'ThreadSanitizer'; then
    printf '%s\n' "$out" >&2
    echo "$name: FAIL the ring under ThreadSanitizer (status $rc)" >&2
    exit 1
fi

tsan_options="halt_on_error=1 exitcode=66"
run "$ctl"
if [ "$rc" = 0 ] ||
   ! printf '%s\n' "$out" | grep -q 'WARNING: ThreadSanitizer: data race'; then
    printf '%s\n' "$out" >&2
    echo "$name: FAIL the relaxed control got no data race report (status $rc)," \
         "so the check cannot see a weakened ring" >&2
    exit 1
fi
echo "$name: OK (relaxed control reported a data race)"
