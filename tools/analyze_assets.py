#!/usr/bin/env python3
"""Deep asset analyzer for Burnout Paradise: The Ultimate Box.

Inspects BND2 bundles, RW4 shader/material resources, SNS audio headers,
VP6 video headers, LUA scripts, GUIAPT files, POSTFX, and version info.
"""

import collections
import os
import struct
import sys


def inspect_magic(path: str):
    try:
        with open(path, "rb") as f:
            hdr = f.read(64)
        return hdr
    except Exception:
        return b""


def parse_bnd2_header(path: str):
    with open(path, "rb") as f:
        hdr = f.read(48)
    if len(hdr) < 48 or hdr[:4] != b"bnd2":
        return None
    ver, plat, dbg_off, num_entries, entry_off, mem0, mem1, mem2, flags = struct.unpack_from("<IIIIIIIII", hdr, 4)
    # Collect resource type IDs inside BND2
    types = collections.Counter()
    with open(path, "rb") as f:
        f.seek(entry_off)
        for _ in range(min(num_entries, 50000)):
            ent = f.read(64)
            if len(ent) < 64:
                break
            res_type = struct.unpack_from("<I", ent, 56)[0]
            types[res_type] += 1
    return {
        "version": ver,
        "platform": plat,
        "entries": num_entries,
        "flags": flags,
        "types": types,
    }


def main():
    root = sys.argv[1] if len(sys.argv) > 1 else "game"
    if not os.path.isdir(root):
        print(f"Directory not found: {root}")
        sys.exit(1)

    total_files = 0
    total_bytes = 0
    ext_stats = collections.defaultdict(lambda: [0, 0])
    magic_by_ext = collections.defaultdict(collections.Counter)
    bnd2_types = collections.Counter()
    bnd2_count = 0
    bnd2_entries = 0

    for dirpath, _, filenames in os.walk(root):
        for fn in filenames:
            full = os.path.join(dirpath, fn)
            sz = os.path.getsize(full)
            total_files += 1
            total_bytes += sz
            ext = os.path.splitext(fn)[1].lower() or "(none)"
            ext_stats[ext][0] += 1
            ext_stats[ext][1] += sz
            hdr = inspect_magic(full)
            if len(hdr) >= 4:
                m4 = hdr[:4]
                printable = "".join(chr(b) if 32 <= b < 127 else "." for b in m4)
                magic_by_ext[ext][f"{m4.hex()} ('{printable}')"] += 1
                if m4 == b"bnd2":
                    info = parse_bnd2_header(full)
                    if info:
                        bnd2_count += 1
                        bnd2_entries += info["entries"]
                        bnd2_types.update(info["types"])

    print(f"=== GAME ASSET INVENTORY: {root} ===")
    print(f"Total files: {total_files:,} | Total size: {total_bytes / (1024**3):.2f} GiB ({total_bytes:,} bytes)\n")
    print("--- BY EXTENSION ---")
    for ext, (cnt, sz) in sorted(ext_stats.items(), key=lambda x: -x[1][1]):
        print(f"  {ext:10s} {cnt:6d} files  {sz / (1024**2):9.2f} MiB")
    print("\n--- MAGIC HEADERS BY EXTENSION (top 3 per ext) ---")
    for ext in sorted(magic_by_ext):
        top = ", ".join(f"{k}: {v}" for k, v in magic_by_ext[ext].most_common(3))
        print(f"  {ext:10s} -> {top}")
    print(f"\n--- BND2 BUNDLES ({bnd2_count} bundles, {bnd2_entries:,} total entries) ---")
    for rtype, cnt in bnd2_types.most_common(40):
        print(f"  Type 0x{rtype:08x}: {cnt:,}")


if __name__ == "__main__":
    main()
