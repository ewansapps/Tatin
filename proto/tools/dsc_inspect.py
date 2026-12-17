#!/usr/bin/env python3
"""Affiche les mappings et la version des slide infos d'un dyld shared cache
(fichier principal + sous-caches). Lit uniquement les en-têtes documentés
dans dyld_cache_format.h (source ouverte de dyld)."""
import glob
import struct
import sys

PROT = lambda p: "".join(c if p & b else "-" for c, b in (("r", 1), ("w", 2), ("x", 4)))


def inspect(path):
    with open(path, "rb") as f:
        hdr = f.read(0x400)
        magic = hdr[:16].rstrip(b"\0").decode()
        map_off, map_cnt = struct.unpack_from("<II", hdr, 16)
        start, size, max_slide = struct.unpack_from("<QQQ", hdr, 224)
        mws_off, mws_cnt = struct.unpack_from("<II", hdr, 312)
        print(f"== {path.split('/')[-1]}  magic={magic!r} mappings={map_cnt} "
              f"withSlide@{mws_off:#x}x{mws_cnt}")
        if start:
            print(f"   sharedRegion {start:#x} size {size:#x} maxSlide {max_slide:#x}")
        for i in range(mws_cnt if mws_off else 0):
            f.seek(mws_off + i * 56)
            addr, sz, foff, si_off, si_sz, flags, maxp, initp = struct.unpack(
                "<QQQQQQII", f.read(56))
            ver = "-"
            if si_sz:
                f.seek(si_off)
                ver = struct.unpack("<I", f.read(4))[0]
            print(f"   {addr:#014x}-{addr + sz:#014x} file@{foff:#x} "
                  f"{PROT(initp)}/{PROT(maxp)} flags={flags:#x} slideinfo v{ver} "
                  f"({si_sz:#x} bytes)")


if __name__ == "__main__":
    base = sys.argv[1]
    for p in [base] + sorted(glob.glob(base + ".[0-9][0-9]")):
        inspect(p)
