#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""rtmux-events: parse RTMux console logs against the event-line contract.

The vocabulary is the Events and Diagnostics tables of docs/event-format.md;
nothing here hard-codes a kind.

  parse   [LOG]         one NDJSON record per input line (stdin when LOG is
                        absent or "-"); every record keeps the raw line
  raw     [NDJSON]      the raw lines back, byte for byte
  summary [LOG]         per-category and per-kind counts, and the skipped count
  check   [--src DIR] [--baseline JSON]
                        the contract gate: every event-shaped line the kernel
                        and roottask sources print is in the doc, and the doc
                        still carries every kind and field of the baseline
"""

import argparse
import json
from collections import Counter
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DOC = ROOT / "docs/event-format.md"
BASELINE = ROOT / "tests/events/baseline.json"

# Roottask's console echo prefixes (servers/roottask/sys/root-log.c level_prefix).
RT_PREFIXES = (
    ("RT:E ", "err"),
    ("RT:W ", "warn"),
    ("RT   ", "info"),
    ("RT:D ", "dbg"),
    ("RT:T ", "trace"),
)
SOURCES = ("kernel", "roottask", "userland")

KEY = re.compile(r"[a-z][a-z0-9_]*")
# A kernel with more than one hart starts each write that opens a line with the
# printing hart's tag (kernel/printk/kprintf.c cpu_tag): 0-9, a-z, A-Z, then
# '?'. The later lines of a multi-line write and a crash dump's rows have none
# and are read as unprefixed lines.
HART_PREFIX = re.compile(r"\[([0-9a-zA-Z?])\] ")
RL_TRAILER = re.compile(
    r" \((?:(further) reports rate-limited|([0-9]+) suppressed, ([0-9]+) total)\)$")
TRUNC_TRAILER = " [truncated]"


# --- vocabulary -------------------------------------------------------------

def table_rows(text, section):
    """Body cells of the table under '## section': the row above the '| ---'
    rule is its header and is dropped with the rule."""
    rows, inside = [], False
    for line in text.splitlines():
        if line.startswith("## "):
            inside = line[3:].strip() == section
            continue
        if not inside or not line.startswith("|"):
            continue
        if line.startswith("| ---"):
            rows.pop()
            continue
        rows.append([c.strip() for c in line.strip().strip("|").split("|")])
    return rows


def unquote(cell):
    return cell.strip().strip("`")


def load_vocab(doc=DOC):
    """{(source, kind): {"category", "fields", "frozen"}} from the doc tables."""
    text = Path(doc).read_text(encoding="utf-8")
    vocab, errors = {}, []
    categories = {unquote(cells[0]) for cells in table_rows(text, "Categories")}
    for section, frozen in (("Events", True), ("Diagnostics", False)):
        for cells in table_rows(text, section):
            if len(cells) < 4:
                errors.append(f"{doc}: {section} row needs 4 cells: {cells}")
                continue
            kind, category, source = unquote(cells[0]), unquote(cells[1]), unquote(cells[2])
            fields = [unquote(f) for f in cells[3].split(",") if unquote(f) not in ("", "-")]
            if source not in SOURCES:
                errors.append(f"{doc}: {kind}: unknown source {source!r}")
            if category not in categories:
                errors.append(f"{doc}: {kind}: unknown category {category!r}")
            if (source, kind) in vocab:
                errors.append(f"{doc}: {kind}: listed twice for {source}")
            # Kernel and userland lines share the unprefixed console: one kind
            # can name only one of them.
            other = {"kernel": "userland", "userland": "kernel"}.get(source)
            if other and (other, kind) in vocab:
                errors.append(f"{doc}: {kind}: listed for both kernel and userland")
            vocab[(source, kind)] = {"category": category, "fields": fields, "frozen": frozen}
    return vocab, errors


# --- parsing ----------------------------------------------------------------

def parse_line(line, kinds_by_source):
    """The record for one raw line; kind is None for a line outside the vocabulary."""
    # The serial console ends a line CR LF, sometimes with the CR doubled; a CR
    # with no LF after it is part of the text, not an ending.
    body = line[:-1].rstrip("\r") if line.endswith("\n") else line
    source, level, hart = "kernel", None, HART_PREFIX.match(body)
    if hart:
        body = body[hart.end():]
        sources = ("kernel",)
    else:
        for prefix, lvl in RT_PREFIXES:
            if body.startswith(prefix):
                source, level, body = "roottask", lvl, body[len(prefix):]
                break
        sources = (source,) if source == "roottask" else ("kernel", "userland")
    rec = {"raw": line, "kind": None}
    match = None
    for src in sources:
        for kind, info in kinds_by_source.get(src, ()):
            if body == kind or body.startswith(kind + ":") or body.startswith(kind + " "):
                if match is None or len(kind) > len(match[1]):
                    match = (src, kind, info)
    if match is None:
        return rec
    src, kind, info = match
    rest = body[len(kind):]
    rest = rest[1:] if rest.startswith(":") else rest
    rec.update({"kind": kind, "category": info["category"], "source": src})
    if hart:
        rec["hart"] = hart.group(1)
    if level:
        rec["level"] = level
    if rest.endswith(TRUNC_TRAILER):
        rec["truncated"] = True
        rest = rest[: -len(TRUNC_TRAILER)]
    m = RL_TRAILER.search(rest)
    if m:
        rec["ratelimit"] = ({"further": "true"} if m.group(1)
                            else {"suppressed": m.group(2), "total": m.group(3)})
        rest = rest[: m.start()]
    words, fields = [], []
    for tok in (t for t in rest.split(" ") if t):  # space-separated only
        key, eq, value = tok.partition("=")
        if eq and KEY.fullmatch(key):
            fields.append([key, value])
        else:
            words.append(tok)
    if words:
        rec["words"] = words
    if fields:
        rec["fields"] = fields
    return rec


def kinds_index(vocab):
    out = {}
    for (src, kind), info in vocab.items():
        out.setdefault(src, []).append((kind, info))
    return out


def read_lines(path):
    """The input's lines with their endings, bytes kept exactly, one at a time.

    Streamed, so a soak log is never held whole. Only LF ends a line: a binary
    readline splits there alone (str.splitlines would also split at CR, FF,
    U+2028 ...).
    """
    src = sys.stdin.buffer if path in (None, "-") else open(path, "rb")
    try:
        for raw in src:
            yield raw.decode("utf-8", "surrogateescape")
    finally:
        if src is not sys.stdin.buffer:
            src.close()


def cmd_parse(args):
    vocab, errors = load_vocab(args.doc)
    if errors:
        return fail(errors)
    index = kinds_index(vocab)
    out = sys.stdout
    for n, line in enumerate(read_lines(args.log), 1):
        rec = {"line": n}
        rec.update(parse_line(line, index))
        out.write(json.dumps(rec, ensure_ascii=True) + "\n")
    return 0


def cmd_raw(args):
    out = sys.stdout.buffer
    src = sys.stdin if args.ndjson in (None, "-") else open(args.ndjson, encoding="ascii")
    with src:
        for rec_line in src:
            if rec_line.strip():
                out.write(json.loads(rec_line)["raw"].encode("utf-8", "surrogateescape"))
    return 0


def cmd_summary(args):
    vocab, errors = load_vocab(args.doc)
    if errors:
        return fail(errors)
    index = kinds_index(vocab)
    lines, skipped, cats, kinds = 0, 0, Counter(), Counter()
    for line in read_lines(args.log):
        lines += 1
        rec = parse_line(line, index)
        if rec["kind"] is None:
            skipped += 1
            continue
        cats[rec["category"]] += 1
        kinds[f'{rec["source"]}/{rec["kind"]}'] += 1
    print(f"lines {lines}")
    for cat in sorted(cats):
        print(f"category {cat} {cats[cat]}")
    for kind in sorted(kinds):
        print(f"kind {kind} {kinds[kind]}")
    print(f"skipped {skipped}")
    return 0


# --- source scan and contract check -----------------------------------------

# The print functions of each source, with the index of their format argument
# (kprintf_bounded and kprintf_emergency take a spin budget first,
# kprintf_rl_print its limiter counts, root_crash a file and line). Wrapper
# macros (LOGF_E, pr_err, DBGOUT, ...) are found in the sources and added.
EMITTERS = {
    "kernel": {"kprintf": 0, "kprintf_bounded": 1, "kprintf_emergency": 1,
               "KPRINTF_RATELIMITED": 0, "kprintf_rl_print": 2,
               "dbgprintf": 0, "crash_halt": 0},
    "roottask": {"root_err": 0, "root_warn": 0, "root_log": 0, "root_dbg": 0,
                 "root_trace": 0, "root_crash": 2},
}
# The functions that write bytes already formatted, with the index of their
# buffer. A buffer is not a format: it forwards what an emitter above wrote.
# A literal there would print console text the gate never reads, so it is
# refused; such a line belongs in kprintf.
RAW_EMITTERS = {"kernel": {"kprintf_raw": 0}}
SCAN_DIRS = {"kernel": ("kernel", "arch/riscv"), "roottask": ("servers/roottask",)}
IDENT_CALL = re.compile(r"\b([A-Za-z_][A-Za-z0-9_]*)\s*\(")
LITERAL = re.compile(r'"((?:[^"\\]|\\.)*)"')
WRAPPER = re.compile(r"#\s*define\s+([A-Za-z_][A-Za-z0-9_]*)\(\s*fmt\s*,\s*\.\.\.\s*\)(.*)")
PROTOTYPE = re.compile(r"\s*(?:const\s+)?(?:char|unsigned|int|size_t)\b")
FMT_CONV = re.compile(r"%[-#0 +]*[0-9*]*(?:\.[0-9*]+)?[hljztL]*[diouxXcspfeEgGaA%]")
FMT_KEY = re.compile(r"(?:^|\s)([a-z][a-z0-9_]*)=%")
CONT = "\x01"  # stands in for a backslash line continuation
DEFINE = re.compile(r"^[ \t]*#[ \t]*define\b(?:[^\n]*" + CONT + r"\n)*[^\n]*", re.M)
KIND_WORDS = re.compile(r"[A-Za-z][A-Za-z0-9_-]*(?: [A-Za-z][A-Za-z0-9_-]*)*")


# A string or character literal, an unterminated one running to the line end.
LITERAL_RE = r'"(?:[^"\\\n]|\\.)*"?|\'(?:[^\'\\\n]|\\.)*\'?'
LITERAL_TOKEN = re.compile(LITERAL_RE)


def mask_literals(text):
    """The text with the inside of every string and character literal blanked.

    Offsets are kept, so a call found in the masked text reads its arguments
    from the original; a name inside a literal is not a call.
    """
    return LITERAL_TOKEN.sub(lambda m: m.group(0)[0] + " " * (len(m.group(0)) - 1), text)


def skip_literal(text, i):
    """The index just past the string or character literal that starts at i."""
    quote, j, n = text[i], i + 1, len(text)
    while j < n and text[j] != quote and text[j] != "\n":
        j += 2 if text[j] == "\\" else 1
    return j + 1


TOKEN = re.compile(LITERAL_RE + r"|/\*.*?(?:\*/|\Z)|//[^\n]*|\\\n", re.S)


def c_tokens(text):
    """The source with comments blanked and line continuations marked.

    String and character literals are kept intact, so a "/*" inside a format
    does not open a comment; every newline is kept, so offsets map to lines.
    """
    def keep(m):
        tok = m.group(0)
        if tok[0] in "\"'":
            return tok
        if tok == "\\\n":
            return CONT + "\n"
        # A comment is whitespace to C: it never glues the tokens around it.
        return "\n" * tok.count("\n") or " "
    return TOKEN.sub(keep, text)


def call_args(text, i):
    """[(start, end)] of the arguments of the call whose '(' ends at i."""
    depth, start, res, n = 0, i, [], len(text)
    while i < n:
        c = text[i]
        if c in "\"'":
            i = skip_literal(text, i)
            continue
        if c in "([{":
            depth += 1
        elif c in ")]}":
            if depth == 0:
                res.append((start, i))
                return res
            depth -= 1
        elif c == "," and depth == 0:
            res.append((start, i))
            start = i + 1
        i += 1
    return res


ESCAPES = {"n": "\n", "t": "\t", "r": "\r", "\\": "\\", '"': '"', "'": "'"}
ESCAPE = re.compile(r"\\(.)")


def literal_value(arg):
    """The concatenated value of an argument made only of string literals, else None.

    The simple escapes are decoded, so a "\\n" inside a format ends a line.
    """
    if not arg.strip() or LITERAL.sub("", arg).strip():
        return None
    raw = "".join(m.group(1) for m in LITERAL.finditer(arg))
    return ESCAPE.sub(lambda e: ESCAPES.get(e.group(1), e.group(0)), raw)


def find_wrappers(defines, emitters):
    """Add every '#define NAME(fmt, ...)' that passes [PREFIX] fmt to an emitter.

    Repeats until nothing is added, so a wrapper of a wrapper is found too.
    Each wrapper is recorded as (format index 0, the prefix it adds).
    """
    prefixes = {name: "" for name in emitters}
    changed = True
    while changed:
        changed = False
        for define in defines:
            # One whole #define, continuation lines joined, so a do { } while
            # (0) body on the lines below its name is read too.
            m = WRAPPER.match(" ".join(define.split()))
            if not m or m.group(1) in emitters:
                continue
            for call in IDENT_CALL.finditer(mask_literals(m.group(2))):
                if call.group(1) not in emitters:
                    continue
                args = call_args(m.group(2), call.end())
                idx = emitters[call.group(1)]
                if len(args) <= idx:
                    continue
                arg = m.group(2)[args[idx][0]:args[idx][1]].strip()
                head = arg[: -len("fmt")].strip() if arg.endswith("fmt") else None
                pre = "" if head == "" else (literal_value(head) if head else None)
                if pre is None:
                    continue
                emitters[m.group(1)] = 0
                prefixes[m.group(1)] = prefixes[call.group(1)] + pre
                changed = True
                break
    return prefixes


def event_shape(fmt):
    """(kind, [keys]) for a format that prints a line of the event shape, else None.

    The shape: a format that starts with a letter and prints at least one
    key=%. The kind is the text before ':' when a ':' comes before the first
    conversion, else the leading words before the first conversion or key=
    (so "newkind pid %d cpu=%u" is kind "newkind pid"). A format that starts
    with anything else (a continuation fragment, an indented dump row, a bare
    conversion) is not an event line.
    """
    keys = FMT_KEY.findall(fmt)
    if not keys or not fmt[:1].isalpha():
        return None
    conv = FMT_CONV.search(fmt)
    first = conv.start() if conv else len(fmt)
    colon = fmt.find(":")
    if 0 <= colon < first:
        head = fmt[:colon]
    else:
        words = KIND_WORDS.match(fmt[: min(first, FMT_KEY.search(fmt).start())])
        head = words.group(0) if words else ""
        # A word glued to the conversion ("cpu%u") is the start of a value.
        if head and head == fmt[:first]:
            head = head.rsplit(" ", 1)[0] if " " in head else ""
    head = head.strip()
    # The kind words must end the kind: "RT> ..." has no kind.
    if not KIND_WORDS.fullmatch(head) or fmt[len(head):len(head) + 1] not in (":", " ", ""):
        return None
    return head, keys


def variant_id(fmt_line):
    """A format line's literal text: its key=%conv fields and other conversions
    dropped, spaces collapsed. It names the line across edits that only move
    it, and changes when the line's wording does."""
    text = re.sub(r"(?:^|\s)[a-z][a-z0-9_]*=" + FMT_CONV.pattern, " ", fmt_line)
    return " ".join(FMT_CONV.sub(" ", text).split())


def scan_sources(src_root):
    """({(source, kind): {"fields": set, "variants": {variant_id: set of fields},
    "sites": [path:line]}}, [errors])."""
    found, errors = {}, []
    for source, dirs in SCAN_DIRS.items():
        files = [p for d in dirs for p in sorted((Path(src_root) / d).rglob("*.[ch]"))]
        texts = {p: c_tokens(p.read_text(encoding="utf-8", errors="replace")) for p in files}
        spans = {p: define_spans(t) for p, t in texts.items()}
        texts = {p: t.replace(CONT, " ") for p, t in texts.items()}
        emitters = dict(EMITTERS[source])
        raw = RAW_EMITTERS.get(source, {})
        prefixes = find_wrappers([texts[p][a:b] for p in texts for a, b in spans[p]], emitters)
        for path, text in texts.items():
            in_define = spans[path]
            for m in IDENT_CALL.finditer(mask_literals(text)):
                name = m.group(1)
                idx = emitters.get(name, raw.get(name))
                if idx is None:
                    continue
                args = call_args(text, m.end())
                if len(args) <= idx:
                    continue
                arg = text[args[idx][0]:args[idx][1]]
                site = f"{path.relative_to(src_root)}:{text.count(chr(10), 0, m.start()) + 1}"
                fmt = literal_value(arg)
                if name in raw:
                    if fmt is not None:
                        errors.append(f"{site}: {name}() writes a literal the gate does not "
                                      f"read as a format; print it with kprintf")
                    continue
                if fmt is None:
                    # A prototype, a definition or a wrapper's own body passes a
                    # parameter; anything else hides its format from the gate.
                    if PROTOTYPE.match(arg) or any(a <= m.start() < b for a, b in in_define):
                        continue
                    errors.append(f"{site}: {name}() format is not a string literal; "
                                  f"the gate cannot inspect it")
                    continue
                # A format that prints several lines prints one event per line;
                # a wrapper's prefix opens only the first.
                for fmt_line in (prefixes.get(name, "") + fmt).split("\n"):
                    shape = event_shape(fmt_line)
                    if not shape:
                        continue
                    kind, keys = shape
                    ent = found.setdefault((source, kind),
                                           {"fields": set(), "variants": {}, "sites": []})
                    ent["fields"].update(keys)
                    ent["variants"].setdefault(variant_id(fmt_line), set()).update(keys)
                    ent["sites"].append(site)
    return found, errors


def define_spans(text):
    """[(start, end)] of every #define, continuation lines included."""
    return [m.span() for m in DEFINE.finditer(text)]


def check(doc, baseline_path, src_root):
    vocab, errors = load_vocab(doc)
    baseline = json.loads(Path(baseline_path).read_text(encoding="utf-8"))
    found, scan_errors = scan_sources(src_root)
    errors += scan_errors

    for (source, kind), ent in sorted(found.items()):
        row = vocab.get((source, kind))
        if row is None:
            errors.append(f"{ent['sites'][0]}: {source} prints kind {kind!r} with no row in "
                          f"{doc} (Events or Diagnostics)")
            continue
        if row["frozen"]:
            missing = sorted(ent["fields"] - set(row["fields"]))
            if missing:
                errors.append(f"{ent['sites'][0]}: {kind!r} prints field(s) {missing} its "
                              f"Events row does not list")

    events = {k: v for k, v in vocab.items() if v["frozen"]}
    for name, info in sorted(baseline["events"].items()):
        source, kind = name.split("/", 1)
        row = events.get((source, kind))
        if row is None:
            errors.append(f"baseline kind {name!r} is gone from the Events table of {doc}; "
                          f"the vocabulary is append-only")
            continue
        if row["category"] != info["category"]:
            errors.append(f"baseline kind {name!r} changed category "
                          f"{info['category']} -> {row['category']}")
        for field in info["fields"]:
            if field not in row["fields"]:
                errors.append(f"baseline field {name}.{field} is gone from its Events row")
        if source in SCAN_DIRS:
            ent = found.get((source, kind))
            if ent is None:
                errors.append(f"baseline kind {name!r} is no longer printed by the "
                              f"{source} sources")
                continue
            for field in info["fields"]:
                if field not in ent["fields"]:
                    errors.append(f"baseline field {name}.{field} is no longer printed")
            # A variant is one format's line, named by its literal text. Each
            # published variant must still be printed with all its fields, so
            # dropping a field from one of several sites fails even while
            # another site still prints that field.
            published = info.get("variants", {})
            for vid, fields in sorted(published.items()):
                cur = ent["variants"].get(vid)
                if cur is None:
                    errors.append(f"baseline variant {name} {vid!r} is no longer printed")
                    continue
                for field in fields:
                    if field not in cur:
                        errors.append(f"baseline variant {name} {vid!r} no longer prints "
                                      f"{field}")
            for vid, fields in sorted(ent["variants"].items()):
                new = sorted(set(fields) - set(published.get(vid, [])))
                if new:
                    errors.append(f"{name} variant {vid!r} prints {new}, not in "
                                  f"{baseline_path}: append it")
    for (source, kind), row in sorted(events.items()):
        published = baseline["events"].get(f"{source}/{kind}")
        if published is None:
            errors.append(f"Events row {source}/{kind} is not in {baseline_path}: append it "
                          f"(the baseline records what has been published)")
            continue
        for field in row["fields"]:
            if field not in published["fields"]:
                errors.append(f"Events field {source}/{kind}.{field} is not in "
                              f"{baseline_path}: append it")
    return vocab, errors


def cmd_check(args):
    vocab, errors = check(args.doc, args.baseline, args.src)
    if errors:
        return fail(errors)
    frozen = sum(1 for v in vocab.values() if v["frozen"])
    print(f"rtmux-events: ok ({frozen} event kinds, {len(vocab) - frozen} diagnostics)")
    return 0


def fail(errors):
    for e in errors:
        print(f"rtmux-events: {e}", file=sys.stderr)
    return 1


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--doc", default=str(DOC))
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("parse")
    p.add_argument("log", nargs="?")
    p = sub.add_parser("raw")
    p.add_argument("ndjson", nargs="?")
    p = sub.add_parser("summary")
    p.add_argument("log", nargs="?")
    p = sub.add_parser("check")
    p.add_argument("--src", default=str(ROOT))
    p.add_argument("--baseline", default=str(BASELINE))
    args = ap.parse_args()
    return {"parse": cmd_parse, "raw": cmd_raw, "summary": cmd_summary,
            "check": cmd_check}[args.cmd](args)


if __name__ == "__main__":
    sys.exit(main())
