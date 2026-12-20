#!/bin/sh
# RTMux is freely redistributable under the Apache License. See the file
# "LICENSE" for information on usage and redistribution of this file.
#
# SPDX-License-Identifier: Apache-2.0
#
# Capability rights/revocation algebra SMT gate (section 13 abstract-model
# companion).
#
# Runs the Z3 model of the kernel/cap/table.c invariants (tests/smt/
# cap-algebra.smt2): rights attenuation, same-table delegation shares the group,
# cross-table transfer mints a fresh group, revoke kills the whole group, and
# independent roots stay isolated.  Each invariant has a sanity check (the
# scenario is reachable -> sat) and a negation check (the invariant cannot be
# violated -> unsat), so an unsat result is meaningful and not vacuous.
#
# The paired planted file breaks one operation per invariant and must go sat, so
# a green result cannot come from checks that can never fail.  Needs Z3
# (Debian/Ubuntu: apt-get install z3; the reference host has 4.8.12).
set -eu

. "$(dirname "$0")/gate-cert-lib.sh"
cert_begin

gate_need "cap SMT" z3

MODEL=tests/smt/cap-algebra.smt2
PLANTED=tests/smt/cap-algebra-planted.smt2

# Five invariants, each with a reachability (sat) check and a negation (unsat)
# check; any "unknown" or a flipped result fails the gate.
smt_model "cap SMT" "$MODEL" 5 5
# One planted-bug block per invariant; each must be satisfiable, proving the
# invariant checks have teeth.
smt_planted "cap SMT" "$PLANTED" 5
cert_result "model checks held and every planted bug was satisfiable"
echo "cap-smt: ok"
