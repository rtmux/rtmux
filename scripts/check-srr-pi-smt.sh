#!/bin/sh
# RTMux is freely redistributable under the Apache License. See the file
# "LICENSE" for information on usage and redistribution of this file.
#
# SPDX-License-Identifier: Apache-2.0
#
# SRR + bounded-PI safety SMT gate (section 13 abstract-model companion).
#
# Runs the Z3 model of the cross-hart safety invariants of the priority-
# inheritance turnstile protocol (kernel/sync/wait.c) and the SRR dispatch
# (tests/smt/srr-pi-safety.smt2): no priority leak (deboost returns to base),
# a boost never lowers the owner below its waiter, the PI walk is bounded to 16
# (terminates), no thread runs on two harts, and no transition acts on a stale
# (recycled-generation) receiver.  Each invariant has a reachability check (sat)
# and a negation check (unsat); the planted companion breaks each and must go
# sat, so no invariant passes vacuously.  Needs Z3 (the reference host has 4.8.12).
set -eu

. "$(dirname "$0")/gate-cert-lib.sh"
cert_begin

gate_need "SRR/PI SMT" z3

MODEL=tests/smt/srr-pi-safety.smt2
PLANTED=tests/smt/srr-pi-safety-planted.smt2

smt_model "SRR/PI SMT" "$MODEL" 7 7
smt_planted "SRR/PI SMT" "$PLANTED" 7
cert_result "model checks held and every planted bug was satisfiable"
echo "srr-pi-smt: ok"
