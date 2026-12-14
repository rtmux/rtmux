#!/usr/bin/env python3
"""Link a reference to each external function declared by RTMux's public headers."""
import argparse
import json
from pathlib import Path
import re
import shlex
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", required=True)
    parser.add_argument("--arch", choices=("riscv", "aarch64"), default="riscv")
    parser.add_argument("--libc", required=True)
    parser.add_argument("--ldso", required=True)
    args = parser.parse_args()
    headers = sorted(Path("include").rglob("*.h"))
    includes = "".join(f"#include <{p.relative_to('include')}>\n" for p in headers)
    cc = shlex.split(args.cc)
    clang = "clang" in subprocess.check_output(cc + ["--version"], text=True)
    arch_flags = ["-mcpu=cortex-a53"] if args.arch == "aarch64" else ["-march=rv64g", "-mabi=lp64d"]
    flags = cc + ["-Iinclude", "-Iinternal/include", "-fno-builtin", "-fPIC"] + arch_flags
    with tempfile.TemporaryDirectory() as tmp:
        source = Path(tmp, "probe.c")
        decls = Path(tmp, "prototypes")
        source.write_text(includes)
        if clang:
            ast = subprocess.check_output(flags + ["-Xclang", "-ast-dump=json",
                                                   "-fsyntax-only", str(source)], text=True)
            names = {n["name"] for n in json.loads(ast)["inner"]
                     if n.get("kind") == "FunctionDecl" and
                     n.get("storageClass") != "static" and not n.get("isImplicit")}
        else:
            subprocess.run(flags + ["-aux-info", str(decls), "-fsyntax-only", str(source)],
                           check=True)
            names = set()
            for line in decls.read_text().splitlines():
                if not line.startswith("/* include/") or "*/ extern " not in line:
                    continue
                # GCC prints a space before each parameter list. Skip a
                # parenthesized pointer declarator, as in void (*signal (...)) (...).
                prototype = line.split("*/ extern ", 1)[1]
                match = re.search(r"\b(\w+) \((?!\*)", prototype)
                if not match:
                    raise ValueError(f"unrecognized function declarator: {line}")
                names.add(match[1])
        if not names:
            raise ValueError("compiler emitted no public prototypes")
        refs = "".join(f"__typeof__(&{n}) const ref_{n} = &{n};\n" for n in sorted(names))
        source.write_text(includes + refs)
        link_flags = ["-Wl,-melf64lriscv"] if args.arch == "riscv" else []
        subprocess.run(flags + link_flags + ["-fuse-ld=lld", "-nostdlib", "-Wl,-shared", "-Wl,-z,defs",
                                str(source), args.libc, args.ldso,
                                "-o", str(Path(tmp, "probe.so"))], check=True)
        print(f"public prototypes: linked {len(names)} external function references")


if __name__ == "__main__":
    main()
