# Dump every hart of a live RTMux QEMU guest: registers, an S-mode backtrace,
# and the per-hart scheduler/IPI/FPU ownership fields. Run as
#   gdb-multiarch -batch -ex 'target remote :PORT' -x dump-state.gdb rtmux-kernel
# The guest is not frozen on connect, so the first command stops it. QEMU shows
# hart N as gdb thread N + 1.
set pagination off
set confirm off
set width 0
python
import gdb

inf = gdb.selected_inferior()
threads = sorted(inf.threads(), key=lambda t: t.num)
print("harts visible to gdb: %d" % len(threads))

# The dump writes $pc and $priv of a hart it finds in the firmware (below).
# Keep each hart's values and put them back at the end, so a guest that was
# only slow carries on as before once gdb detaches: left at $sepc in M-mode,
# OpenSBI loops on traps and the guest looks hung.
saved_regs = {}
for t in threads:
    t.switch()
    regs = {}
    for r in ("pc", "priv"):
        try:
            regs[r] = int(gdb.parse_and_eval("$" + r))
        except gdb.error:
            pass
    saved_regs[t.num] = regs

for t in threads:
    t.switch()
    hart = t.num - 1
    print("=== hart %d ===" % hart)
    for expr in ("$pc", "$sp", "$ra", "$sstatus", "$scause", "$stval", "$sepc"):
        try:
            print("%s = %s" % (expr, gdb.parse_and_eval(expr)))
        except gdb.error as e:
            print("%s: unavailable (%s)" % (expr, e))
    try:
        gdb.execute("info registers")
    except gdb.error as e:
        print("info registers: %s" % e)
    # A hart stopped in the SBI firmware runs in M-mode, where gdb reads memory
    # untranslated and no kernel virtual address resolves: every hart of a
    # guest that powered off under -no-shutdown is there. Read through the
    # S-mode page table instead (QEMU's virtual priv register; satp still holds
    # the hart's address space). The end of the dump puts $priv back.
    try:
        if saved_regs[t.num].get("priv") == 3:
            gdb.execute("set $priv = 1")
            print("  hart in M-mode; reading memory as S-mode")
    except gdb.error as e:
        print("  (priv switch failed: %s)" % e)
    try:
        gdb.execute("bt 32")
    except gdb.error as e:
        print("bt: %s" % e)
    # A hart caught inside the SBI firmware (an ecall for an IPI or fence) still
    # holds its S-mode registers, so unwind from sepc to see who it called from.
    try:
        pcv = int(gdb.parse_and_eval("$pc"))
        sepc = int(gdb.parse_and_eval("$sepc")) & 0xffffffffffffffff
        if (pcv < 0xffffffc000000000 and sepc >= 0xffffffc000000000 and
                "pc" in saved_regs[t.num]):
            print("  hart in firmware; S-mode backtrace from sepc 0x%x:" % sepc)
            gdb.execute("set $pc = $sepc")
            try:
                gdb.execute("bt 32")
            finally:
                gdb.execute("set $pc = %d" % saved_regs[t.num]["pc"])
    except gdb.error as e:
        print("  (sepc backtrace failed: %s)" % e)
    # Name the lock a hart is spinning on and print its contents.
    try:
        fr = gdb.newest_frame()
        n = 0
        while fr is not None and n < 6:
            if fr.name() in ("kspinlock_lock", "interrupt_lock", "kspinlock_lock_irqsave"):
                for vn in ("l", "__spin"):
                    try:
                        lk = fr.read_var(vn)
                        print("  SPINNING on lock %s = %s" % (lk, lk.dereference()))
                        break
                    except Exception:
                        pass
                break
            fr = fr.older()
            n += 1
    except Exception as e:
        print("  (lock detail failed: %s)" % e)
    # If this hart is inside a channel destroy, dump the channel being drained:
    # a stale queue head the drain cannot remove is what spins it.
    try:
        fr = gdb.newest_frame()
        while fr is not None:
            if fr.name() in ("ksys_channel_destroy", "_channel_destroy"):
                try:
                    chp = fr.read_var("chp")
                    print("  DESTROY frame %s chp %s chid %d destroying %d flags 0x%x" %
                          (fr.name(), chp, int(chp["chid"]), int(chp["destroying"]),
                           int(chp["flags"])))
                    tt = gdb.lookup_type("thread_t").pointer()
                    for qn in ("reply_queue", "receive_queue"):
                        q = chp[qn]
                        first = q
                        n = 0
                        while int(q) != 0 and n < 8:
                            qt = q.cast(tt)
                            print("    %s[%d] thp %s type 0x%x pid %d tid %d state %d "
                                  "itf 0x%x flags 0x%x blocked_on %s next %s prev %s" %
                                  (qn, n, qt, int(qt["type"]), int(qt["process"]["pid"]),
                                   int(qt["tid"]), int(qt["state"]),
                                   int(qt["internal_flags"]), int(qt["flags"]),
                                   qt["blocked_on"], qt["next"]["thread"],
                                   qt["prev"]["thread"]))
                            q = qt["next"]["thread"]
                            n += 1
                            if int(q) == int(first):
                                break
                    print("    send_queue %s" % chp["send_queue"])
                except Exception as e:
                    print("  (destroy detail failed: %s)" % e)
                break
            fr = fr.older()
    except Exception as e:
        print("  (frame walk failed: %s)" % e)
    for f in ("pc_syscall", "pc_active_prp", "pc_ipicmds", "pc_dispatch",
              "pc_active_fpu", "pc_pending_preempt_prio", "pc_curthread"):
        try:
            print("pcpu_array[%d].%s = %s" %
                  (hart, f, gdb.parse_and_eval("pcpu_array[%d].%s" % (hart, f))))
        except gdb.error as e:
            print("pcpu_array[%d].%s: unavailable (%s)" % (hart, f, e))

# Use a hart with a kernel address space for the kernel-wide walk. A hart in
# user mode can have page tables that do not expose kernel virtual addresses.
kernel_view = False
for t in threads:
    t.switch()
    try:
        int(gdb.parse_and_eval("pcpu_array[0].pc_curthread"))
        kernel_view = True
        break
    except gdb.error:
        pass
if not kernel_view:
    print("kernel view: no hart maps kernel memory; the walk below is partial")

# need_to_run is the kernel's request to switch away from the running thread; a
# thread restarting its call while it stays set never leaves the kernel.
try:
    print("need_to_run = %s need_to_run_cpu = %s" %
          (gdb.parse_and_eval("need_to_run"), gdb.parse_and_eval("need_to_run_cpu")))
except gdb.error as e:
    print("need_to_run: unavailable (%s)" % e)

# Every live thread of every process: state, what it is blocked on, flags. All
# harts idle plus a non-READY thread here names the lost wakeup.
thread_walk_errors = 0
VECTOR_MAX = 0xffff - 1  # kernel/include/core/macros.h
VECTOR_BAD_MAX = 16  # a corrupt nentries must not use up the dump's time

def walk_error(msg):
    """Report lost thread detail: the footer then says DUMP INCOMPLETE."""
    global thread_walk_errors
    thread_walk_errors += 1
    print(msg)

RUNQ_MAX = 16

def dump_runq(thp):
    """The run list a READY thread should be on, in dispatch order, and
    whether the thread is linked into it. Its own try, so a damaged list does
    not hide the thread's PRIO line."""
    try:
        link = thp["link3_link"]
        # The list it was queued on (qprio): its priority can differ meanwhile.
        prio = int(thp["qprio"])
        head = thp["dpp"]["ready"][prio]["head"]
        off = int(gdb.parse_and_eval(
            "(unsigned long) &((thread_t *) 0)->link3_link"))
        q, order, n = head, [], 0
        while int(q) != 0 and n < RUNQ_MAX:
            qt = gdb.Value(int(q) - off).cast(
                gdb.lookup_type("thread_t").pointer())
            order.append("%d.%d" % (int(qt["process"]["pid"]), int(qt["tid"])))
            q = qt["link3_link"]["next"]
            n += 1
        more = " (truncated after %d)" % RUNQ_MAX if int(q) != 0 else ""
        dpp = thp["dpp"]
        # The ready bitmap has one to three levels, by NUM_PRI (kdispatch_t).
        try:
            levels = [f.name for f in dpp.dereference().type.strip_typedefs().fields()]
            if "mid" in levels:
                bit = (int(dpp["lo"][prio >> 6][(prio >> 3) & 7]) >> (prio & 7)) & 1
                bits = "bit %d hi %#x mid %#x" % (
                    bit, int(dpp["hi"]), int(dpp["mid"][prio >> 6]))
            elif "hi" in levels:
                bit = (int(dpp["lo"][prio >> 3]) >> (prio & 7)) & 1
                bits = "bit %d hi %#x" % (bit, int(dpp["hi"]))
            else:
                lo = int(dpp["lo"])
                bits = "bit %d lo %#x" % ((lo >> prio) & 1, lo)
        except gdb.error as e:
            walk_error("  READYQ bitmap unavailable: %s" % e)
            bits = "bit ?"
        print("  READYQ list at prio %d (priority %d, %s): %s%s" %
              (prio, int(thp["priority"]), bits,
               " ".join(order) or "(empty)", more))
        # prev points at whatever holds the pointer to this node: the list head
        # or the previous node's next. LINK3_REM leaves prev behind, so a stale
        # prev proves nothing; the node is linked only if that holder names it.
        prev = link["prev"]
        linked = int(prev) != 0 and int(prev.dereference()) == int(link.address)
        print("  READYQ tid %d: link %s prev %s next %s list head %s linked %d" %
              (int(thp["tid"]), link.address, prev, link["next"], head,
               int(linked)))
    except gdb.error as e:
        walk_error("  READYQ unavailable: %s" % e)

def vector_objects(vec, count, what):
    try:
        missing = count and not int(vec)
    except gdb.error as e:
        walk_error("%s unavailable: %s" % (what, e))
        return
    if missing:
        walk_error("%s has no slot array for %d entries" % (what, count))
        return
    if count > VECTOR_MAX:
        walk_error("%s claims %d entries, more than the %d a vector holds; "
                   "walking %d" % (what, count, VECTOR_MAX, VECTOR_MAX))
        count = VECTOR_MAX
    bad = 0
    slot_type = vec.type.target()
    for start in range(0, count, 128):
        if bad >= VECTOR_BAD_MAX:
            walk_error("%s abandoned at slot %d of %d" % (what, start, count))
            return
        length = min(128, count - start)
        try:
            block = (vec + start).cast(slot_type.array(length - 1).pointer()).dereference()
            block.fetch_lazy()
        except (AttributeError, gdb.error):
            block = None

        for i in range(length):
            if bad >= VECTOR_BAD_MAX:
                walk_error("%s abandoned at slot %d of %d" %
                           (what, start + i, count))
                return
            raw = None
            if block is not None:
                try:
                    raw = int(block[i])
                except gdb.error:
                    pass
            if raw is None:
                try:
                    raw = int(vec[start + i])
                except gdb.error as e:
                    bad += 1
                    walk_error("%s slot %d unreadable: %s" % (what, start + i, e))
                    continue
            # vector_lookup2: bit 0 marks free links; bit 1 tags live objects.
            if raw == 0 or raw & 1:
                continue
            if raw < 0xffffffc000000000:
                bad += 1
                walk_error("%s slot %d invalid pointer 0x%x" % (what, start + i, raw))
                continue
            yield gdb.Value(raw & ~3).cast(slot_type)

stuck_reply = []
reply_threads = []
try:
    pv = gdb.parse_and_eval("process_vector")
    nproc = int(pv["nentries"])
    pvec = pv["vector"]
    print("=== threads ===")
    for prp in vector_objects(pvec, nproc, "process vector"):
        prp = prp.cast(gdb.lookup_type("process_t").pointer())
        try:
            pid = int(prp["pid"])
            tv = prp["threads"]
            count = int(tv["nentries"])
            slots = tv["vector"]
        except gdb.error as e:
            walk_error("process %s thread vector unavailable: %s" % (prp, e))
            continue
        for thp in vector_objects(slots, count, "process %s threads" % prp):
            thp = thp.cast(gdb.lookup_type("thread_t").pointer())
            try:
                st = int(thp["state"])
                if st == 0:
                    continue  # dead
                if st > 20 or int(thp["process"]) != int(prp):
                    walk_error("proc %d thread %s damaged: state %d process %s" %
                               (pid, thp, st, thp["process"]))
                    continue
                print("proc %d (%s) tid %d state %d blocked_on %s flags 0x%x itf 0x%x" %
                      (pid, str(prp), int(thp["tid"]), st, thp["blocked_on"],
                       int(thp["flags"]), int(thp["internal_flags"])))
            except gdb.error as e:
                walk_error("proc %d thread %s unavailable: %s" % (pid, thp, e))
                continue
            try:
                if st == 2:  # READY on an idle hart: show where it is queued
                    print("  READY tid %d: runcpu %d runmask 0x%x prio %d dpp %s "
                          "next %s" %
                          (int(thp["tid"]), int(thp["runcpu"]),
                           int(thp["runmask"]), int(thp["priority"]),
                           thp["dpp"], thp["link3_link"]["next"]))
                if st == 2:
                    dump_runq(thp)
                if st in (1, 2):  # RUNNING or READY: where it is, and why it has this priority
                    reg = thp["reg"]
                    print("  PRIO tid %d: effective %d real %d msg_loan 0x%x "
                          "pend_loan %d pi_loan %d policy %d rr_ticks %d saved pc=0x%x "
                          "ra=0x%x sp=0x%x a0=0x%x a1=0x%x a2=0x%x a7=%d" %
                          (int(thp["tid"]), int(thp["priority"]),
                           int(thp["real_priority"]), int(thp["msg_loan"]),
                           int(thp["pend_loan"]), int(thp["pi_loan"]),
                           int(thp["policy"]),
                           # rr_ticks shares its storage with the sporadic
                           # ss_info pointer: only RR (2) and OTHER (3) have it.
                           int(thp["schedinfo"]["rr_ticks"])
                           if int(thp["policy"]) in (2, 3) else -1,
                           int(reg["pc"]) & 0xffffffffffffffff,
                           int(reg["gpr"][1]) & 0xffffffffffffffff,
                           int(reg["gpr"][2]) & 0xffffffffffffffff,
                           int(reg["gpr"][10]) & 0xffffffffffffffff,
                           int(reg["gpr"][11]) & 0xffffffffffffffff,
                           int(reg["gpr"][12]) & 0xffffffffffffffff,
                           int(reg["gpr"][17])))
                if st == 5:  # RECEIVE: blocked_on is the channel
                    # Healthy while arming the wait, and from a matcher
                    # taking the receiver until it is readied.
                    if int(thp["blocked_on"]) == 0:
                        print("  RECV thp %s has no channel" % thp)
                        continue
                    chp = thp["blocked_on"].cast(
                        gdb.lookup_type("channel_t").pointer())
                    print("  RECV chp %s chid %d proc %s send %s rcv %s reply %s "
                          "destroying %d" %
                          (chp, int(chp["chid"]), chp["process"],
                           chp["send_queue"], chp["receive_queue"],
                           chp["reply_queue"], int(chp["destroying"])))
                    # Walk the channel's reply queue (circular via link3_link).
                    first = chp["reply_queue"]
                    q = first
                    n = 0
                    while int(q) != 0 and n < 8:
                        qt = q.cast(gdb.lookup_type("thread_t").pointer())
                        print("    replyq[%d] thp %s pid %d tid %d state %d itf 0x%x "
                              "blocked_on %s" %
                              (n, qt, int(qt["process"]["pid"]), int(qt["tid"]),
                               int(qt["state"]), int(qt["internal_flags"]),
                               qt["blocked_on"]))
                        q = qt["next"]["thread"]
                        n += 1
                        if int(q) == int(first):
                            break
                elif st == 6:  # REPLY: blocked_on is the connection
                    reply_threads.append(thp)
                    # A wakeup clears blocked_on while the state is still REPLY.
                    if int(thp["blocked_on"]) == 0:
                        stuck_reply.append(thp)
                        print("  REPLYWAIT thp %s has no connection" % thp)
                    else:
                        cop = thp["blocked_on"].cast(
                            gdb.lookup_type("connect_t").pointer())
                        print("  REPLYWAIT thp %s cop %s scoid %d channel %s syscall 0x%x "
                              "restart %s state-of-server-link %s" %
                              (thp, cop, int(cop["scoid"]), cop["channel"],
                               int(thp["syscall"]), thp["restart"],
                               thp["args"]["ms"]["server"]))
                    try:
                        print("  REPLYWAIT msg: %s" % thp["args"]["msbuff"]["buff"])
                    except Exception as e:
                        walk_error("  (msg detail failed: %s)" % e)
            except Exception as e:
                walk_error("  (detail failed: %s)" % e)
except gdb.error as e:
    walk_error("thread walk failed: %s" % e)

# CONFIG_DEBUG_INJECT builds record every IPC write of blocked_on: print the
# newest events and, for each thread found REPLY-blocked with a NULL blocked_on,
# every recorded event that touched it.
try:
    ring = gdb.parse_and_eval("ipc_blk_ring")
    nring = int(gdb.parse_and_eval("sizeof(ipc_blk_ring)/sizeof(ipc_blk_ring[0])"))
    idx = int(gdb.parse_and_eval("ipc_blk_idx"))
    def ev(e):
        try:
            f = e["file"].string().split("/")[-1]
        except Exception:
            f = "?"
        return ("t=%d cpu%d %s:%d thp %s state %d itf 0x%x blocked_on %s" %
                (int(e["t"]), int(e["cpu"]), f, int(e["line"]), e["thp"],
                 int(e["state"]), int(e["itf"]), e["blocked_on"]))
    print("=== ipc blocked_on trace: %d events, newest 40 ===" % idx)
    for k in range(max(0, idx - 40), idx):
        print("  #%d %s" % (k, ev(ring[k % nring])))
    # Read the ring once and index it by thread: one pass per REPLY thread
    # would cost a full ring of target reads each.
    want = set(int(pt) for pt in reply_threads) | set(int(pt) for pt in stuck_reply)
    by_thp = {}
    if want:
        for k in range(max(0, idx - nring), idx):
            e = ring[k % nring]
            if int(e["thp"]) in want:
                by_thp.setdefault(int(e["thp"]), []).append((k, e))
    for pt in stuck_reply:
        print("=== trace for REPLY thread %s with NULL blocked_on ===" % pt)
        for k, e in by_thp.get(int(pt), []):
            print("  #%d %s" % (k, ev(e)))
    for pt in reply_threads:
        if pt in stuck_reply:
            continue
        print("=== trace for REPLY thread %s ===" % pt)
        for k, e in by_thp.get(int(pt), []):
            print("  #%d %s" % (k, ev(e)))
except gdb.error as e:
    print("ipc trace unavailable: %s" % e)

# The lifecycle ring of the same threads: readies, dequeues, state changes.
try:
    tring = gdb.parse_and_eval("thr_ring")
    ntr = int(gdb.parse_and_eval("sizeof(thr_ring)/sizeof(thr_ring[0])"))
    tidx = int(gdb.parse_and_eval("thr_idx"))
    want = set(int(pt) for pt in reply_threads)
    by_thp = {}
    if want:
        for k in range(max(0, tidx - ntr), tidx):
            e = tring[k % ntr]
            if int(e["thp"]) in want:
                by_thp.setdefault(int(e["thp"]), []).append((k, e))
    for pt in reply_threads:
        print("=== lifecycle trace for REPLY thread %s ===" % pt)
        for k, e in by_thp.get(int(pt), []):
            try:
                f = e["file"].string().split("/")[-1]
            except Exception:
                f = "?"
            print("  #%d t=%d cpu%d %s:%d state %d itf 0x%x ra %s" %
                  (k, int(e["t"]), int(e["cpu"]), f, int(e["line"]),
                   int(e["state"]), int(e["itf"]), e["ra"]))
except gdb.error as e:
    print("thread trace unavailable: %s" % e)

# Every thread on a sync wait chain must wait on a sync object (state MUTEX,
# CONDVAR or SEM). One that does not left the chain without being unlinked: its
# next/prev links are reused elsewhere, and a later waker can ready or hand a
# message to a thread that waits on nothing. A waiter that is still RUNNING
# while the chain lock is held is between sync_enqueue() and the
# unready_release() that stamps its state, a normal transition, not a leak.
try:
    chains = gdb.parse_and_eval("sync_chains")
    nch = int(gdb.parse_and_eval("sizeof(sync_chains)/sizeof(sync_chains[0])"))
    print("=== sync chains ===")
    for ci in range(nch):
        try:
            t = chains[ci]["head"]
            locked = int(chains[ci]["lock"]["owner_hart"]) != 0xff
            n = 0
            while int(t) != 0 and n < 256:
                tt = t.dereference()
                st = int(tt["state"])
                if st not in (13, 14, 17):
                    what = ("in flight (lock held, still RUNNING)"
                            if locked and st == 1 else "holds")
                    print("  chain %d %s thp %s pid %d tid %d state %d "
                          "wait_key %#x" %
                          (ci, what, t, int(tt["process"]["pid"]), int(tt["tid"]),
                           st, int(tt["args"]["mu"]["wait_key"])))
                t = tt["next"]["thread"]
                n += 1
        except gdb.error as e:
            print("  chain %d walk failed: %s" % (ci, e))
except gdb.error as e:
    print("sync chain walk unavailable: %s" % e)

# Passes through a potentially endless kernel loop (MARK_POTN_INF_LOOP in
# kernel/include/log.h), which counts them instead of writing to the console.
try:
    marks = int(gdb.parse_and_eval("potn_inf_loop_marks"))
    site = gdb.parse_and_eval("potn_inf_loop_site")
    print("=== spin marks: %d, last at %s ===" %
          (marks, site.string() if int(site) else "-"))
except gdb.error as e:
    print("spin marks unavailable: %s" % e)
# Put back what the dump changed. A hart left altered fails the dump: a
# guest resumed with it is no longer the guest that was dumped.
restored = True
for t in threads:
    t.switch()
    for r in ("priv", "pc"):
        if r in saved_regs.get(t.num, {}):
            try:
                gdb.execute("set $%s = %d" % (r, saved_regs[t.num][r]))
            except gdb.error as e:
                restored = False
                print("hart %d: restoring $%s failed: %s" % (t.num - 1, r, e))
if restored:
    print("registers restored on %d harts" % len(threads))
else:
    print("REGISTER RESTORE FAILED")
incomplete = []
if thread_walk_errors:
    incomplete.append("%d thread walk errors" % thread_walk_errors)
if not kernel_view:
    incomplete.append("no kernel view")
if not restored:
    incomplete.append("register restore failed")
if incomplete:
    print("DUMP INCOMPLETE: %d harts, %s" % (len(threads), ", ".join(incomplete)))
else:
    print("DUMP COMPLETE: %d harts" % len(threads))
end
