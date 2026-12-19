# RTMux is freely redistributable under the Apache License. See the file
# "LICENSE" for information on usage and redistribution of this file.
#
# SPDX-License-Identifier: Apache-2.0
#
# Sourced by the formal gate scripts.  When $GATE_ASSERTIONS names a file (the
# Makefile sets it), each gate appends the facts it observed in tool output;
# scripts/gate_cert.py write turns them into the gate certificate.  Without the
# variable these are no-ops, so a gate still runs standalone.

cert_begin() {
    if [ -n "${GATE_ASSERTIONS:-}" ]; then
        : > "$GATE_ASSERTIONS"
    fi
}

cert_assert() {
    if [ -n "${GATE_ASSERTIONS:-}" ]; then
        printf '%s\n' "$*" >> "$GATE_ASSERTIONS"
    fi
}

cert_result() {
    cert_assert "result: $*"
}

# gate_need LABEL TOOL: fail the gate, naming LABEL, when TOOL is not installed.
gate_need() {
    if ! command -v "$2" >/dev/null 2>&1; then
        echo "$1: $2 not found (apt-get install $2)" >&2
        exit 1
    fi
}

# cbmc_summary OUTPUT: CBMC's "N of M failed" summary, "no summary line" if absent.
cbmc_summary() {
    printf '%s\n' "$1" | sed -n 's/^\*\* \([0-9]* of [0-9]* failed\).*/\1/p' | head -n 1 |
        grep . || echo "no summary line"
}

# smt_count OUTPUT VERDICT: how many lines of z3 OUTPUT are exactly VERDICT.
smt_count() { printf '%s\n' "$1" | grep -c "^$2\$" || true; }

# smt_model LABEL MODEL SAT UNSAT: run z3 on MODEL, print its verdicts, and fail
# unless they are exactly SAT sat and UNSAT unsat with no unknown.  The verdicts
# stay in $smt_out.
smt_model() {
    smt_out=$(z3 "$2")
    printf '%s\n' "$smt_out"
    if [ "$(smt_count "$smt_out" unknown)" -ne 0 ] ||
       [ "$(smt_count "$smt_out" sat)" -ne "$3" ] ||
       [ "$(smt_count "$smt_out" unsat)" -ne "$4" ]; then
        echo "$1: model did not verify (expected $3 sat + $4 unsat, no unknown)" >&2
        exit 1
    fi
    cert_assert "$2: $(smt_count "$smt_out" sat) sat, $(smt_count "$smt_out" unsat) unsat," \
        "$(smt_count "$smt_out" unknown) unknown"
}

# smt_planted LABEL PLANTED SAT: the planted-bug model breaks one operation per
# invariant, so its verdicts must be SAT sat and nothing else; an unsat means the
# matching check of the real model passes vacuously.
smt_planted() {
    pout=$(z3 "$2")
    if [ "$(smt_count "$pout" sat)" -ne "$3" ] || [ "$(smt_count "$pout" unsat)" -ne 0 ] ||
       [ "$(smt_count "$pout" unknown)" -ne 0 ]; then
        echo "$1: planted-bug model did not go all-sat; an invariant check is vacuous" >&2
        printf '%s\n' "$pout"
        exit 1
    fi
    cert_assert "$2: $(smt_count "$pout" sat) sat, $(smt_count "$pout" unsat) unsat"
}
