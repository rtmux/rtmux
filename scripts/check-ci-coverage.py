#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Fail when a test or gate target in the Makefile is not run on every pull request.

Every `check-*` and `host-*` target, plus the standalone gates listed in
EXTRA, must be run by a workflow that a push or pull request triggers, or carry
an entry in WAIVERS saying why CI does not run it.  A target counts as run when
a `make` command in a `run:` step names it (matrix values and local composite
actions are expanded), or when such a target reaches it through Makefile
prerequisites and recursive $(MAKE) calls.  Other words in the workflow text,
such as job ids, `needs:` and descriptions, are not commands and never count.

A leg that cannot fail the workflow (`continue-on-error`, or a job or step with
an `if:` condition) is non-blocking.  A target that only non-blocking legs run
must be listed in EXPERIMENTAL with the reason, so a leg that is never promoted
stays visible.  Scheduled and manual workflows do not count at all.  An entry in
WAIVERS or EXPERIMENTAL that no longer matches what CI does is itself an error,
so the lists cannot rot.

The same holds for every QEMU mode in scripts/qemu-modes.txt: a covered target
must run it (`--mode X` in its recipe, a mode list it loops over, or a script it
calls), or the line carries "# waived: <reason>".
"""
import re
import sys
from pathlib import Path

MODE_ARG = re.compile(r"--mode[ =]([a-z][a-z0-9-]*)")
# The fields a line of scripts/qemu-modes.txt may carry (its header says what
# each means); qemu-regress.sh reads them with mode_has.
MODE_FIELDS = {
    "run", "timeout", "cpus", "min-cpus", "debug-inject", "instrumentation", "lkl-servers",
    "stall-detector", "syslog-small", "wake-probe", "rt-abuse", "ext4-seed", "fsd-archive",
    "netd-archive", "net-helpers", "poll-helper", "payload-helper", "fs-diff",
}
# The fields whose value qemu-regress.sh uses as a count (seconds, harts).
MODE_COUNTS = {"timeout", "cpus", "min-cpus"}
# The fields that may carry a value; every other field is a bare flag.
MODE_VALUED = MODE_COUNTS | {"run"}
ROOT = Path(__file__).resolve().parent.parent

# Standalone gates that do not follow the check-/host- naming.
EXTRA = {
    "driver-gate",
    "posix-profile-boot-probe",
    "lkl-profile-smoke",
    "qemu-regress",
    "tty-smoke",
    "verify",
}

# Dependency probes, not tests.
HELPERS = {
    "check-qemu-deps",
    "check-lkl-differential-deps",
    "check-style-deps",
}

# Targets CI deliberately does not run, with the reason.
WAIVERS = {
    "host-sanitize": "host sanitizer build does not compile yet (kernel/xfer/length.c)",
    "host-fuzz": "libFuzzer campaign, run on demand rather than per push",
    "host-tools": "build step for the host tests, which CI runs through host-tests",
    "verify": "needs an opam Frama-C switch; see formal/framac/README.md",
    "check-trace-overhead": "compares timer-jitter runs and needs a quiet host; shared runners flake",
    "check-lkl-iommu-live": "needs QEMU with riscv-iommu-sys; the Ubuntu 24.04 runner ships 8.2",
    "check-laps": "repeats one suite mode for many laps; laps.yml runs it nightly",
    "check-soak": "runs for hours; soak.yml runs it on a self-hosted runner when one is named",
    "check-fdmem-scan-max": "opt-in roottask memory-pressure probe for a disposable guest",
}

# Targets only non-blocking legs run, with the reason the leg cannot gate yet.
# Remove an entry when its leg is promoted; the check fails until then.
EXPERIMENTAL = {
    "check-smp-invariants": "the 8-hart guest starves on a 4 vCPU runner and has stalled in ipc-contention",
    "check-lock-debug": "boots 8 harts with both debug configurations, as smp-invariants does",
    "check-guest-misc": "promote once the serial-unblock handshake has held on runners",
    "check-hart-watchdog": "stalls harts on purpose with interrupts off",
    "check-debug-inject": "the setpgid-vs-reap, sporadic drop-at-block and capability sweep cases still fail at times",
    "check-leak-gate": "runs the suite three times; the timer storm has a wall-clock deadline",
    "check-reply-claim": "the IMTO sender exit fixture still misses its window at times under load",
    "check-lkl-trace": "the traced LKL guests hit their timeout on a 4 vCPU runner while still progressing",
    "check-rt-abuse": "the lateness behind the ordered events is timing on a shared runner",
    "check-rt-extra": "realtime modes with sub-second windows",
    "check-rt-instr": "the teardown-span ratio is a timing comparison inside one boot",
    "check-serial-priority": "bounds Ctrl-C to 100 ms of wall clock",
    "check-spawn-storm": "has hit its 600 s timeout on a runner",
    "check-trace-modes": "rebuilds an instrumented kernel per mode",
    "tty-smoke": "drives the console by wall-clock waits",
}


def is_test_target(name):
    return name not in HELPERS and (name.startswith(("check-", "host-")) or name in EXTRA)


def makefile_graph():
    """Return {target: set(targets it runs)} from prerequisites and $(MAKE)."""
    graph = {}
    current = []
    for line in (ROOT / "Makefile").read_text(encoding="utf-8").splitlines():
        m = re.match(r"([A-Za-z0-9_.% -]+?)\s*:(?![=])(.*)", line)
        if m and not line.startswith("\t") and "=" not in line.split(":")[0]:
            current = [t for t in m.group(1).split() if "%" not in t]
            deps = re.sub(r"\$\([^)]*\)", " ", m.group(2).split("#")[0]).split()
            for t in current:
                graph.setdefault(t, set()).update(deps)
        elif line.startswith("\t") and current:
            if "$(MAKE)" in line:
                sub = re.findall(r"(?<![\w-])((?:check|host)-[\w-]+)", line)
                for t in current:
                    graph.setdefault(t, set()).update(sub)
        elif line.strip() == "":
            current = []
    return graph


def makefile_modes():
    """Return {mode: set(targets whose recipe runs it)}.

    A recipe runs a mode by `--mode X`, by referencing a `*_MODES` word list
    (words are `mode` or `mode:timeout`), directly or through a `define` macro it
    expands, or by calling a shell script under scripts/ that has a line running
    qemu-regress.sh with `--mode X` (comments and other file types do not count).
    """
    text = (ROOT / "Makefile").read_text(encoding="utf-8").replace("\\\n", " ")
    defs = {}

    def take_define(m):
        defs[m.group(1)] = m.group(2)
        return ""

    text = re.sub(r"^define (\S+)\n(.*?)^endef\n", take_define, text, flags=re.M | re.S)
    variables = {}
    for line in text.splitlines():
        m = re.match(r"([A-Za-z_][A-Za-z0-9_]*)\s*[:?+]?=\s*(.*)", line)
        if m and not line.startswith("\t"):
            variables[m.group(1)] = m.group(2).split("#")[0].split()

    def runs_qemu(line):
        return "qemu-regress" in line or "run-qemu-modes" in line

    def refs_modes(line, depth=0):
        """Modes named by the *_MODES lists a QEMU-running recipe line expands."""
        found = set()
        for name in re.findall(r"\$\(([A-Za-z_][\w-]*)\)", line):
            if name.endswith("_MODES") and runs_qemu(line):
                found.update(w.split(":")[0] for w in variables.get(name, ()))
            elif name in defs and depth < 3:
                found.update(refs_modes(defs[name], depth + 1))
        return found

    def strip_comments(text):
        return "\n".join(l for l in text.splitlines() if not l.lstrip().startswith("#"))

    modes = {}
    current = []
    for line in text.splitlines():
        m = re.match(r"([A-Za-z0-9_.% -]+?)\s*:(?![=])", line)
        if m and not line.startswith("\t") and "=" not in line.split(":")[0]:
            current = [t for t in m.group(1).split() if "%" not in t]
        elif line.startswith("\t") and current:
            if line.lstrip().startswith(("#", "\t#")) or re.match(r"\t\s*@?\s*(echo|printf)\b", line):
                continue
            found = modes_in_calls([line])
            found |= refs_modes(line)
            for script in re.findall(r"scripts/([\w./-]+\.sh)", line):
                path = ROOT / "scripts" / script
                if path.exists() and script != "qemu-regress.sh":
                    body = strip_comments(path.read_text(encoding="utf-8")).replace("\\\n", " ")
                    found |= modes_in_calls(body.splitlines())
            for mode in found:
                modes.setdefault(mode, set()).update(current)
        elif line.strip() == "":
            current = []
    return modes


def modes_in_calls(lines):
    """--mode values on the lines that invoke qemu-regress."""
    return {m for line in lines if "qemu-regress" in line for m in MODE_ARG.findall(line)}


def registry_lines():
    """Return {mode: (waiver reason or None, field keys)} from scripts/qemu-modes.txt,
    whose lines are a mode, its fields (KEY or KEY=VALUE, keys from MODE_FIELDS) and
    an optional comment."""
    result = {}
    for line in (ROOT / "scripts/qemu-modes.txt").read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        body, _, comment = line.partition("#")
        name, *fields = body.split()
        if name in result:
            raise SystemExit(f"check-ci-coverage: mode {name}: listed twice")
        keys = set()
        counts = {}
        for field in fields:
            key, eq, value = field.partition("=")
            if key not in MODE_FIELDS or (eq and not value):
                raise SystemExit(f"check-ci-coverage: mode {name}: bad field '{field}'")
            if eq and key not in MODE_VALUED:
                raise SystemExit(f"check-ci-coverage: mode {name}: '{key}' takes no value")
            if key in MODE_COUNTS and not re.fullmatch(r"[1-9][0-9]*", value):
                raise SystemExit(f"check-ci-coverage: mode {name}: '{field}' needs a count")
            if key in keys:
                raise SystemExit(f"check-ci-coverage: mode {name}: field {key} given twice")
            keys.add(key)
            if key in MODE_COUNTS:
                counts[key] = int(value)
        if "cpus" in counts and "min-cpus" in counts and counts["min-cpus"] > counts["cpus"]:
            raise SystemExit(f"check-ci-coverage: mode {name}: min-cpus={counts['min-cpus']} "
                             f"is over cpus={counts['cpus']}")
        m = re.match(r"\s*waived:(.*)", comment)
        reason = m.group(1).strip() if m else None
        if reason == "":
            raise SystemExit(f"check-ci-coverage: mode {name}: empty waiver reason")
        result[name] = (reason, keys)
    return result


def registry():
    """Return {mode: waiver reason or None} from scripts/qemu-modes.txt."""
    return {name: reason for name, (reason, _) in registry_lines().items()}


def qemu_regress_modes():
    """Mode names qemu-regress.sh dispatches on: the arms of its `case "$MODE" in`
    blocks (nested case/esac pairs are skipped over), and the modes whose
    scripts/qemu-modes.txt line has a run field when the script reads that field
    (`mode_has run`), which gives them the standard markers. A `"$MODE" = "x"` test
    is not counted: it can survive, or sit in a comment, after the mode's arm is
    removed."""
    text = (ROOT / "scripts/qemu-regress.sh").read_text(encoding="utf-8")
    found = set()
    if re.search(r"^[^#\n]*\bmode_has run\b", text, re.M):
        found.update(name for name, (_, keys) in registry_lines().items() if "run" in keys)
    depth = 0
    for line in text.splitlines():
        if depth == 0:
            if re.match(r'\s*case "\$MODE" in\s*$', line):
                depth = 1
            continue
        if re.match(r"\s*case\b.*\bin\s*$", line):
            depth += 1
        elif re.match(r"\s*esac\b", line):
            depth -= 1
        elif depth == 1:
            arm = re.match(r"\s*([a-z][a-z0-9|*_-]*)\)", line)
            if arm:
                found.update(m for m in arm.group(1).split("|") if re.fullmatch(r"[a-z][a-z0-9-]*", m))
    return found


def reachable(graph, roots):
    seen = set()
    stack = list(roots)
    while stack:
        name = stack.pop()
        if name in seen:
            continue
        seen.add(name)
        stack.extend(graph.get(name, ()))
    return seen


GATING_EVENTS = {"push", "pull_request", "pull_request_target", "merge_group"}
BLOCKING, NONBLOCKING = "blocking", "non-blocking"
MATRIX_REF = re.compile(r"\$\{\{\s*matrix\.([\w-]+)\s*\}\}")
ANY_EXPR = re.compile(r"\$\{\{.*?\}\}")


def load_yaml(path):
    try:
        import yaml
    except ImportError:
        raise SystemExit("check-ci-coverage: needs PyYAML (apt install python3-yaml)")
    return yaml.safe_load(path.read_text(encoding="utf-8")) or {}


def triggers(doc):
    on = doc.get("on", doc.get(True))  # YAML 1.1 reads a bare `on` key as True
    if isinstance(on, str):
        return {on}
    return set(on or ())


def matrix_entries(job):
    """One dict per leg, by GitHub's rules: the cross product of the axes less
    the `exclude` matches; an `include` entry extends every leg whose axis values
    it does not overwrite, or becomes a leg of its own when it fits none."""
    matrix = (job.get("strategy") or {}).get("matrix")
    if not isinstance(matrix, dict):
        return [{}]
    axes = {k: v if isinstance(v, list) else [v]
            for k, v in matrix.items() if k not in ("include", "exclude")}
    entries = [{}]
    for key, values in axes.items():
        entries = [dict(e, **{key: v}) for e in entries for v in values]
    for ex in matrix.get("exclude") or ():
        entries = [e for e in entries if any(e.get(k) != v for k, v in ex.items())]
    if not axes:
        entries = []
    added = []
    for inc in matrix.get("include") or ():
        fits = [e for e in entries if all(e[k] == v for k, v in inc.items() if k in axes)]
        for e in fits:
            e.update(inc)
        if not fits:
            added.append(dict(inc))
    return entries + added or [{}]


def expand(value, entry):
    """Substitute matrix references; any other expression becomes a blank."""
    text = MATRIX_REF.sub(lambda m: str(entry.get(m.group(1), "")), str(value))
    return ANY_EXPR.sub(" ", text)


def truthy(value, entry):
    """continue-on-error is true, or a matrix reference that is true for this leg."""
    if isinstance(value, bool):
        return value
    refs = re.findall(r"\bmatrix\.([\w-]+)", str(value))
    if refs:
        return any(entry.get(r) in (True, "true") for r in refs)
    return str(value).strip() not in ("", "false")


def step_commands(steps, entry, blocking, out, depth=0):
    for step in steps or ():
        live = blocking and "if" not in step and not truthy(step.get("continue-on-error", False),
                                                            entry)
        if "run" in step:
            out.append((expand(step["run"], entry), BLOCKING if live else NONBLOCKING))
        uses = str(step.get("uses", ""))
        if uses.startswith("./.github/actions/") and depth < 3:
            action = ROOT / uses[2:] / "action.yml"
            if action.exists():
                runs = load_yaml(action).get("runs") or {}
                step_commands(runs.get("steps"), entry, live, out, depth + 1)


def workflow_commands():
    """[(shell text, BLOCKING or NONBLOCKING)] for every command a push or pull
    request runs; a reusable workflow is read through the job that calls it."""
    out = []

    def jobs(doc, blocking, depth=0):
        for job in (doc.get("jobs") or {}).values():
            for entry in matrix_entries(job):
                live = (blocking and "if" not in job
                        and not truthy(job.get("continue-on-error", False), entry))
                uses = str(job.get("uses", ""))
                if uses.startswith("./.github/workflows/") and depth < 3:
                    jobs(load_yaml(ROOT / uses[2:]), live, depth + 1)
                step_commands(job.get("steps"), entry, live, out)

    for path in sorted((ROOT / ".github/workflows").glob("*.yml")):
        doc = load_yaml(path)
        if triggers(doc) & GATING_EVENTS:
            jobs(doc, True)
    return out


def command_lines(text):
    """Shell lines with continuations joined and comments dropped."""
    lines = []
    for line in text.replace("\\\n", " ").splitlines():
        line = line.split(" #")[0].strip()
        if line and not line.startswith("#"):
            lines.append(line)
    return lines


def make_targets(lines):
    """Targets named on `make` command lines (not echoed, not options or variables),
    as (targets whose failure fails the step, targets a following `||` excuses)."""
    found, excused = set(), set()
    for line in lines:
        parts = re.split(r"(&&|\|\||;|\|)", line)
        for i in range(0, len(parts), 2):
            words = parts[i].split()
            while words and re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*=\S*", words[0]):
                words.pop(0)  # VAR=value prefix
            if not words or words[0] != "make":
                continue
            into = excused if i + 1 < len(parts) and parts[i + 1] == "||" else found
            skip = False
            for word in words[1:]:
                if skip:
                    skip = False
                elif word in ("-C", "-f", "-j", "-l", "-o", "-W"):
                    skip = True
                elif not word.startswith("-") and "=" not in word and "$" not in word:
                    into.add(word)
    return found, excused


def main():
    graph = makefile_graph()
    targets = {name for name in graph if is_test_target(name)}
    lines = {BLOCKING: [], NONBLOCKING: []}
    for text, kind in workflow_commands():
        lines[kind] += command_lines(text)
    hard, excused = make_targets(lines[BLOCKING])
    soft = set().union(*make_targets(lines[NONBLOCKING])) | excused
    blocking = reachable(graph, graph.keys() & hard)
    nonblocking = reachable(graph, graph.keys() & soft) - blocking
    covered = blocking | nonblocking
    errors = []
    for name in sorted(targets):
        if name in WAIVERS:
            if name in covered:
                errors.append(f"{name}: waived but now run by CI; drop the waiver")
        elif name in EXPERIMENTAL:
            if name in blocking:
                errors.append(f"{name}: a blocking leg now runs it; drop it from EXPERIMENTAL")
            elif name not in nonblocking:
                errors.append(f"{name}: listed in EXPERIMENTAL but no leg runs it")
        elif name in nonblocking:
            errors.append(f"{name}: only non-blocking legs run it (promote the leg, or list it "
                          "in EXPERIMENTAL with the reason)")
        elif name not in covered:
            errors.append(f"{name}: not run by any pull-request workflow (add it or waive it)")
    for name in sorted(WAIVERS.keys() | EXPERIMENTAL.keys()):
        if name not in targets:
            errors.append(f"{name}: entry for a target that no longer exists")
        elif name in WAIVERS and name in EXPERIMENTAL:
            errors.append(f"{name}: in both WAIVERS and EXPERIMENTAL")
    run_by = makefile_modes()
    from_workflows = modes_in_calls(lines[BLOCKING] + lines[NONBLOCKING])
    from_blocking = modes_in_calls(lines[BLOCKING])
    reg = registry()
    soft_modes = 0
    for mode, reason in sorted(reg.items()):
        is_covered = bool(run_by.get(mode, set()) & covered) or mode in from_workflows
        if is_covered and not (run_by.get(mode, set()) & blocking or mode in from_blocking):
            soft_modes += 1
        if reason is not None and is_covered:
            errors.append(f"mode {mode}: waived but now run by CI; drop the waiver")
        elif reason is None and not is_covered:
            errors.append(f"mode {mode}: not run by any covered target (wire it or waive it in "
                          "scripts/qemu-modes.txt)")
    dispatched = qemu_regress_modes()
    for mode in sorted(dispatched - reg.keys()):
        errors.append(f"mode {mode}: handled by qemu-regress.sh but missing from "
                      "scripts/qemu-modes.txt")
    for mode in sorted(reg.keys() - dispatched):
        errors.append(f"mode {mode}: listed in scripts/qemu-modes.txt but qemu-regress.sh has "
                      "no case arm for it")
    if errors:
        for err in errors:
            print(f"check-ci-coverage: {err}", file=sys.stderr)
        return 1
    waived_modes = sum(1 for r in reg.values() if r is not None)
    print(f"check-ci-coverage: ok ({len(targets)} targets, {len(WAIVERS)} waived, "
          f"{len(EXPERIMENTAL)} non-blocking; {len(reg)} modes, {waived_modes} waived, "
          f"{soft_modes} non-blocking)")
    return 0


def target_cases(verdict, registry_text, makefile):
    """Cases on how workflow text becomes target coverage."""
    global EXPERIMENTAL
    pr = "on: [pull_request]\n"
    umbrella = makefile + "check: check-run check-grp\n"
    step = "on: [pull_request]\njobs:\n  t:\n    steps:\n      - run: {}\n"
    matrix = (pr + "jobs:\n  t:\n    continue-on-error: ${{{{ matrix.experimental || false }}}}\n"
              "    strategy:\n      matrix:\n        include:\n"
              "          - run: make check-run\n"
              "          - run: make check-grp\n            experimental: {}\n"
              "    steps:\n      - run: ${{{{ matrix.run }}}}\n")
    action = {".github/actions/a/action.yml":
              "runs:\n  using: composite\n  steps:\n    - run: make check-run check-grp\n"}
    cases = [
        ("a matrix leg's run value is expanded", 0, matrix.format("false"), {}, None),
        ("a target only a non-blocking leg runs fails", 1, matrix.format("true"), {}, None),
        ("a listed non-blocking target passes", 0, matrix.format("true"), {"check-grp": "r"},
         None),
        ("an EXPERIMENTAL entry for a blocking target fails", 1, matrix.format("false"),
         {"check-grp": "r"}, None),
        ("a job id that names a target is not coverage", 1,
         pr + "jobs:\n  check:\n    steps:\n      - run: echo done\n", {}, umbrella),
        ("a description that names a target is not coverage", 1,
         pr + "jobs:\n  t:\n    steps:\n      - uses: x\n        with:\n"
         "          description: make check-run check-grp\n", {}, None),
        ("an echoed make line is not coverage", 1, step.format("echo make check-run check-grp"),
         {}, None),
        ("variables and options on a make line are skipped", 0,
         step.format("V=1 make -k -j4 check-run X=1 check-grp"), {}, None),
        ("a scheduled workflow is not coverage", 1,
         "on:\n  schedule:\n    - cron: '0 0 * * *'\njobs:\n  t:\n    steps:\n"
         "      - run: make check-run check-grp\n", {}, None),
        ("a job with an if: condition is non-blocking", 1,
         pr + "jobs:\n  t:\n    if: github.event_name == 'push'\n    steps:\n"
         "      - run: make check-run check-grp\n", {}, None),
        ("a make line excused by || is non-blocking", 1,
         step.format("make check-run check-grp || true"), {}, None),
        ("an excluded matrix leg is not coverage", 1,
         pr + "jobs:\n  t:\n    strategy:\n      matrix:\n        t: [check-run, check-grp]\n"
         "        exclude:\n          - t: check-grp\n"
         "    steps:\n      - run: make ${{ matrix.t }}\n", {}, None),
        ("an include entry extends the legs it fits", 0,
         pr + "jobs:\n  t:\n    strategy:\n      matrix:\n        t: [check-run]\n"
         "        include:\n          - t: check-run\n            u: check-grp\n"
         "    steps:\n      - run: make ${{ matrix.t }} ${{ matrix.u }}\n", {}, None),
        ("a local composite action's commands count", 0,
         pr + "jobs:\n  t:\n    steps:\n      - uses: ./.github/actions/a\n", {}, None),
    ]
    for what, want, flow, experimental, make in cases:
        EXPERIMENTAL = experimental
        rc, err = verdict(registry_text, make or makefile, flow=flow,
                          extra=action if "actions/a" in flow else None)
        EXPERIMENTAL = {}
        if (rc != 0) != bool(want):
            print(f"check-ci-coverage: self-test failed: {what}\n{err}", file=sys.stderr)
            return False
    return True


def self_test():
    """Prove the target and mode checks on a synthetic tree: each case must give its
    verdict."""
    import contextlib
    import io
    import tempfile

    global ROOT, WAIVERS, EXPERIMENTAL
    real_root, real_waivers, real_experimental = ROOT, WAIVERS, EXPERIMENTAL
    WAIVERS, EXPERIMENTAL = {}, {}
    makefile = (
        "all: x\n"
        "check-run: check-qemu-deps\n\t./scripts/qemu-regress.sh --mode wired --timeout 1\n"
        "check-grp: check-qemu-deps\n\t$(call run-qemu-modes,$(GRP_MODES),1)\n"
        "GRP_MODES = looped other:60\n"
    )
    workflow = "on: [pull_request]\njobs:\n  t:\n    steps:\n      - run: make check-run check-grp\n"
    qemu = ('case "$MODE" in\n    wired|looped|other|loose|waived-ok) ;;\nesac\n')

    def verdict(registry_text, make=makefile, script=qemu, flow=workflow, extra=None):
        global ROOT
        with tempfile.TemporaryDirectory() as tmp:
            ROOT = Path(tmp)
            (ROOT / "scripts").mkdir()
            (ROOT / ".github/workflows").mkdir(parents=True)
            (ROOT / "Makefile").write_text(make)
            (ROOT / ".github/workflows/w.yml").write_text(flow)
            for name, text in (extra or {}).items():
                (ROOT / name).parent.mkdir(parents=True, exist_ok=True)
                (ROOT / name).write_text(text)
            (ROOT / "scripts/qemu-regress.sh").write_text(script)
            (ROOT / "scripts/qemu-modes.txt").write_text(registry_text)
            err = io.StringIO()
            try:
                with contextlib.redirect_stderr(err), contextlib.redirect_stdout(io.StringIO()):
                    rc = main()
            except SystemExit as exc:  # a malformed registry stops the check
                rc = 1 if exc.code else 0
                err.write(str(exc.code))
            return rc, err.getvalue()

    base = "wired\nlooped\nother\n"
    try:
        cases = [
            (base + "loose # waived: not run here\nwaived-ok # waived: reason\n", 0,
             "a wired mode, a looped mode and waived modes pass"),
            (base + "loose\nwaived-ok # waived: reason\n", 1, "an unwired mode fails"),
            ("wired # waived: but CI runs it\nlooped\nother\nloose # waived: r\n"
             "waived-ok # waived: r\n", 1, "a waiver on a covered mode fails"),
            (base + "loose # waived: r\n", 1, "a mode the script handles but the registry lacks fails"),
            (base + "loose # waived: r\nwaived-ok # waived: r\nghost # waived: r\n", 1,
             "a registry mode the script does not handle fails"),
        ]
        listed = base + "loose # waived: r\nwaived-ok # waived: r\n"
        only_echo = makefile.replace(
            "$(call run-qemu-modes,$(GRP_MODES),1)", "echo $(GRP_MODES)")
        commented = makefile.replace(
            "./scripts/qemu-regress.sh --mode wired --timeout 1",
            "# ./scripts/qemu-regress.sh --mode wired --timeout 1")
        stale_arm = qemu.replace("wired|looped|other|loose|waived-ok",
                                 "looped|other|loose|waived-ok") + "# wired is handled elsewhere\n"
        one_char = qemu.replace("wired|", "wired|x|")
        cmp_only = qemu.replace("wired|looped", "looped") + 'if [ "$MODE" = "wired" ]; then :; fi\n'
        cmp_commented = qemu.replace("wired|looped", "looped") + '# [ "$MODE" = "wired" ]\n'
        other_tool = makefile.replace("./scripts/qemu-regress.sh --mode wired",
                                      "./tools/other --mode wired")
        cases += [
            (listed, 1, "a mode list that is only echoed is not coverage", only_echo, qemu),
            (listed, 1, "a commented-out invocation is not coverage", commented, qemu),
            (listed, 1, "another tool's --mode is not coverage", other_tool, qemu),
            (listed, 1, "a removed dispatch arm is caught despite a comment naming the mode",
             makefile, stale_arm),
            (listed, 1, "a one-letter mode missing from the registry is caught",
             makefile, one_char),
            (listed, 1, "a comparison alone is not a dispatch arm", makefile, cmp_only),
            (listed, 1, "a commented-out comparison is not a dispatch arm", makefile, cmp_commented),
            (base + "loose # not waived: r\nwaived-ok # waived: r\n", 1,
             "a comment that only mentions waived: is not a waiver", makefile, qemu),
            (base + "loose # waived:\nwaived-ok # waived: r\n", 1, "an empty waiver reason fails",
             makefile, qemu),
            ("wired fs-diff wake-probe\nlooped\nother\nloose fs-diff # waived: r\n"
             "waived-ok # waived: r\n", 0, "known fields before a waiver pass", makefile, qemu),
            (base + "loose fs-dif # waived: r\nwaived-ok # waived: r\n", 1,
             "an unknown field fails", makefile, qemu),
            (base + "loose fs-diff= # waived: r\nwaived-ok # waived: r\n", 1,
             "a field with an empty value fails", makefile, qemu),
            (listed.replace("wired", "wired timeout=60 cpus=4 min-cpus=2"), 0,
             "counts pass", makefile, qemu),
            (listed.replace("wired", "wired cpus=four"), 1, "a count that is no number fails",
             makefile, qemu),
            (listed.replace("wired", "wired timeout=0"), 1, "a zero count fails", makefile, qemu),
            (listed.replace("wired", "wired cpus"), 1, "a count without a value fails",
             makefile, qemu),
            (listed.replace("wired", "wired cpus=2 cpus=4"), 1, "a field given twice fails",
             makefile, qemu),
            (listed.replace("wired", "wired run run=other"), 1,
             "a field given bare and with a value fails", makefile, qemu),
            (listed.replace("wired", "wired fs-diff=1"), 1,
             "a value on a flag field fails", makefile, qemu),
            (listed.replace("wired", "wired wake-probe=yes"), 1,
             "any value on a flag field fails", makefile, qemu),
            (listed.replace("wired", "wired run=other"), 0,
             "a value on run passes", makefile, qemu),
            (listed.replace("wired", "wired cpus=2 min-cpus=4"), 1,
             "min-cpus over cpus fails", makefile, qemu),
            (listed.replace("wired", "wired cpus=4 min-cpus=4"), 0,
             "min-cpus equal to cpus passes", makefile, qemu),
            (listed + "loose # waived: r\n", 1, "a mode listed twice fails", makefile, qemu),
            (listed.replace("wired", "wired run"), 0,
             "a mode with a run field the script reads needs no arm", makefile,
             qemu.replace("wired|", "") + "if mode_has run; then :; fi\n"),
            (listed.replace("wired", "wired run"), 1,
             "a run field the script does not read is no dispatch", makefile,
             qemu.replace("wired|", "") + "# if mode_has run; then :; fi\n"),
        ]
        for case in cases:
            registry_text, want, what, *rest = case
            rc, err = verdict(registry_text, *rest)
            if (rc != 0) != bool(want):
                print(f"check-ci-coverage: self-test failed: {what}\n{err}", file=sys.stderr)
                return 1
        if not target_cases(verdict, base + "loose # waived: r\nwaived-ok # waived: r\n",
                            makefile):
            return 1
    finally:
        ROOT = real_root
        WAIVERS = real_waivers
        EXPERIMENTAL = real_experimental
    print("check-ci-coverage: self-test ok")
    return 0


if __name__ == "__main__":
    sys.exit(self_test() if sys.argv[1:] == ["--self-test"] else main())
