# fdmem mutex ownership evidence contract

Status: specification only; no new measurement, capture method, permission, or
realtime guarantee. A safety-stopped investigation remains stopped. Full
ownership measurements require separate evidence, and a budget claim requires
an explicit budget and regression gate; neither follows from this contract.

## Verdict and predeclared scope

Before collection, record the workload, required cases, representative and
maximum occupancy criteria, configuration, clock/error limits, completeness
checks, and exclusion/pooling rules. For a budget claim, record the budget
before collecting the evidence; data collected without it cannot pass that
budget, although a verified excess can still demonstrate a violation. Report
all attempts and their outcomes. Changes require a separately identified run;
do not silently pool incompatible runs or discard inconvenient observations.

A measurement-only claim may report complete coverage only when all predeclared
in-scope coverage and validity checks pass and all required cases actually
occur. A budget claim additionally requires every interval's full uncertainty
range to be within the predeclared budget. A verified over-budget interval fails
the claim even if other data is missing; an uncertainty range straddling the
budget is inconclusive. A verified violation takes precedence over missing,
invalid or failed-workload evidence and remains a failure for that claim, source
and configuration; a rerun or post-hoc change to budget or exclusions does not
override it.

A result is inconclusive when evidence is missing, invalid, ambiguous,
interrupted, lost, unmatched, reports workload failure, or cannot exclude an
in-scope gap. Such evidence may include the longest interval and must not be
dropped to produce a passing maximum, completeness or budget claim. A later
valid run can support its own scoped observation, but does not erase an earlier
inconclusive attempt. A later run cannot pass the same budget claim, source and
configuration while a possible excess from an earlier attempt remains unresolved;
repeating a case does not resolve it. Rule it out using that attempt's evidence
or independently justified evidence about that attempt. Retain and disclose every
attempt; resolve its missing coverage before pooling it or claiming that
coverage. A scope may be narrowed
only explicitly and before collection, with excluded paths named; it does not
satisfy the original broader claim.

## Measurement and scope

* One ownership interval starts when the particular fdmem mutex becomes owned
  and ends when that ownership ends. Wait to acquire is a separate metric, not
  mutex hold time. A direct owner change is the end of one owner's interval and
  start of the next. A condition wait ends the pre-wait interval when ownership
  is released and starts a distinct interval only when ownership is reacquired;
  waiting is excluded. An unlock/close/relock sequence has a gap outside both
  ownership intervals. Include time displaced or preempted while still owning
  the mutex. An attempted acquisition that fails without ownership creates no
  interval; identify exceptional or interrupted operations rather than
  inventing an end time.
* Select a representative workload and a maximum-occupancy workload under the
  companion [occupancy evidence contract](fdmem-occupancy-contract.md).
  Maximum-occupancy claims remain inconclusive until its measurement or
  production-limit requirements are satisfied. State what is counted, the exact
  configuration and workload, and whether the claimed result concerns
  a particular execution, configuration, platform, or all supported cases.
  A reserve-limited or synthetic workload is not automatically a maximum.
  State workloads and execution paths that the claim does not cover.
* Do not claim that an observed maximum or software operation count proves a
  hardware worst-case bound. Any future bound must account for clock resolution,
  measurement perturbation, preemption, scheduling and relevant platform
  assumptions. State the units used for any budget claim.

## Evidence required for a complete claim

* For a complete ownership claim, cover every acquisition, release and
  condition-wait site on the mutex, contended direct ownership changes, and
  the cleaner's unlock/close/relock. Report case coverage by call site and by
  transition kind; a narrower predefined scope is a narrower claim only.
  The evidence must show which required cases actually occurred; a completed run with no instance of a
  required case is not proof of that case. Distinguish real transitions from
  unchanged values and identify the relevant mutex instance throughout its
  lifetime. Do not attribute a segment to an operation without evidence.
* Evidence the occupancy over each claimed interval, including changes during
  the hold, and predeclare how intervals are classified. For a maximum-occupancy
  claim, include intervals that reach the specified maximum at any point, such
  as a hold that starts at the maximum and removes an object during teardown;
  do not discard them because occupancy changed. The claim is inconclusive if
  no attributed interval reached that maximum or if the occupancy evidence
  cannot determine whether an in-scope interval belongs in the maximum case. A
  separately reviewed production limit may define the maximum value, subject to
  the companion contract and its allocation, reserve and teardown requirements.
  State how the representative level was selected. A peak elsewhere in a boot
  or at one point outside an attributed interval is not enough.
* Every reported interval needs an unambiguous matching start and end, stable
  owner identity for the interval including thread lifetime or generation, and
  ordered timestamps in a validated common time domain. Endpoint timestamps must
  coincide with the ownership transitions or bound them on stated sides with a
  quantified error; a waiter becoming owner before it runs is included. Do not
  subtract instrumentation overhead without an independently justified model
  and uncertainty. Detect missing, duplicate, partial, ambiguous or
  out-of-order evidence. Handle counter wrap,
  backwards clocks, resolution and cross-hart comparability explicitly; where
  ordering or elapsed time cannot be established, mark the affected result
  inconclusive rather than converting it to zero or a passing bound. A nonzero
  `hold_clock_backwards` makes every cumulative interior total and maximum
  including it invalid for a bound; accepting their zero elapsed samples does
  not repair it. Require `hold_snapshot_valid=1` before using these counters;
  zero backwards samples does not establish cross-hart clock comparability.
* Establish that address aliases, remapping, address-space changes, object
  reuse, incomplete capture and loss cannot silently omit or misattribute a
  relevant interval within the claimed scope. Quantify what can be detected and
  declare any unobservable paths. Independently record workload completion,
  observation start/end boundaries and the state at those boundaries; reject
  windows that begin or end with unmatched ownership unless the missing side is
  independently captured; unknown boundary ownership is also inconclusive. A
  footer or a match against another counter alone does not establish complete
  capture.
* Validate the evidence-processing and completeness checks with explicit
  positive controls and negative controls for missing and duplicate endpoints,
  ambiguous or reused identities, invalid clocks and order, counter wrap,
  cross-hart incomparability, changed identity or address mapping, mid-stream
  record loss including an entire matching start/end pair, truncation, unknown
  or unmatched boundary ownership, incomplete workload, a verified over-budget
  interval and reported workload failure.
  Controls must produce their predeclared verdict for the intended reason:
  positive controls pass, over-budget controls fail and gap controls are
  inconclusive. No case is counted solely because it timed out or produced no
  events. Document which checks are not
  possible for a proposed observation method. An in-scope gap makes the claim
  inconclusive; a scope narrowed in advance is a different, narrower claim.
* Preserve the exact source/configuration and instrumented image identities,
  workload command and input, instrumentation and observer versions, platform,
  timebase and clock mode, raw data, controls, checker version and result.
  Bind these to each run with hashes and record material changes. Where an
  artifact is unavailable, identify that limitation rather than asserting
  reproducibility. Report the measured interval distribution and maximum
  separately for each actually observed case and occupancy, including sample
  counts, units, invalid or lost records and instrumentation overhead.

## Existing evidence and decision

The committed `fdmem_hold_*` timestamps describe interior segments: they start
following lock acquisition, stop before statistics updates and unlock, and
split at a condition wait. These counters do not establish complete ownership
intervals. The marker-window observations recorded in `docs/rt-budgets.md` at pre-rebase
revision `f6a2d8f` (not part of the published history) cover three observed uncontended intervals per fixture (256 and 2,656
held maps), one marked cold-server mapping per fixture. The latter is
reserve-limited. Test-modified guest builds ran under single-vCPU QEMU TCG with
a plugin, one-instruction translation blocks and shift-7 icount. Logs are
temporary host artifacts, not repository files, and complete build inputs were
not recorded; see that document for provenance limits. They
do not prove all callbacks, paths, contended behavior, complete workload
coverage, attained maximum occupancy, or hardware worst-case timing. Preserve
these distinctions even where observed interval and segment counts agree.

This specification does not establish complete ownership measurements or
budget compliance and does not authorize retrying any action stopped by
automatic safety review.
