#!/usr/bin/env python3
"""Deep PE32 binary analyzer for Burnout Paradise: The Ultimate Box.

Extracts PE headers, sections + Shannon entropy, imports (normal + delay-load),
exports, TLS callbacks, resources, debug info, relocations, and subsystem strings.
"""

import collections
import math
import os
import re
import struct
import sys
import json


def shannon_entropy(data: bytes) -> float:
    if not data:
        return 0.0
    counts = collections.Counter(data)
    n = len(data)
    return -sum((c / n) * math.log2(c / n) for c in counts.values())


def read_cstr(data: bytes, offset: int, max_len: int = 512) -> str:
    if offset is None or offset < 0 or offset >= len(data):
        return ""
    end = data.find(b"\x00", offset, min(len(data), offset + max_len))
    if end == -1:
        end = min(len(data), offset + max_len)
    return data[offset:end].decode("ascii", errors="replace")


class PEAnalyzer:
    def __init__(self, path: str):
        self.path = path
        with open(path, "rb") as f:
            self.data = f.read()
        self.size = len(self.data)
        self.sections = []
        self.parse()

    def u16(self, off: int) -> int:
        return struct.unpack_from("<H", self.data, off)[0]

    def u32(self, off: int) -> int:
        return struct.unpack_from("<I", self.data, off)[0]

    def rva_to_off(self, rva: int):
        for s in self.sections:
            span = max(s["virtual_size"], s["raw_size"])
            if s["virtual_address"] <= rva < s["virtual_address"] + span:
                delta = rva - s["virtual_address"]
                if delta < s["raw_size"]:
                    return s["raw_offset"] + delta
                return None
        return None

    def va_to_off(self, va: int):
        if va < self.image_base:
            return None
        return self.rva_to_off(va - self.image_base)

    def parse(self):
        assert self.data[:2] == b"MZ", "Not a PE file (missing MZ)"
        self.pe_off = self.u32(0x3C)
        assert self.data[self.pe_off : self.pe_off + 4] == b"PE\x00\x00", "Missing PE signature"

        coff = self.pe_off + 4
        self.machine = self.u16(coff)
        self.num_sections = self.u16(coff + 2)
        self.timestamp = self.u32(coff + 4)
        self.opt_hdr_size = self.u16(coff + 16)
        self.characteristics = self.u16(coff + 18)

        opt = coff + 20
        self.opt_magic = self.u16(opt)
        self.is_pe32_plus = self.opt_magic == 0x20B
        self.linker_major = self.data[opt + 2]
        self.linker_minor = self.data[opt + 3]
        self.size_of_code = self.u32(opt + 4)
        self.entry_rva = self.u32(opt + 16)
        if not self.is_pe32_plus:
            self.image_base = self.u32(opt + 28)
            self.section_align = self.u32(opt + 32)
            self.file_align = self.u32(opt + 36)
            self.size_of_image = self.u32(opt + 56)
            self.subsystem = self.u16(opt + 68)
            self.dll_characteristics = self.u16(opt + 70)
            self.num_rva_and_sizes = self.u32(opt + 92)
            dd_off = opt + 96
        else:
            self.image_base = struct.unpack_from("<Q", self.data, opt + 24)[0]
            self.section_align = self.u32(opt + 32)
            self.file_align = self.u32(opt + 36)
            self.size_of_image = self.u32(opt + 56)
            self.subsystem = self.u16(opt + 68)
            self.dll_characteristics = self.u16(opt + 70)
            self.num_rva_and_sizes = self.u32(opt + 108)
            dd_off = opt + 112

        self.data_dirs = []
        for i in range(min(self.num_rva_and_sizes, 16)):
            rva, sz = struct.unpack_from("<II", self.data, dd_off + i * 8)
            self.data_dirs.append((rva, sz))

        sect_off = opt + self.opt_hdr_size
        for i in range(self.num_sections):
            s = sect_off + i * 40
            raw_name = self.data[s : s + 8]
            name = raw_name.split(b"\x00", 1)[0].decode("ascii", errors="replace")
            vsize, va, rsize, roff = struct.unpack_from("<IIII", self.data, s + 8)
            chars = self.u32(s + 36)
            sec_bytes = self.data[roff : roff + rsize] if rsize > 0 else b""
            self.sections.append(
                {
                    "name": name,
                    "virtual_address": va,
                    "va_hex": hex(self.image_base + va),
                    "virtual_size": vsize,
                    "raw_offset": roff,
                    "raw_size": rsize,
                    "characteristics": chars,
                    "entropy": round(shannon_entropy(sec_bytes), 3),
                    "exec": bool(chars & 0x20000000),
                    "read": bool(chars & 0x40000000),
                    "write": bool(chars & 0x80000000),
                }
            )

    def parse_imports(self):
        imports = collections.OrderedDict()
        if len(self.data_dirs) <= 1 or self.data_dirs[1][0] == 0:
            return imports
        imp_off = self.rva_to_off(self.data_dirs[1][0])
        if imp_off is None:
            return imports
        idx = 0
        while True:
            desc = imp_off + idx * 20
            if desc + 20 > self.size:
                break
            ilt_rva, ts, fwd, name_rva, iat_rva = struct.unpack_from("<IIIII", self.data, desc)
            if ilt_rva == 0 and name_rva == 0 and iat_rva == 0:
                break
            dll_name = read_cstr(self.data, self.rva_to_off(name_rva))
            thunk_rva = ilt_rva if ilt_rva != 0 else iat_rva
            thunk_off = self.rva_to_off(thunk_rva)
            funcs = []
            if thunk_off is not None:
                slot = 0
                while True:
                    val = self.u32(thunk_off + slot * 4)
                    if val == 0:
                        break
                    slot_va = self.image_base + iat_rva + slot * 4
                    if val & 0x80000000:
                        funcs.append({"ordinal": val & 0xFFFF, "name": f"Ordinal_{val & 0xFFFF}", "iat_va": hex(slot_va)})
                    else:
                        hint_off = self.rva_to_off(val)
                        if hint_off is not None:
                            hint = self.u16(hint_off)
                            fname = read_cstr(self.data, hint_off + 2)
                            funcs.append({"hint": hint, "name": fname, "iat_va": hex(slot_va)})
                    slot += 1
            imports[dll_name] = funcs
            idx += 1
        return imports

    def parse_delay_imports(self):
        delay = collections.OrderedDict()
        if len(self.data_dirs) <= 13 or self.data_dirs[13][0] == 0:
            return delay
        off = self.rva_to_off(self.data_dirs[13][0])
        if off is None:
            return delay
        idx = 0
        while True:
            d = off + idx * 32
            if d + 32 > self.size:
                break
            attrs, name_rva, hmod, iat_rva, int_rva, biat, uiat, ts = struct.unpack_from("<IIIIIIII", self.data, d)
            if name_rva == 0 and int_rva == 0:
                break
            is_rva = bool(attrs & 1)
            to_off = self.rva_to_off if is_rva else self.va_to_off
            dll_name = read_cstr(self.data, to_off(name_rva))
            int_off = to_off(int_rva)
            funcs = []
            if int_off is not None:
                slot = 0
                while True:
                    val = self.u32(int_off + slot * 4)
                    if val == 0:
                        break
                    slot_va = (self.image_base + iat_rva if is_rva else iat_rva) + slot * 4
                    if val & 0x80000000:
                        funcs.append({"ordinal": val & 0xFFFF, "name": f"Ordinal_{val & 0xFFFF}", "iat_va": hex(slot_va)})
                    else:
                        hoff = to_off(val)
                        if hoff is not None:
                            fname = read_cstr(self.data, hoff + 2)
                            funcs.append({"name": fname, "iat_va": hex(slot_va)})
                    slot += 1
            delay[dll_name] = funcs
            idx += 1
        return delay

    def parse_tls(self):
        if len(self.data_dirs) <= 9 or self.data_dirs[9][0] == 0:
            return None
        off = self.rva_to_off(self.data_dirs[9][0])
        if off is None:
            return None
        start_va, end_va, idx_va, cb_va, zero_fill, chars = struct.unpack_from("<IIIIII", self.data, off)
        callbacks = []
        cb_off = self.va_to_off(cb_va)
        if cb_off is not None:
            i = 0
            while True:
                fn = self.u32(cb_off + i * 4)
                if fn == 0:
                    break
                callbacks.append(hex(fn))
                i += 1
        return {
            "start_va": hex(start_va),
            "end_va": hex(end_va),
            "size": end_va - start_va,
            "index_va": hex(idx_va),
            "callbacks_va": hex(cb_va),
            "callbacks": callbacks,
            "zero_fill": zero_fill,
        }

    def parse_debug(self):
        if len(self.data_dirs) <= 6 or self.data_dirs[6][0] == 0:
            return []
        rva, sz = self.data_dirs[6]
        off = self.rva_to_off(rva)
        if off is None:
            return []
        entries = []
        for i in range(sz // 28):
            e = off + i * 28
            chars, ts, maj, minv, dtype, dsize, addr_rva, ptr_raw = struct.unpack_from("<IIHHIIII", self.data, e)
            info = {"type": dtype, "size": dsize, "raw_ptr": hex(ptr_raw)}
            if dtype == 2 and ptr_raw and ptr_raw + dsize <= self.size:
                raw = self.data[ptr_raw : ptr_raw + dsize]
                if raw[:4] == b"RSDS":
                    info["pdb"] = raw[24:].split(b"\x00", 1)[0].decode("utf-8", errors="replace")
            entries.append(info)
        return entries

    def scan_interesting_strings(self):
        ascii_strs = re.findall(rb"[\x20-\x7e]{5,}", self.data)
        patterns = {
            "dlls_referenced": re.compile(r"^[A-Za-z0-9_.\-]+\.(dll|exe|drv)$", re.I),
            "shaders": re.compile(r"(vs_[123]_[0-9]|ps_[123]_[0-9]|hlsl|d3dx|shader|postfx|fxo)", re.I),
            "graphics_api": re.compile(r"(Direct3D|D3D9|IDirect3D|RenderWare|RwGraphics|RwCore|Present|SwapChain)", re.I),
            "audio_api": re.compile(r"(DirectSound|XAudio|RwAudio|EALayer|SNS|AEMS|Splicer|Nicotine|FMOD|Miles|OpenAL|WASAPI)", re.I),
            "video_api": re.compile(r"(VP6|Bink|binkw32|Movie|EAHD|CRITERION\.VP6|ATTRACT\.VP6|DirectShow)", re.I),
            "input_api": re.compile(r"(DirectInput|XInput|Joystick|ForceFeedback|Rumble|Steering|Wheel)", re.I),
            "network_api": re.compile(r"(GameSpy|Blaze|FESL|DirtySock|ProtoHttp|Burnout|gosredirector|ea\.com|Matchmaking|Lobby|Freeburn|Webcam|Mugshot)", re.I),
            "scripting_ui": re.compile(r"(Lua|GUIAPT|Apt|Flash|ActionScript|Scaleform)", re.I),
            "drm_protection": re.compile(r"(SecuROM|Paul\.dll|Activation|SolidShield|Denuvo|VMProtect|Themida|UPX|SafeDisc|Origin|EA Core)", re.I),
            "source_paths": re.compile(r"([A-Za-z]:\\[^\s\"']+\.(cpp|c|h|hpp|inl))", re.I),
        }
        hits = {k: [] for k in patterns}
        seen = {k: set() for k in patterns}
        for raw in ascii_strs:
            s = raw.decode("ascii", errors="ignore")
            for k, rx in patterns.items():
                if rx.search(s) and s not in seen[k]:
                    seen[k].add(s)
                    if len(hits[k]) < 150:
                        hits[k].append(s)
        return {k: {"count": len(seen[k]), "samples": v} for k, v in hits.items()}

    def report(self):
        imports = self.parse_imports()
        delay = self.parse_delay_imports()
        tls = self.parse_tls()
        debug = self.parse_debug()
        strings = self.scan_interesting_strings()
        return {
            "file": self.path,
            "file_size": self.size,
            "arch": "x86_64" if self.is_pe32_plus else "x86 (32-bit)",
            "machine": hex(self.machine),
            "linker": f"{self.linker_major}.{self.linker_minor}",
            "image_base": hex(self.image_base),
            "entry_point_rva": hex(self.entry_rva),
            "entry_point_va": hex(self.image_base + self.entry_rva),
            "size_of_image": hex(self.size_of_image),
            "subsystem": self.subsystem,
            "dll_characteristics": hex(self.dll_characteristics),
            "has_relocs": self.data_dirs[5][0] != 0 if len(self.data_dirs) > 5 else False,
            "relocs_size": self.data_dirs[5][1] if len(self.data_dirs) > 5 else 0,
            "sections": self.sections,
            "tls": tls,
            "debug": debug,
            "import_dll_count": len(imports),
            "import_func_count": sum(len(v) for v in imports.values()),
            "imports": imports,
            "delay_imports": delay,
            "strings": strings,
        }


def main():
    if len(sys.argv) < 2:
        print("Usage: analyze_pe.py <pe_file> [out.json]")
        sys.exit(1)
    pe = PEAnalyzer(sys.argv[1])
    rep = pe.report()
    if len(sys.argv) >= 3:
        with open(sys.argv[2], "w") as f:
            json.dump(rep, f, indent=2)
    print(f"=== PE REPORT: {rep['file']} ({rep['file_size']:,} bytes) ===")
    print(f"Arch: {rep['arch']} | Linker: {rep['linker']} | ImageBase: {rep['image_base']} | EntryVA: {rep['entry_point_va']}")
    print(f"SizeOfImage: {rep['size_of_image']} | Subsystem: {rep['subsystem']} | DllChars: {rep['dll_characteristics']} | Relocs: {rep['has_relocs']} ({rep['relocs_size']} B)")
    print(f"TLS: {rep['tls']}")
    print(f"Debug: {rep['debug']}")
    print("\n--- SECTIONS ---")
    for s in rep["sections"]:
        perms = ("R" if s["read"] else "-") + ("W" if s["write"] else "-") + ("X" if s["exec"] else "-")
        print(f"  {s['name']:10s} VA={s['va_hex']} VSize={s['virtual_size']:10d} RawOff={hex(s['raw_offset']):10s} RawSz={s['raw_size']:10d} {perms} entropy={s['entropy']}")
    print(f"\n--- IMPORTS ({rep['import_dll_count']} DLLs, {rep['import_func_count']} functions) ---")
    for dll, funcs in rep["imports"].items():
        print(f"  {dll} ({len(funcs)}):")
        names = [f["name"] for f in funcs]
        print("    " + ", ".join(names))
    if rep["delay_imports"]:
        print(f"\n--- DELAY IMPORTS ({len(rep['delay_imports'])} DLLs) ---")
        for dll, funcs in rep["delay_imports"].items():
            print(f"  {dll} ({len(funcs)}): " + ", ".join(f["name"] for f in funcs))
    print("\n--- STRING SIGNATURES ---")
    for k, v in rep["strings"].items():
        print(f"  [{k}] total={v['count']}:")
        for s in v["samples"][:20]:
            print(f"    {s}")


if __name__ == "__main__":
    main()
