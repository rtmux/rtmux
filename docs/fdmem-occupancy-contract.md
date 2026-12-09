# Maximum-occupancy measurement contract

## Quantity and scope

For a specified build/platform configuration C and state S, define `I(C,S)` as
the number of nodes in roottask's `fdmem_server_index`, sampled while its
owning mutex is held. Each node is an identified, shareable fd-backed object currently
in the index; indexed zombies count while they remain indexed. The measure is
not the number of mmap calls, mappings held by a fixture, vector slots, or all
fd-backed objects. Duplicate mappings may share an object. Objects lacking an
indexable identity and objects before insertion or after removal do not count.
The existing index and allocation assumptions are described in
`docs/rt-budgets.md` under “Private mapping lookup work”; the exported counter
scopes are defined in `docs/kstats.md` under the `mmapfd.*` rows.

Specify C exactly: source/dirty patch and toolchain, target and configuration,
roottask heap arena and allocator, hardware or emulator/clock, hart count,
and server/file setup. Let W identify the admitted workloads, scheduling,
descriptor and mapping limits, competing services and cleanup policy. Any
reserve policy in W must be enforced by the measured production configuration;
fixture and observer stops limit observation in every domain.
State S includes current occupancy and the allocation history, including cached
size-class blocks that do not merge. Initial states are part of W. Define the
domain of (C,W) as those initial states and all states reachable from them under
W at completed index updates or search entry. A witness identifies its initial
state, or shows the observed state is reachable from one.
The shared heap and vector consume capacity alongside
indexed objects; fragmentation, zombies, activity and scheduling change which
states can be reached. Record the server mix and each relevant server's own
connection/OCB limits: a fixture-server result does not automatically apply
to stock cpiofs or romfs. For example, `CPIOFS_MAX_OCBS` is 2,048 shared
between opens and mappings, and zombies also hold OCBs. No one measured count
is a global stock maximum.

## Terms and acceptable claims

* A **sample** is an exact `I(C,S)` for one identified state; describe how it
  was acquired, including observer overhead and validity checks.
* A **run peak** is the greatest exact index count observed under a declared
  workload and observation interval; a sampled peak is a lower bound on the
  actual peak during that run unless complete transition coverage is proved.
  Existing `mmapfd.precheck_max_nodes` is the maximum index count seen at
  precheck entry, not a complete peak over arbitrary updates. It needs
  `CONFIG_INSTRUMENTATION` on RISC-V and a valid precheck snapshot.
  `mmapfd.object_peak` includes all fd-backed objects and zombies, while
  `mmapfd.zombie_peak` is independent and need not coincide with it; both also
  require RISC-V instrumentation. Neither
  these counters nor held mappings prove a complete index peak. They cannot be
  reset to an arbitrary interval and must be reported with their scope.
* A **witnessed peak** is a run peak accompanied by a reproducible witness:
  actual input, event/order and resulting state, with exact configuration and
  image hashes. State the required repetition count and schedule variation in
  advance. Repeating the same workload can establish reproducibility, not
  that no different workload can reach a larger value.
* An **analytical ceiling** U is a proved upper bound for every state in an
  explicitly defined configuration/state domain, with allocation sizes,
  allocator and vector assumptions justified. It may not be attainable. The
  65,534 vector slots give at most 22 nodes per AVL path. The ceiling of 8,192
  objects for the default 2 MiB RV64 heap depends on a 248-byte object in a
  256-byte block; the ordinary build enforces only a 255-byte maximum object
  size. `check-fdmem-bound` checks the documented RV64 sizes and selected
  allocator premises separately; routing and occupancy still require independent
  evidence. Under these assumptions 18 bounds nodes per search. Neither figure is a
  measured maximum or a time bound; 32 is the broader regression threshold.
* An **attained maximum** M(C,W) is a witnessed peak in a fully specified domain
  plus an independently reviewed proof that every state in that same domain
  satisfies `I(C,S) <= M`. A repeatable first failure or reserve stop alone
  proves neither the ceiling nor an attained maximum.

A narrower named-workload maximum must declare W's input and schedule domain,
including concurrency and permitted operations. A universal configuration
maximum uses W containing all admissible competing allocations, fragmentation, object
states, lifecycle and concurrent work in that configuration. Its initial-state
set must include every allocation history that boot can produce under C. Do not infer the
latter from the former. A fixture stop condition or observer reserve limits
observation, not the set of stock states: it cannot exclude later states from
the universal domain. An admission limit may constrain that domain only when
it is enforced by the measured production configuration. If these domains
cannot be bounded or observed, report
the result as a witnessed peak or conservative ceiling and leave the parent
acceptance open.

## Evidence requirements for a future measurement

1. Freeze and identify source (including dirty changes), config, toolchain,
   kernel, initramfs, startup parameters, workload and observer; retain hashes
   from before and after the measured run and the exact command. Record any
   differences or missing provenance as limitations rather than identity.
2. Define the start/end window, admission conditions and exact node-count
   observer. Show that it counts the live index under the same synchronization
   as updates, including indexed zombies, and can detect missing updates or
   invalid readings. No documented key supplies a live, exact index count, so
   this needs a suitable new observer. A measurement with incomplete coverage
   is only sampled. Reject `kstats.truncated=1`; require
   `mmapfd.precheck_snapshot_valid=1` when interpreting precheck maxima, which
   are part of that coherent snapshot. Missing keys are not zero values.
3. Predeclare the stop condition, resource budget and minimum reserve for
   teardown and observation; state what the reserve protects and who enforces
   it. Justify its size against teardown and observer allocations by size class
   and, for requests over 32,760 bytes, by mapped-block extent; `heap_largest`
   alone cannot establish that those allocations can be served. Until that
   justification exists, the required reserve is not specified. A heuristic
   reserve may support a sampled or witnessed peak if labeled, but it gives no
   cleanup guarantee and cannot support an attained-maximum claim.
   Existing fixture soft/hard reserves are heuristics, not a production
   cleanup reserve. Record `roottask.heap_size`, `roottask.heap_used` and
   `roottask.heap_largest`, concurrent consumers, vector occupancy/high-water,
   object and zombie counts, index count, and mapping/server workload state.
   `heap_used` counts backing below the bump pointer, including cached blocks;
   `heap_largest` covers new backing, not cached class blocks or the unused
   tail of the current size-class chunk,
   and cannot alone establish remaining object capacity. Total free space and
   vector occupancy require an observer; `precheck_max_vector` is a sampled
   vector-length maximum, not occupancy. These are distinct measures;
   non-atomic snapshots must carry timing and consistency limitations. Stop at
   the declared safe condition, not at an uncontrolled allocation failure.
4. Account separately for object blocks, vector backing, index linkage,
   allocator metadata/rounding and fragmentation, other shared allocations,
   observer overhead, and any enforced admission cap. If proposing a production
   limit, evaluate new allocation failures and semantics as well as rollback,
   cleanup reserve, bounded teardown and reclamation of objects/connections.
   A cap is not established merely by adding a test-only limit.
5. Establish that all workload-owned mappings, objects and connections clean up
   according to the declared baseline and completion criteria; measure cleanup
   cost and report failures or unbounded work, without assuming a successful
   return to baseline. A failed, truncated, timed-out, or inconclusive run is not
   an attained-maximum witness. Index removal precedes connection close, so
   an empty or baseline index does not establish that its former connections or
   OCBs have been released. The existing counter documentation does not state
   when `mmapfd.objects` is decremented relative to close, so do not use it
   alone as evidence of release. Separately account for
   `mmapfd.objects`, `mmapfd.zombies`, connections and
   OCBs using `roottask.connections`, `roottask.connections_stale` and
   `cpiofs.ocbs` where applicable. `connections_stale` is incomplete when
   `roottask.connections_partial=1`. Report the delta of `mmapfd.stranded`, a
   monotonic event counter; zero delta alone does not prove cleanup. These
   counters are not an atomic snapshot and baselines need not be zero. For each
   other server, name an observer for its OCBs or report release as unverified.
   Any measurement, reproduction, or fix that falls within a separately stopped
   investigation remains subject to its existing safety-review restriction.
6. Define independent positive and negative controls for count accuracy, stop
   reason, reserve, input identity and cleanup completion. Retain raw logs and
   machine-readable analysis, report perturbation, and obtain independent
   review. A host model, debug-only cap, or perturbed guest must be labeled as
   such and cannot silently stand in for stock behavior or hardware.

The corrected reserve-limited `fdmem-scan-max` boot held 2,656 live mappings;
that is workload context, not a recorded exact `I(C,S)` or an attained-maximum
witness. This is a definition and evidence contract; adopting it does not
perform a run, resolve separately stopped investigations, establish actual
maximum occupancy, or establish a mutex ownership-time bound.
