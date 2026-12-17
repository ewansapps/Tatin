#!/usr/bin/env python3
"""Génère loader/gen/xnu_names.h : noms des appels système BSD et des traps Mach
de XNU, extraits des tables du code source ouvert de XNU (syscalls.master et
syscall_sw.c). Sert uniquement à rendre les journaux lisibles."""
import re
import sys

xnu, out = sys.argv[1], sys.argv[2]

bsd = {}
for line in open(f"{xnu}/bsd/kern/syscalls.master"):
    m = re.match(r"^(\d+)\s+\S+\s+\S+\s+\{\s*[^(]*?\b(\w+)\s*\(", line)
    if m and (int(m.group(1)) not in bsd or bsd[int(m.group(1))] in ("nosys", "enosys")):
        bsd[int(m.group(1))] = m.group(2)

mach = {}
src = open(f"{xnu}/osfmk/kern/syscall_sw.c").read()
table = src[src.index("mach_syscall_name_table"):]
for m in re.finditer(r'/\*\s*(\d+)\s*\*/\s*"(\w+)"', table):
    if m.group(2) != "kern_invalid":
        mach[int(m.group(1))] = m.group(2)


def emit(name, d):
    n = max(d) + 1
    rows = ",\n".join(f'\t[{k}] = "{v}"' for k, v in sorted(d.items()))
    return f"#define {name.upper()}_COUNT {n}\nstatic const char *const {name}[{n}] = {{\n{rows}\n}};\n"


with open(out, "w") as f:
    f.write("/* Généré par tools/gen_names.py, ne pas éditer. */\n#pragma once\n")
    f.write(emit("bsd_names", bsd))
    f.write(emit("mach_names", mach))
print(f"{len(bsd)} appels BSD, {len(mach)} traps Mach")
