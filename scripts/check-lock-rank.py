#!/usr/bin/env python3
# RTMux is freely redistributable under the Apache License. See the file
# "LICENSE" for information on usage and redistribution of this file.
#
# SPDX-License-Identifier: Apache-2.0
"""Static lock-rank acquisition-order check over the real kernel source.

Complements CONFIG_LOCK_DEBUG (kernel/debug/lock-debug.c), which only catches an
inversion on a schedule that actually runs.  This gate reads the LOCK_CLASS_*
ranks from kernel/include/lock.h, resolves the class of every kspinlock_lock()
target from the kspinlock_init() sites, and walks each function to flag a nested
acquire that goes from a higher rank down to a lower one (a rank inversion) or a
cycle.

Scope and honesty:
  - Intra-procedural.  A lock held across a call into another function that
    acquires a second lock is not tracked here; runtime LOCK_DEBUG covers that.
  - Flow-insensitive.  The per-function scan is a straight-line walk, so a lock
    that is released on an early error path but still held on the fall-through
    path (unlock nested in a conditional, then a later acquire) is treated as
    released. Conversely, acquires in mutually exclusive branches can appear
    nested. Runtime LOCK_DEBUG checks the path that actually executes.  The guarantee here
    is "no inversion in straight-line / properly-nested acquire regions", not a
    sound whole-program proof.
  - Direct primitives, scheduler and timer-wheel macros, and the paired
    process vector helpers are modeled at their call sites.
  - Same-class distinct-instance nesting (two channels, two vec_slocks, the
    sync_lock_two turnstile pair, two per-hart dispatch locks) is NOT a rank
    inversion; it is collected and printed as an allowlist (-v) so a reviewer
    sees it was considered, matching the runtime checker which permits
    same-class distinct-instance acquires.
  - An acquire whose class cannot be resolved fails the gate (fail closed): it
    could mask a real inversion, so it must be annotated (ANNOTATIONS) or the
    resolver extended, never silently passed.

Exit status: non-zero on any rank inversion OR any unresolved acquire site.
"""

import os
import re
import sys
import tempfile

KERNEL = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                      "kernel")

# Acquire whose target class the resolver cannot reach on its own.  Keying an
# entry here is the documented "annotate" path; value is the LOCK_CLASS_* name.
ANNOTATIONS = {
    # remote_ipc is a file-scope anonymous struct in kernel/ipc/channel.c whose
    # .chp field is a channel_t*, so remote_ipc.chp->lock is a CHANNEL lock.
    "remote_ipc.chp->lock": "LOCK_CLASS_CHANNEL",
    # idle_pick_thread (kernel/core/idle.c) takes the dispatch locks with the
    # irqsave pair, which the SCHED_LOCK* wrappers do not cover: LOCAL_DPP and
    # its dpp are kdispatch_t, whose lock is a SCHED lock.
    "LOCAL_DPP->lock": "LOCK_CLASS_SCHED",
    "dpp->lock": "LOCK_CLASS_SCHED",
    # poison_slock (kernel/debug/poison-free.c) is declared with .class_id =
    # LOCK_CLASS_DEBUG, a leaf around the poisoned-page and thread rings.
    "poison_slock": "LOCK_CLASS_DEBUG",
    # copier_hold_slock (kernel/debug/inject.c) is declared with .class_id =
    # LOCK_CLASS_DEBUG, a leaf around the msg copier hold fixture's state.
    "copier_hold_slock": "LOCK_CLASS_DEBUG",
    # poison_hold_slock and grow_slock (kernel/debug/inject.c) are declared
    # with .class_id = LOCK_CLASS_DEBUG, leaves around the POISON_PROCESS slot
    # and the SOUL_GROW_CHECK arm.
    "poison_hold_slock": "LOCK_CLASS_DEBUG",
    "grow_slock": "LOCK_CLASS_DEBUG",
    # busy_slock (kernel/debug/inject.c) is declared with .class_id =
    # LOCK_CLASS_DEBUG, a leaf around the busy-return settle sample.
    "busy_slock": "LOCK_CLASS_DEBUG",
}

# As ANNOTATIONS, for an acquire target inside one function only: a bare
# parameter name means that lock there and nothing elsewhere.
# (function, expr) -> LOCK_CLASS_* name.
FUNC_ANNOTATIONS = {
    # sched_lock()/sched_unlock() (kernel/include/core/globals.h) are the
    # bodies of the SCHED_LOCK* wrappers: their parameter is a dispatch lock.
    ("sched_lock", "l"): "LOCK_CLASS_SCHED",
    ("sched_unlock", "l"): "LOCK_CLASS_SCHED",
    # channel_retire() (kernel/ipc/channel.c) takes the channel vector's lock
    # its destroyer passes: prp->vec_slock or global_channel_slock, PROCVEC.
    ("channel_retire", "chvec_lock"): "LOCK_CLASS_PROCVEC",
}

# Functions that take the lock their caller passes them, by argument position
# and parameter name. The class is resolved at each call site, from the
# caller's argument, and the acquire is checked there against what the caller
# holds; inside the function the parameter's acquire is not classed. Each
# holds that lock alone, which the walk below checks: no other lock may be
# taken while it is held. A NULL argument takes no lock, and a caller that
# passes on a parameter of its own is itself one of these functions.
LOCK_PARAM_FUNCS = {
    # vector_grow()/vector_add_grow() (kernel/object/vector.c) take the lock of
    # the vector they grow: a PROCVEC lock (vec_slock, process_vector_slock,
    # global_channel_slock) or intr_attach_slock (INTREVENT).
    "vector_grow": (2, "lock"),
    "vector_add_grow": (3, "lock"),
    # Macros that pass a lock argument on to one of them are classed at their
    # invocations; the call inside the macro's #define is not a site.
    "CONNECT_ATTACH_REGROW": (2, "lk"),
    "FIX_REGROW": (1, "lk"),  # the self-test's
}
LOCK_PARAM_CALL_RE = re.compile(
    r'\b(' + '|'.join(LOCK_PARAM_FUNCS) + r')\s*\(')

# Lock primitive / runtime checker itself — not lock consumers.  Excluded from
# the acquire scan but lock.h is still read for the enum ranks.
SKIP = {os.path.join("include", "lock.h"), os.path.join("debug", "lock-debug.c")}

PRIMITIVE_NAME = r'kspinlock_(?:lock(?:_irqsave)?|unlock(?:_irqrestore)?)'
PRIMITIVE_RE = re.compile(rf'\b({PRIMITIVE_NAME})\s*\(')
INIT_RE = re.compile(
    r'\bkspinlock_init\s*\(\s*&?\s*([^,]+?)\s*,\s*(LOCK_CLASS_\w+)\s*,')

# Lock wrappers in kernel/include/core/macros.h and kernel/time/timer-core.c.
# name -> (kind, class, fixed_instance_or_None).  A None instance uses the
# macro argument, so distinct dispatch objects stay distinct instances.
MACRO_LOCKS = {
    # The timer wheel aliases name the same instance as its direct irqsave
    # sites. Resolve its class from the timer_wheel_slock initialization.
    "WHEEL_LOCK":         ("acq:WHEEL_LOCK", None, "timer_wheel_slock"),
    "WHEEL_UNLOCK":       ("rel", None, "timer_wheel_slock"),
    "SCHED_LOCK_LOCAL":   ("acq", "LOCK_CLASS_SCHED", "LOCAL_DPP"),
    "SCHED_UNLOCK_LOCAL": ("rel", "LOCK_CLASS_SCHED", "LOCAL_DPP"),
    "SCHED_LOCK":         ("acq", "LOCK_CLASS_SCHED", None),
    "SCHED_UNLOCK":       ("rel", "LOCK_CLASS_SCHED", None),
}
# Longest-name-first so SCHED_LOCK_LOCAL wins over SCHED_LOCK.
MACRO_RE = re.compile(r'\b(' + '|'.join(
    sorted(MACRO_LOCKS, key=len, reverse=True)) + r')\s*\(([^;)]*)\)')


VEC_PAIR_NAME = r'vec_slocks_(?:un)?lock'
VEC_PAIR_RE = re.compile(rf'\b({VEC_PAIR_NAME})\s*\(')
LOCK_NAME_RE = re.compile(r'\b(?:' + '|'.join(
    (PRIMITIVE_NAME, VEC_PAIR_NAME, *MACRO_LOCKS, *LOCK_PARAM_FUNCS)) + r')\b')
# Only scan replacement lists, including backslash-continued lines.
DEFINE_RE = re.compile(r'^[ \t]*#[ \t]*define[ \t]+(\w+)(?:\([^()\n]*\))?'
                       r'((?:\\\n|[^\n])*)', re.M)


def in_define(text, off):
    """The name of the #define off lies in, continuation lines included, or
    None."""
    start = text.rfind('\n', 0, off) + 1
    while True:
        if re.match(r'\s*#\s*define\b', text[start:off]):
            return re.match(r'\s*#\s*define\s+(\w+)',
                            text[start:]).group(1)
        if start == 0 or not text[:start - 1].rstrip(' \t').endswith('\\'):
            return None
        start = text.rfind('\n', 0, start - 1) + 1


def c_files(kernel):
    for root, _dirs, files in os.walk(kernel):
        for f in files:
            if f.endswith((".c", ".h")):
                yield os.path.join(root, f)


def read(path):
    with open(path, encoding="utf-8", errors="replace") as fh:
        return fh.read()


C_LITERAL = r""""(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'"""
NONCODE = re.compile(r'//[^\n]*|/\*.*?\*/|' + C_LITERAL, re.S)


def mask_noncode(text, keep_literals=False):
    """Preserve offsets and newlines for scanning and source slices."""
    def replace(m):
        if keep_literals and not m[0].startswith('/'):
            return m[0]
        return re.sub(r'[^\n]', ' ', m[0])
    return NONCODE.sub(replace, text)


def parse_ranks(kernel):
    """LOCK_CLASS_* enum declaration order -> integer rank."""
    text = mask_noncode(read(os.path.join(kernel, "include", "lock.h")))
    m = re.search(r'enum\s+lock_class\s*\{(.*?)\}', text, re.S)
    if not m:
        sys.exit("check-lock-rank: cannot find enum lock_class")
    ranks, nxt = {}, 0
    for name in re.findall(r'\b(LOCK_CLASS_\w+)\b', m.group(1)):
        if name == "LOCK_CLASS_NR":
            continue
        ranks[name] = nxt
        nxt += 1
    return ranks


# lightweight type resolution

KEYWORDS = frozenset((
    "return", "sizeof", "if", "for", "while", "switch", "typedef", "do",
    "else", "case", "goto", "const", "static", "volatile", "unsigned",
    "signed", "struct", "union", "enum"))


def base_type(tok):
    return re.sub(r'^struct\s+', '', tok).strip()


def matched_brace(text, open_idx):
    depth, j = 0, open_idx
    while j < len(text):
        if text[j] == '{':
            depth += 1
        elif text[j] == '}':
            depth -= 1
            if depth == 0:
                return j
        j += 1
    return len(text)


def top_level_fields(body):
    """Split a struct body on top-level ';' (skip nested union/struct bodies)."""
    out, depth, cur = {}, 0, []
    for ch in body:
        if ch == '{':
            depth += 1
        elif ch == '}':
            depth -= 1
        if ch == ';' and depth == 0:
            line = ''.join(cur).strip()
            m = re.search(r'\b((?:struct\s+)?[A-Za-z_]\w*)\s*\*?\s*'
                          r'([A-Za-z_]\w*)\s*(?:\[[^\]]*\])?\s*$', line)
            if m:
                out[m.group(2)] = base_type(m.group(1))
            cur = []
        else:
            cur.append(ch)
    return out


def parse_struct_fields(files_text):
    """Returns (fields, aliases): (tag)->{field:type}, typedef_name->tag."""
    fields, aliases = {}, {}
    for text in files_text.values():
        # typedef struct tag name;   (alias only)
        for m in re.finditer(r'\btypedef\s+struct\s+([A-Za-z_]\w*)\s+'
                             r'([A-Za-z_]\w*)\s*;', text):
            aliases[m.group(2)] = m.group(1)
        # struct tag { ... }   and   typedef struct [tag] { ... } name;
        for m in re.finditer(r'\b(?:typedef\s+)?struct\s+([A-Za-z_]\w*)?\s*\{', text):
            tag = m.group(1)
            open_idx = m.end() - 1    # regex ends at the '{'
            close = matched_brace(text, open_idx)
            body = text[open_idx + 1:close]
            trailer = text[close + 1:close + 80]
            tm = re.match(r'\s*([A-Za-z_]\w*)\s*;', trailer)
            name = tag or (tm.group(1) if tm else None)
            if not name:
                continue
            fields.setdefault(name, {}).update(top_level_fields(body))
            if tag and tm:               # typedef struct tag { } name;
                aliases[tm.group(1)] = tag
    return fields, aliases


def parse_globals(text):
    """File-scope var -> base type (best effort, for arrays/objects locks index)."""
    g = {}
    depth = 0
    for line in text.split('\n'):
        depth += line.count('{') - line.count('}')
        if depth != 0:
            continue
        m = re.match(r'\s*(?:static\s+|const\s+|volatile\s+)*'
                     r'((?:struct\s+)?[A-Za-z_]\w*)\s*\*?\s*'
                     r'([A-Za-z_]\w*)\s*(?:\[[^\]]*\])?\s*[;=]', line)
        if m and m.group(1) not in ("return", "typedef"):
            g[m.group(2)] = base_type(m.group(1))
    return g


def parse_functions(text):
    """Yield (name, start, end, scope-vars) for each function body."""
    # A GCC attribute (static inline __attribute__((always_inline)) int f()) is
    # part of the declaration, never its name.
    for m in re.finditer(r'(^|\n)[A-Za-z_](?:[\w\s\*]|__attribute__\(\([^()]*\)\))*?'
                         r'\b(?!__attribute__\b)([A-Za-z_]\w*)\s*\('
                         r'([^;{]*?)\)\s*\{', text):
        name = m.group(2)
        i = text.index('{', m.end() - 1)
        j = matched_brace(text, i)
        body = text[i:j]
        # Build var->type from every "TYPE [*]var" occurrence in params + body.
        # A shared-type multi-declarator ("connect_t *cop, *cop_master") only
        # names the type once; the trailing "*var" continuations are caught by
        # the second pattern, which reuses the most recent declared type.
        scope = {}
        text2 = m.group(3) + ';' + body
        for d in re.finditer(
                r'\b((?:struct\s+)?[A-Za-z_]\w*)\s+\*?\s*([A-Za-z_]\w*)'
                r'\s*(?=[;,)=\[])', text2):
            t = d.group(1)
            if t in KEYWORDS:
                continue
            scope.setdefault(d.group(2), base_type(t))
        for d in re.finditer(
                r'\b((?:struct\s+)?[A-Za-z_]\w*)\s+((?:\*?\s*[A-Za-z_]\w*'
                r'\s*(?:=[^,;]+)?\s*,\s*)+)\*\s*([A-Za-z_]\w*)', text2):
            if d.group(1) not in KEYWORDS:
                scope.setdefault(d.group(3), base_type(d.group(1)))
        yield name, i, j, scope, body


class Resolver:
    def __init__(self, struct_fields, aliases, file_globals):
        self.sf = struct_fields
        self.al = aliases
        self.g = file_globals

    def canon(self, t):
        seen = set()
        while t in self.al and t not in seen:
            seen.add(t)
            t = self.al[t]
        return t

    def type_of(self, chain, scope):
        parts = re.split(r'->|\.', without_indices(chain))
        first = parts[0].strip()
        t = scope.get(first) or self.g.get(first)
        if t is None:
            return None
        for f in parts[1:]:
            t = self.sf.get(self.canon(t), {}).get(f.strip())
            if t is None:
                return None
        return self.canon(t)


def call_args(text, open_idx, source=None):
    """Scan masked text for delimiters and take argument spellings from source."""
    if source is None:
        source, text = text, mask_noncode(text)
    depth, start, args = 1, open_idx + 1, []
    for i in range(start, len(text)):
        ch = text[i]
        if ch in '([{':
            depth += 1
        elif ch in ')]}':
            depth -= 1
            if depth == 0:
                args.append(source[start:i].strip())
                return args
        elif ch == ',' and depth == 1:
            args.append(source[start:i].strip())
            start = i + 1
    return args


def normalize(expr):
    return expr.strip().lstrip('&').strip()


def lock_aliases(text, source=None):
    """Index file-local definitions. Conditional directives have no known value."""
    if source is None:
        source = mask_noncode(text, keep_literals=True)
        text = mask_noncode(source)
    aliases = {}
    depth = 0
    for m in re.finditer(r'^[ \t]*#[ \t]*(\w+)\b([^\n]*)', text, re.M):
        directive, rest = m.groups()
        if directive in ("if", "ifdef", "ifndef"):
            depth += 1
        elif directive == "endif":
            depth -= 1
        elif directive in ("define", "undef"):
            d = re.fullmatch(r'[ \t]+(\w+)(?:\(([^)\n]*)\))?(.*)', rest)
            if d:
                name, formal, _rhs = d.groups()
                rhs = source[m.start(2) + d.start(3):m.end(2)]
                # An unconditional undef restores the ordinary C identifier.
                # A conditional define *or undef* makes its meaning uncertain
                # until the next unconditional directive for this name.
                definition = (formal, rhs.strip()) if directive == "define" else None
                aliases.setdefault(name, []).append((m.start(), depth != 0, definition))
    return aliases


IDENT = r'[A-Za-z_]\w*'
MEMBER_PATH = rf'{IDENT}(?:(?:->|\.){IDENT})*'


def without_indices(expr):
    """Drop balanced subscripts for member-path and type lookup."""
    expr = mask_noncode(expr)
    while '[' in expr:
        expr, count = re.subn(r'\s*\[[^\[\]]*\]', '', expr)
        if not count:
            break
    return expr


def ungroup(expr):
    expr = expr.strip()
    while (expr.startswith('(') and expr.endswith(')') and
           call_args(expr, 0) == [expr[1:-1].strip()]):
        expr = expr[1:-1].strip()
    return expr


def simple_path(expr):
    """A name/member chain with optional address-of and redundant grouping."""
    expr = ungroup(expr)
    address = expr.startswith('&')
    if address:
        expr = ungroup(expr[1:])
    expr = re.sub(C_LITERAL + r'|\s*(->|\.)\s*', lambda m: m[1] or m[0], expr)
    while expr.startswith('('):
        grouped = re.fullmatch(r'(\(.*\))((?:->|\.).+)', expr, re.S)
        if not grouped:
            break
        base = ungroup(grouped[1])
        if not re.fullmatch(MEMBER_PATH, without_indices(base)):
            break
        expr = base + grouped[2]
    if re.fullmatch(MEMBER_PATH, without_indices(expr)):
        return ('&' if address else '') + expr
    return None


AMBIGUOUS = object()


def macro_at(aliases, name, invocation, offset):
    shadowed = False  # a conditional undef or function-like macro came later
    for pos, conditional, definition in reversed(aliases.get(name, ())):
        if pos > offset:
            continue
        if conditional and definition is None:
            shadowed = True
            continue
        if definition and definition[0] is not None and not invocation:
            if conditional:
                # An earlier object macro could still apply, or not: the
                # function-like one leaves a bare name alone.
                shadowed = True
                continue
            return None
        if conditional or (shadowed and definition is not None):
            return AMBIGUOUS
        return definition
    return None


INTEGER_LITERAL = re.compile(
    r'(0[xX][0-9a-fA-F]+|0[0-7]*|[1-9][0-9]*)'
    r'(?:[uU](?:ll|LL|[lL])?|(?:ll|LL|[lL])[uU]?)?')


def index_identity(index, aliases, offset):
    """Expand a whole-index chain of local object macros ending in an integer."""
    value = ungroup(index)
    seen = set()
    while re.fullmatch(IDENT, value):
        definition = macro_at(aliases, value, False, offset)
        if definition is None:
            return None if seen else index
        if definition is AMBIGUOUS or value in seen:
            return None
        seen.add(value)
        value = ungroup(definition[1])
    literal = INTEGER_LITERAL.fullmatch(value)
    if literal:
        digits = literal[1]
        if digits.lower().startswith('0x'):
            return str(int(digits, 16))
        return str(int(digits, 8 if digits.startswith('0') else 10))
    # Keep ordinary C indices opaque. A local macro inside a computed index
    # could change identity between calls, so comparing its spelling is unsafe.
    if seen or any(macro_at(aliases, m[1], m[2], offset) is not None
                   for m in re.finditer(rf'\b({IDENT})(\s*\()?', mask_noncode(value))):
        return None
    return index


def canonical_indices(expr, aliases, offset):
    if '[' not in expr:
        return expr
    parts = []
    depth = end = 0
    for bracket in re.finditer(r'[][]', mask_noncode(expr)):
        if bracket[0] == '[':
            if depth == 0:
                start = bracket.end()
                parts.append(expr[end:start])
            depth += 1
        else:
            if depth == 0:
                return None
            depth -= 1
            if depth == 0:
                index = index_identity(expr[start:bracket.start()], aliases, offset)
                if index is None:
                    return None
                parts.append(index)
                end = bracket.start()
    return None if depth else ''.join(parts) + expr[end:]


def lock_expr(expr, aliases, offset):
    """Return the address-preserving expression or None for unsupported aliases.

    Expand standalone file-local object aliases and one-parameter member
    accessors. Leave complex direct C operands to the existing class resolver.
    """
    seen = set()
    while True:
        expr = ungroup(expr)
        path = simple_path(expr)
        if path:
            expr = path
        names = re.finditer(rf'({IDENT})(\s*\()?', without_indices(expr))
        active = {}
        for token in names:
            name, invocation = token.groups()
            definition = macro_at(aliases, name, invocation, offset)
            if definition is AMBIGUOUS:
                return None
            if definition is not None:
                active[name] = definition
        if not active:
            return canonical_indices(expr, aliases, offset)
        m = re.fullmatch(rf'({IDENT})(?:\s*\((.*)\))?', expr, re.S)
        if not m or m[1] not in active or m[1] in seen:
            return None
        seen.add(m[1])
        formal, rhs = active[m[1]]
        if formal is not None:
            if not re.fullmatch(IDENT, formal.strip()) or m[2] is None:
                return None
            arg = simple_path(m[2])
            if not arg or arg.startswith('&'):
                return None
            rhs = re.sub(C_LITERAL + r'|\b(' + formal.strip() + r')\b',
                         lambda m: arg if m[1] else m[0], rhs)
        elif m[2] is not None:
            return None
        # No casts, arithmetic, calls, token pasting, or multiline bodies.
        expr = simple_path(rhs)
        if expr is None:
            return None


def analyze(kernel):
    """Walk the tree at kernel: (inversions, warnings, same_class,
    param_sites), param_sites listing lock classes resolved at helper call sites."""
    ranks = parse_ranks(kernel)
    sources = {p: mask_noncode(read(p), keep_literals=True) for p in c_files(kernel)}
    files_text = {p: mask_noncode(source) for p, source in sources.items()}
    struct_fields, aliases = parse_struct_fields(files_text)
    scan = {p: t for p, t in files_text.items()
            if os.path.relpath(p, kernel) not in SKIP}

    # class maps
    global_class = {}          # bare-ident lock -> LOCK_CLASS_*
    type_field_class = {}      # (base_type, field) -> LOCK_CLASS_*
    file_globals = {}

    for path, text in scan.items():
        file_globals[path] = parse_globals(text)

    # First pass: record globals-by-name from init sites (position independent).
    for path, text in scan.items():
        res = Resolver(struct_fields, aliases, file_globals[path])
        for _n, _s, _e, scope, body in parse_functions(text):
            for m in INIT_RE.finditer(body):
                expr, cls = normalize(m.group(1)), m.group(2)
                if re.fullmatch(r'[A-Za-z_]\w*', expr):
                    global_class[expr] = cls
                    continue
                if '->' in expr or '.' in expr:
                    field = re.split(r'->|\.', expr)[-1]
                    field = re.sub(r'\[[^\]]*\]', '', field).strip()
                    base = expr[:expr.rfind(field)].rstrip('.->')
                    t = res.type_of(base, scope)
                    if t:
                        type_field_class[(t, field)] = cls

    def classify(expr, scope, res, alias, func):
        expr = normalize(expr)
        if (func, expr) in FUNC_ANNOTATIONS:
            return FUNC_ANNOTATIONS[(func, expr)]
        if expr in ANNOTATIONS:
            return ANNOTATIONS[expr]
        if re.fullmatch(r'[A-Za-z_]\w*', expr):
            if expr in global_class:
                return global_class[expr]
            if expr in alias:
                return alias[expr]
            return None
        # A trailing field in a conditional or computed operand does not
        # identify the lock. Only infer a class from a plain member chain.
        member = re.fullmatch(rf'({MEMBER_PATH})(?:->|\.)({IDENT})', without_indices(expr))
        if not member:
            return None
        base, field = member.groups()
        t = res.type_of(base, scope)
        if t and (t, field) in type_field_class:
            return type_field_class[(t, field)]
        # vec_slock only exists on process_t today; fall back when the base type
        # cannot be resolved (e.g. kap->prp->vec_slock).  A resolved base of a
        # different type would have matched type_field_class above, so this
        # cannot silently misclassify an existing lock.
        if field == "vec_slock":
            return "LOCK_CLASS_PROCVEC"
        return None

    inversions = []
    warnings = []
    same_class = []
    param_sites = []

    for path, text in scan.items():
        res = Resolver(struct_fields, aliases, file_globals[path])
        line_at = lambda off: text.count('\n', 0, off) + 1
        rel = os.path.relpath(path, os.path.dirname(kernel))
        # A macro that passes a lock on is checked only where it is invoked,
        # which only a macro listed in LOCK_PARAM_FUNCS is.
        expr_aliases = lock_aliases(text, sources[path])
        for definition in DEFINE_RE.finditer(text):
            macro, rhs = definition.groups()
            # A bare name can alias a lock function just as a call can wrap it.
            for m in LOCK_NAME_RE.finditer(rhs):
                callee = m.group()
                line = line_at(definition.start(2) + m.start())
                if callee in LOCK_PARAM_FUNCS:
                    if macro not in LOCK_PARAM_FUNCS:
                        warnings.append(f"{rel}:{line}: macro {macro} passes a lock "
                                        f"to {callee} (list it in LOCK_PARAM_FUNCS)")
                elif macro not in MACRO_LOCKS:
                    warnings.append(f"{rel}:{line}: unmodeled lock macro {macro}")
        funcs = list(parse_functions(text))
        for func, start, end, scope, body in funcs:
            source = sources[path][start:end]

            def instance(arg, off, process=False):
                e = lock_expr(arg, expr_aliases, start + off)
                if e is None or (process and not simple_path(e)):
                    warnings.append(f"{rel}:{line_at(start + off)}: ambiguous or "
                                    f"unsupported lock expression '{arg}'")
                    return None
                if process:
                    if e.startswith('&'):
                        return e[1:] + ".vec_slock"
                    return e + "->vec_slock"
                return normalize(e)

            # local kspinlock_t* aliases: var = &something
            alias = {}
            for am in re.finditer(r'\b([A-Za-z_]\w*)\s*=\s*([^;]+;)', body):
                v = am.group(1)
                if v in scope and scope[v] == "kspinlock_t":
                    tgts = re.findall(r'&\s*([A-Za-z_][\w.\->\[\]]*)', am.group(2))
                    classes = {classify(t, scope, res, {}, func) for t in tgts}
                    classes.discard(None)
                    if len(classes) == 1:
                        alias[v] = classes.pop()

            held = []  # list of (rank, cls, inst, line, wrapper_acquire)
            # events: (offset, kind, cls_or_None, instance).  kspinlock sites
            # resolve their class here; macro sites carry a fixed class.
            events = []
            for m in PRIMITIVE_RE.finditer(body):
                if in_define(body, m.start()):
                    continue
                args = call_args(body, m.end() - 1, source)
                e = instance(args[0], m.start())
                if e is None:
                    continue
                kind = "rel" if m[1].startswith("kspinlock_unlock") else "acq"
                events.append((m.start(), kind, classify(e, scope, res, alias, func), e))
            for m in MACRO_RE.finditer(body):
                if in_define(body, m.start()):
                    continue
                kind, cls, fixed = MACRO_LOCKS[m.group(1)]
                inst = fixed or normalize(source[m.start(2):m.end(2)]).strip('()')
                if cls is None:
                    cls = classify(inst, scope, res, alias, func)
                events.append((m.start(), kind, cls, inst))
            for m in VEC_PAIR_RE.finditer(body):
                if in_define(body, m.start()):
                    continue
                callee = m.group(1)
                args = call_args(body, m.end() - 1, source)
                line = line_at(start + m.start())
                if len(args) != 2 or not all(args):
                    warnings.append(f"{rel}:{line}: expected two processes for {callee}")
                    continue
                # a == b takes just one lock. Distinct arguments denote
                # possible distinct instances, ordered by address at runtime.
                instances = (instance(arg, m.start(), process=True) for arg in args)
                for inst in dict.fromkeys(instances):
                    if inst is None:
                        continue
                    cls = classify(inst, scope, res, alias, func)
                    kind = "rel:pair"
                    if callee == "vec_slocks_lock":
                        kind = "acq:" + callee
                        param_sites.append(
                            f"{rel}:{line}: {callee} takes {cls}({ranks.get(cls)}) "
                            f"'{inst}' ({func})")
                    events.append((m.start(), kind, cls, inst))
            # A call that takes the lock it is passed: an acquire and release
            # of that lock at the call, classed from the argument here.
            own_param = LOCK_PARAM_FUNCS.get(func, (None, None))[1]
            for m in LOCK_PARAM_CALL_RE.finditer(body):
                callee = m.group(1)
                args = call_args(body, m.end() - 1, source)
                pos = LOCK_PARAM_FUNCS[callee][0]
                if callee == func or len(args) <= pos:
                    continue  # the definition, or a declaration
                if in_define(body, m.start()):
                    continue  # a macro's body: classed where it is invoked
                e = instance(args[pos], m.start())
                if e in (None, "NULL", "0"):
                    continue
                if e == own_param:
                    # Forwarded: taken here as this function's own parameter.
                    events.append((m.start(), "acq", None, e))
                    events.append((m.start() + 1, "rel", None, e))
                    continue
                cls = classify(e, scope, res, alias, func)
                line = line_at(start + m.start())
                param_sites.append(f"{rel}:{line}: {callee} takes "
                                   f"{cls or 'an unresolved lock'} '{e}' "
                                   f"({func})")
                events.append((m.start(), "acq:" + callee, cls, e))
                events.append((m.start() + 1, "rel", cls, e))
            events.sort(key=lambda e: e[0])

            for off, kind, cls, expr in events:
                line = line_at(start + off)
                # A lock passed to a function that takes it ("acq:callee").
                passed_to = kind[4:] if kind.startswith("acq:") else None
                if passed_to:
                    kind = "acq"
                if own_param and expr == own_param:
                    # Classed at the call sites; held alone (checked here,
                    # in both directions: nothing taken under it, and it
                    # taken under nothing).
                    if kind == "acq":
                        if held:
                            warnings.append(
                                f"{rel}:{line}: {func} takes its caller's "
                                f"lock '{expr}' while holding '{held[-1][2]}' "
                                f"(LOCK_PARAM_FUNCS)")
                        held.append((-1, "LOCK_PARAM", expr, line, False))
                    else:
                        held = [h for h in held if h[2] != expr]
                    continue
                if kind == "acq" and any(h[1] == "LOCK_PARAM" for h in held):
                    warnings.append(f"{rel}:{line}: '{expr}' taken while "
                                    f"{func} holds its caller's lock "
                                    f"'{own_param}' (LOCK_PARAM_FUNCS)")
                if kind in ("rel", "rel:pair"):
                    for i in range(len(held) - 1, -1, -1):
                        if held[i][2] == expr:
                            held.pop(i)
                            break
                    else:
                        if kind == "rel:pair":
                            continue  # an earlier conditional release consumed this pair
                        # alias/direct mismatch: drop nearest same-class
                        for i in range(len(held) - 1, -1, -1):
                            if held[i][1] == cls:
                                held.pop(i)
                                break
                    continue
                if cls is None:
                    warnings.append(f"{rel}:{line}: unresolved lock class for "
                                    f"'{expr}' (annotate in ANNOTATIONS)")
                    continue
                rank = ranks.get(cls)
                if rank is None:
                    warnings.append(f"{rel}:{line}: unknown class {cls}")
                    continue
                for hrank, hcls, hexpr, hline, wrapper_acquire in held:
                    if hcls == "LOCK_PARAM":
                        continue
                    if (passed_to or wrapper_acquire) and hexpr == expr:
                        inversions.append(
                            f"{rel}:{line}: recursive acquire: {passed_to or 'direct lock'} "
                            f"takes {cls} '{expr}', already held from "
                            f"{rel}:{hline}")
                    elif rank < hrank:
                        inversions.append(
                            f"{rel}:{line}: rank inversion: acquire {cls}"
                            f"({rank}) '{expr}' while holding {hcls}({hrank}) "
                            f"'{hexpr}' taken at {rel}:{hline}")
                    elif rank == hrank and hexpr != expr:
                        same_class.append(
                            f"{rel}:{line}: same-class nest {cls}: '{expr}' "
                            f"under '{hexpr}' ({rel}:{hline})")
                held.append((rank, cls, expr, line, passed_to in ("vec_slocks_lock", "WHEEL_LOCK")))

    return inversions, warnings, same_class, param_sites


# Self-test tree: sched_lock() takes its parameter l, which FUNC_ANNOTATIONS
# makes a SCHED lock, and inverted() takes a TURNSTILE lock through a local
# also named l while holding a SCHED lock. The annotation must not reach the
# second l, or the inversion is hidden as a same-class nest.
SELF_TEST = {
    "include/lock.h": "enum lock_class {\n"
                      "    LOCK_CLASS_UNCLASSIFIED = 0,\n"
                      "    LOCK_CLASS_TURNSTILE,\n"
                      "    LOCK_CLASS_SCHED,\n"
                      "    LOCK_CLASS_PROCVEC,\n"
                      "    LOCK_CLASS_TIMER,\n"
                      "    LOCK_CLASS_NR\n"
                      "};\n",
    "core/fixture.c": "static kspinlock_t t_lock, s_lock;\n"
                      "void fixture_init(void) {\n"
                      "    kspinlock_init(&t_lock, LOCK_CLASS_TURNSTILE, \"t\");\n"
                      "    kspinlock_init(&s_lock, LOCK_CLASS_SCHED, \"s\");\n"
                      "}\n"
                      "static inline void sched_lock(kspinlock_t *l) {\n"
                      "    kspinlock_lock(l);\n"
                      "}\n"
                      "void inverted(void) {\n"
                      "    kspinlock_t *l = &t_lock;\n"
                      "    kspinlock_lock(&s_lock);\n"
                      "    kspinlock_lock(l);\n"
                      "    kspinlock_unlock(l);\n"
                      "    kspinlock_unlock(&s_lock);\n"
                      "}\n"
                      "int vector_grow(void *v, unsigned i, kspinlock_t *lock) {\n"
                      "    kspinlock_lock(lock);\n"
                      "    kspinlock_unlock(lock);\n"
                      "    return 0;\n"
                      "}\n"
                      "void grows(void *v) {\n"
                      "    kspinlock_lock(&s_lock);\n"
                      "    (void) vector_grow(v, 0, &t_lock);\n"
                      "    kspinlock_unlock(&s_lock);\n"
                      "}\n"
                      "int vector_add_grow(void *v, void *o, unsigned i,\n"
                      "                    kspinlock_t *lock) {\n"
                      "    kspinlock_lock(&s_lock);\n"
                      "    kspinlock_lock(lock);\n"
                      "    kspinlock_unlock(lock);\n"
                      "    (void) vector_grow(v, i, lock);\n"
                      "    kspinlock_unlock(&s_lock);\n"
                      "    return 0;\n"
                      "}\n"
                      "void regrows(void *v) {\n"
                      "    kspinlock_lock(&t_lock);\n"
                      "    (void) vector_grow(v, 0, &t_lock);\n"
                      "    kspinlock_unlock(&t_lock);\n"
                      "}\n"
                      "void macro_grows(void *v) {\n"
                      "#define FIX_REGROW(v, lk) \\\n"
                      "    (void) vector_grow((v), 0, (lk))\n"
                      "    kspinlock_lock(&s_lock);\n"
                      "    FIX_REGROW(v, &t_lock);\n"
                      "    kspinlock_unlock(&s_lock);\n"
                      "}\n"
                      "void unlisted(void *v) {\n"
                      "#define FIX_UNLISTED(v, l) vector_grow((v), 0, (l))\n"
                      "    (void) FIX_UNLISTED(v, &t_lock);\n"
                      "}\n"
                      "#define FIX_FILE_SCOPE(v, l) vector_grow((v), 0, (l))\n",
    "core/aliases.c": """#if CONFIG_LOW
#define TARGET (&t_lock)
#else
#define TARGET (&timer_wheel_slock)
#endif
void conditional(void) {
    kspinlock_lock(&s_lock);
    kspinlock_lock(TARGET);
#undef TARGET
#define TARGET (&t_lock)
    kspinlock_lock(TARGET);
#if CONFIG_DROP
#undef TARGET
#endif
    kspinlock_lock(TARGET);
}
#define PICK(p, q) (&(p)->vec_slock)
#define COMPUTED(p) (lookup(p)->vec_slock)
void unsupported(process_t *a, process_t *b) {
    kspinlock_lock(PICK(a, b));
    kspinlock_lock(COMPUTED(a));
}
#define PROCESS (&p)
void by_address(process_t p) {
    vec_slocks_lock(PROCESS, (&(p)));
    kspinlock_lock(&p.vec_slock);
    kspinlock_unlock(&p.vec_slock);
    vec_slocks_unlock(&p, PROCESS);
    kspinlock_lock(&t_lock);
}
#define HELD (&t_lock)
#if CONFIG_FN
#define HELD(x) ((x)->lock)
#endif
void redefined(void) {
    kspinlock_lock(&s_lock);
    kspinlock_lock(HELD);
}
""",
    "core/wrappers.c": """#define TAKE kspinlock_lock
#define GROW vector_grow
#define PAIR vec_slocks_lock
#define WHEEL WHEEL_LOCK
void mixed(void) {
    WHEEL_LOCK();
    kspinlock_lock(&timer_wheel_slock);
    WHEEL_UNLOCK();
    kspinlock_unlock(&timer_wheel_slock);
    kspinlock_lock(&timer_wheel_slock);
    WHEEL_LOCK();
}
void balanced(void) {
    WHEEL_LOCK();
    kspinlock_unlock(&timer_wheel_slock);
    kspinlock_lock(&timer_wheel_slock);
    WHEEL_UNLOCK();
    kspinlock_lock(&t_lock);
}
void ambiguous(process_t *p) {
    kspinlock_lock(&s_lock);
    kspinlock_lock((flag ? &t_lock : &p->vec_slock));
}
""",
    "core/members.c": """#define lock(x) ((x)->lock)
void indexed(process_t *procs, fixture_t *obj, int i) {
    kspinlock_init(&obj->lock, LOCK_CLASS_TURNSTILE, "obj");
    kspinlock_lock(&procs[i].vec_slock);
    kspinlock_lock(&obj->lock);
}
""",
    "core/indices.c": """#define SLOT 0
#define lock(x) x
#if FLAG
#undef lock
#endif
void indexed(process_t *procs, fixture_t *obj) {
    kspinlock_init(&obj->lock, LOCK_CLASS_TURNSTILE, "obj");
    kspinlock_lock(&procs[SLOT].vec_slock);
    kspinlock_lock(&obj->lock);
}
void literals(process_t *procs, void *v) {
    kspinlock_lock(&procs['A'].vec_slock);
    vector_grow(v, 0, &procs['B'].vec_slock);
    vector_grow(v, 0, &procs['A'].vec_slock);
}
void alias_literal(process_t *procs, void *v) {
    kspinlock_lock(&procs[SLOT].vec_slock);
    vector_grow(v, 0, &procs[0].vec_slock);
}
void redefined(process_t *procs, void *v) {
    kspinlock_lock(&procs[SLOT].vec_slock);
#undef SLOT
#define SLOT 1
    vector_grow(v, 0, &procs[SLOT].vec_slock);
}
""",
    "core/pair.c": """#define CLIENT_LOCK(p) (&(p)->vec_slock)
#define LOW_ALIAS (&(t_lock))
#define WHEEL_LOCK() kspinlock_lock(&timer_wheel_slock)
#define WHEEL_UNLOCK() kspinlock_unlock(&timer_wheel_slock)
void pair(process_t *a, process_t *b, process_t *c) {
    kspinlock_init(&timer_wheel_slock, LOCK_CLASS_TIMER, "wheel");
    WHEEL_LOCK();
    vec_slocks_lock(a, b);
    WHEEL_UNLOCK();
    vector_grow(v, 0, CLIENT_LOCK((b)));
    kspinlock_lock(LOW_ALIAS);
    kspinlock_unlock(&t_lock);
    vec_slocks_unlock(a, b);
    kspinlock_lock(&c->vec_slock);
    vec_slocks_unlock(a, b);
    vector_grow(v, 0, CLIENT_LOCK(c));
    kspinlock_unlock(&c->vec_slock);
    vec_slocks_lock(a, (a));
    vec_slocks_unlock(a, a);
    kspinlock_lock(LOW_ALIAS);
    kspinlock_unlock(&t_lock);
#undef LOW_ALIAS
    vector_grow(v, 0, LOW_ALIAS);
}
void recursive(process_t *a) {
    kspinlock_lock(CLIENT_LOCK(a));
    vec_slocks_lock(a, a);
}
void wheel(void) {
    WHEEL_LOCK(); trace("WHEEL_UNLOCK()");
    kspinlock_lock(&t_lock);
    kspinlock_unlock(&t_lock);
    WHEEL_UNLOCK();
    kspinlock_lock(&t_lock);
}
void early_exit(process_t *a, process_t *b) {
    vec_slocks_lock(a, b);
    if (error) {
        vec_slocks_unlock(a, b);
        return;
    }
    kspinlock_lock(&t_lock);
}
void unlisted_pair(void) {
#define TAKE_PAIR(a, b) vec_slocks_lock(a, b)
}
#define A B
#define B A
void cyclic(void) {
    vector_grow(v, 0, A);
}
""",
}


def self_test():
    with tempfile.TemporaryDirectory() as tmp:
        kernel = os.path.join(tmp, "kernel")
        for name, text in SELF_TEST.items():
            path = os.path.join(kernel, name)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w", encoding="utf-8") as fh:
                fh.write(text)
        inversions, warnings, same, sites = analyze(kernel)
    # The second: a lock passed to vector_grow is classed at its call site.
    want = ["kernel/core/fixture.c:12: rank inversion: acquire "
            "LOCK_CLASS_TURNSTILE(1) 'l' while holding LOCK_CLASS_SCHED(2) "
            "'s_lock' taken at kernel/core/fixture.c:11",
            "kernel/core/fixture.c:23: rank inversion: acquire "
            "LOCK_CLASS_TURNSTILE(1) 't_lock' while holding "
            "LOCK_CLASS_SCHED(2) 's_lock' taken at kernel/core/fixture.c:22",
            # The third: a lock passed to vector_grow while already held.
            "kernel/core/fixture.c:37: recursive acquire: vector_grow takes "
            "LOCK_CLASS_TURNSTILE 't_lock', already held from "
            "kernel/core/fixture.c:36",
            # The fourth: a lock passed to a macro that passes it on, classed
            # where the macro is invoked.
            "kernel/core/fixture.c:44: rank inversion: acquire "
            "LOCK_CLASS_TURNSTILE(1) 't_lock' while holding "
            "LOCK_CLASS_SCHED(2) 's_lock' taken at kernel/core/fixture.c:43"]
    # And a function passed a lock takes it, or passes it on, under no lock
    # of its own.
    want_warn = [f"kernel/core/fixture.c:{n}: vector_add_grow takes its "
                 "caller's lock 'lock' while holding 's_lock' "
                 "(LOCK_PARAM_FUNCS)" for n in (29, 31)]
    # A macro that passes a lock on must be listed to be checked at all.
    want_warn += [f"kernel/core/fixture.c:{n}: macro {name} passes a lock "
                  "to vector_grow (list it in LOCK_PARAM_FUNCS)"
                  for n, name in ((48, "FIX_UNLISTED"),
                                  (51, "FIX_FILE_SCOPE"))]
    wrappers = "kernel/core/wrappers.c"
    for line, callee, held_line in ((7, "direct lock", 6), (11, "WHEEL_LOCK", 10)):
        want.append(f"{wrappers}:{line}: recursive acquire: {callee} takes "
                    f"LOCK_CLASS_TIMER 'timer_wheel_slock', already held from {wrappers}:{held_line}")
    want_warn += [f"{wrappers}:{line}: unmodeled lock macro {name}"
                  for line, name in ((1, "TAKE"), (3, "PAIR"), (4, "WHEEL"))]
    want_warn += [f"{wrappers}:2: macro GROW passes a lock to vector_grow (list it in LOCK_PARAM_FUNCS)",
                  f"{wrappers}:22: unresolved lock class for 'flag ? &t_lock : &p->vec_slock' "
                  "(annotate in ANNOTATIONS)"]
    members = "kernel/core/members.c"
    want.append(f"{members}:5: rank inversion: acquire LOCK_CLASS_TURNSTILE(1) 'obj->lock' "
                f"while holding LOCK_CLASS_PROCVEC(3) 'procs[i].vec_slock' taken at {members}:4")
    indices = "kernel/core/indices.c"
    want += [f"{indices}:9: rank inversion: acquire LOCK_CLASS_TURNSTILE(1) 'obj->lock' "
             f"while holding LOCK_CLASS_PROCVEC(3) 'procs[0].vec_slock' taken at {indices}:8",
             f"{indices}:14: recursive acquire: vector_grow takes LOCK_CLASS_PROCVEC "
             f"'procs['A'].vec_slock', already held from {indices}:12",
             f"{indices}:18: recursive acquire: vector_grow takes LOCK_CLASS_PROCVEC "
             f"'procs[0].vec_slock', already held from {indices}:17"]
    pair = "kernel/core/pair.c"
    for proc in ("a", "b"):
        inst = f"'{proc}->vec_slock'"
        want += [f"{pair}:8: rank inversion: acquire LOCK_CLASS_PROCVEC(3) {inst} "
                 f"while holding LOCK_CLASS_TIMER(4) 'timer_wheel_slock' taken at {pair}:7",
                 f"{pair}:11: rank inversion: acquire LOCK_CLASS_TURNSTILE(1) 't_lock' "
                 f"while holding LOCK_CLASS_PROCVEC(3) {inst} taken at {pair}:8"]
    for line, helper, proc, held_line in ((10, "vector_grow", "b", 8),
                                          (16, "vector_grow", "c", 14),
                                          (27, "vec_slocks_lock", "a", 26)):
        want.append(f"{pair}:{line}: recursive acquire: {helper} takes "
                    f"LOCK_CLASS_PROCVEC '{proc}->vec_slock', already held from {pair}:{held_line}")
    want.append(f"{pair}:31: rank inversion: acquire LOCK_CLASS_TURNSTILE(1) 't_lock' "
                f"while holding LOCK_CLASS_TIMER(4) 'timer_wheel_slock' taken at {pair}:30")
    want_warn.append(f"{pair}:23: unresolved lock class for 'LOW_ALIAS' (annotate in ANNOTATIONS)")
    want_warn += [f"{pair}:45: unmodeled lock macro TAKE_PAIR",
                  f"{pair}:50: ambiguous or unsupported lock expression 'A'"]
    aliases = "kernel/core/aliases.c"
    want += [f"{aliases}:11: rank inversion: acquire LOCK_CLASS_TURNSTILE(1) 't_lock' "
             f"while holding LOCK_CLASS_SCHED(2) 's_lock' taken at {aliases}:7",
             f"{aliases}:26: recursive acquire: direct lock takes LOCK_CLASS_PROCVEC "
             f"'p.vec_slock', already held from {aliases}:25"]
    want_warn += [f"{aliases}:{line}: ambiguous or unsupported lock expression '{expr}'"
                  for line, expr in ((8, "TARGET"), (15, "TARGET"), (20, "PICK(a, b)"),
                                     (21, "COMPUTED(a)"), (37, "HELD"))]
    pair_sites = [site for site in sites if "vec_slocks_lock takes" in site]
    want_sites = [f"{pair}:{line}: vec_slocks_lock takes LOCK_CLASS_PROCVEC(3) "
                  f"'{proc}->vec_slock' ({func})"
                  for line, proc, func in ((8, "a", "pair"), (8, "b", "pair"),
                                           (18, "a", "pair"), (27, "a", "recursive"),
                                           (37, "a", "early_exit"), (37, "b", "early_exit"))]
    want_sites.append(f"{aliases}:25: vec_slocks_lock takes LOCK_CLASS_PROCVEC(3) "
                      "'p.vec_slock' (by_address)")
    literal_nest = (f"{indices}:13: same-class nest LOCK_CLASS_PROCVEC: 'procs['B'].vec_slock' "
                    f"under 'procs['A'].vec_slock' ({indices}:12)")
    redefined_nest = (f"{indices}:24: same-class nest LOCK_CLASS_PROCVEC: 'procs[1].vec_slock' "
                      f"under 'procs[0].vec_slock' ({indices}:21)")
    if (sorted(s for s in same if s.startswith(indices + ":")) != sorted([literal_nest, redefined_nest])
            or sorted(inversions) != sorted(want) or sorted(warnings) != sorted(want_warn)
            or sorted(pair_sites) != sorted(want_sites)):
        print("check-lock-rank: self-test failed:")
        for s in sorted(inversions + warnings + same + pair_sites):
            print("  " + s)
        return False
    return True


def main():
    if not self_test():
        return 1
    inversions, warnings, same_class, param_sites = analyze(KERNEL)
    verbose = "-v" in sys.argv or "--verbose" in sys.argv
    print("Locks acquired at helper call sites:")
    for s in sorted(set(param_sites)):
        print("  " + s)
    print()
    if same_class and verbose:
        print("Same-class distinct-instance nests (allowlist — reviewed, "
              "must be address-ordered, e.g. sync_lock_two):")
        for s in sorted(set(same_class)):
            print("  " + s)
        print()
    if warnings:
        # Fail closed: an acquire whose class we cannot resolve could mask a
        # real inversion, so an unannotated site is a hard failure, not a note.
        print("Unresolved acquire sites (annotate in ANNOTATIONS or extend the "
              "resolver):")
        for w in sorted(set(warnings)):
            print("  " + w)
        print()
    if inversions:
        print("LOCK-RANK INVERSIONS:")
        for v in sorted(set(inversions)):
            print("  " + v)
    if inversions or warnings:
        print(f"\ncheck-lock-rank: FAIL ({len(set(inversions))} inversion(s), "
              f"{len(set(warnings))} unresolved site(s))")
        return 1
    print("check-lock-rank: ok (0 rank inversions, "
          f"{len(set(same_class))} same-class nest(s) [-v to list])")
    return 0


if __name__ == "__main__":
    sys.exit(main())
