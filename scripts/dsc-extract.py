#!/usr/bin/env python3
"""Extract dyld_shared_cache external-call and coalesced-GOT metadata for a
dylib extracted from an iOS 16+ shared cache, so macho2elf can convert the
slid dylib later without keeping the multi-gigabyte shared cache around.

Usage: dsc-extract.py RAW_DYLIB SLID_DYLIB DSC_PATH OUT_META.json
"""
from concurrent.futures import ThreadPoolExecutor
import glob
import json
import os
import struct
import subprocess
import sys

import lief


def main():
    raw_path, slid_path, dsc_path, out_json = sys.argv[1:5]
    raw_b = lief.MachO.parse(raw_path).at(0)
    slid_b = lief.MachO.parse(slid_path).at(0)

    # Derive the shared cache's pointer value_mask from (raw, slid) __DATA_CONST,__const.
    diff_bits = 0
    rc_dc = bytes(raw_b.get_section("__DATA_CONST", "__const").content)
    sc_dc = bytes(slid_b.get_section("__DATA_CONST", "__const").content)
    pairs = []
    for off in range(0, len(sc_dc) - 7, 8):
        rv = struct.unpack_from("<Q", rc_dc, off)[0]
        sv = struct.unpack_from("<Q", sc_dc, off)[0]
        if rv != sv:
            diff_bits |= (rv ^ sv)
            pairs.append((rv, sv))
    value_mask = ~diff_bits & 0xFFFFFFFFFFFFFFFF
    assert pairs and all((rv & value_mask) == sv for rv, sv in pairs), "slide mask mismatch"

    # Map all dyld_shared_cache subcaches (VA -> file bytes).
    mappings = []
    for fp in sorted(glob.glob(dsc_path + "*")):
        if fp.endswith(".symbols") or fp.endswith(".a2s"):
            continue
        with open(fp, "rb") as f:
            hdr = f.read(0x40)
            if not hdr.startswith(b"dyld_v1"):
                continue
            moff, mcnt = struct.unpack_from("<II", hdr, 0x10)
            f.seek(moff)
            for _ in range(mcnt):
                addr, sz, foff, _, _ = struct.unpack("<QQQII", f.read(32))
                mappings.append((addr, addr + sz, fp, foff))

    def read_dsc(va, n):
        for lo, hi, fp, foff in mappings:
            if lo <= va < hi:
                with open(fp, "rb") as f:
                    f.seek(foff + (va - lo))
                    return f.read(n)
        raise RuntimeError(f"VA {va:#x} not in DSC")

    ipsw_bin = os.environ.get("IPSW", "ipsw")

    def a2s_sym_addend(va):
        res = subprocess.run([ipsw_bin, "dyld", "a2s", dsc_path, hex(va)], capture_output=True, text=True)
        lines = (res.stdout.strip() or res.stderr.strip()).splitlines()
        line = lines[-1] if lines else ""
        rest = line.split(":", 1)[-1].strip() if ":" in line else "?"
        toks = rest.split()
        sym = toks[0] if toks else "?"
        addend = 0
        if len(toks) >= 3 and toks[1] == "+":
            try:
                addend = int(toks[2], 0)
            except ValueError:
                pass
        return sym, addend

    def a2s_one(va):
        return a2s_sym_addend(va)[0]

    def decode_stub_target(va):
        b = read_dsc(va, 16)
        i0, i1, i2 = struct.unpack_from("<III", b, 0)
        if (i0 >> 26) == 0x05:
            imm = i0 & 0x03FFFFFF
            if imm & 0x02000000:
                imm -= 0x04000000
            return va + (imm << 2)
        if (i0 & 0x9F000000) == 0x90000000:
            immlo = (i0 >> 29) & 3
            immhi = (i0 >> 5) & 0x7FFFF
            imm = (immhi << 2) | immlo
            if imm & (1 << 20):
                imm -= 1 << 21
            page = (va & ~0xFFF) + (imm << 12)
            if (i1 & 0xFFC00000) == 0x91000000:
                return page + ((i1 >> 10) & 0xFFF)
            if (i1 & 0xFFC00000) == 0xF9400000:
                off = ((i1 >> 10) & 0xFFF) * 8
                return struct.unpack("<Q", read_dsc(page + off, 8))[0] & value_mask
        raise RuntimeError(f"Unknown stub at {va:#x}: {i0:#010x} {i1:#010x} {i2:#010x}")

    text_seg = slid_b.get_segment("__TEXT")
    t_lo, t_hi = text_seg.virtual_address, text_seg.virtual_address + text_seg.virtual_size
    text_sec = slid_b.get_section("__TEXT", "__text")
    code = bytes(text_sec.content)
    t_base = text_sec.virtual_address

    # 1. Resolve all out-of-__TEXT B/BL stub-island targets.
    ext_targets = set()
    for off in range(0, len(code), 4):
        insn = struct.unpack_from("<I", code, off)[0]
        if (insn >> 26) in (0x05, 0x25):
            imm = insn & 0x03FFFFFF
            if imm & 0x02000000:
                imm -= 0x04000000
            tgt = t_base + off + (imm << 2)
            if not (t_lo <= tgt < t_hi):
                ext_targets.add(tgt)

    def resolve_island(tgt):
        cur = tgt
        sym = "?"
        for _ in range(4):
            try:
                nxt = decode_stub_target(cur)
            except RuntimeError:
                break
            if nxt == cur:
                break
            cur = nxt
            sym = a2s_one(cur)
            if sym != "?" and sym.startswith("_"):
                break
        if sym == "?" or not sym.startswith("_"):
            sym = f"_m2e_unresolved_{cur:x}"
        return f"{tgt:#x}", sym

    island_syms = {}
    targets = sorted(ext_targets)
    if targets:
        k0, sym0 = resolve_island(targets[0])
        island_syms[k0] = sym0
        with ThreadPoolExecutor(8) as ex:
            for k, sym in ex.map(resolve_island, targets[1:]):
                island_syms[k] = sym

    # 2. Resolve all out-of-image ADRP+LDR coalesced GOT slots.
    seg_pages = [
        (s.virtual_address & ~0xFFF, (s.virtual_address + s.virtual_size + 0xFFF) & ~0xFFF)
        for s in slid_b.segments if s.name != "__LINKEDIT"
    ]
    ext_got_vas = set()
    for off in range(0, len(code), 4):
        insn = struct.unpack_from("<I", code, off)[0]
        if (insn & 0x9F000000) != 0x90000000:
            continue
        immlo = (insn >> 29) & 3
        immhi = (insn >> 5) & 0x7FFFF
        imm = (immhi << 2) | immlo
        if imm & (1 << 20):
            imm -= 1 << 21
        page = ((t_base + off) & ~0xFFF) + (imm << 12)
        if any(lo <= page < hi for lo, hi in seg_pages):
            continue
        rd = insn & 0x1F
        for k in range(1, 9):
            if off + 4 * k >= len(code):
                break
            u = struct.unpack_from("<I", code, off + 4 * k)[0]
            if ((u >> 5) & 0x1F) == rd and (u & 0xFFC00000) == 0xF9400000:
                ext_got_vas.add(page + ((u >> 10) & 0xFFF) * 8)
                break

    ext_got_syms = {}
    for va in sorted(ext_got_vas):
        slid_ptr = struct.unpack("<Q", read_dsc(va, 8))[0] & value_mask
        ext_got_syms[f"{va:#x}"] = a2s_one(slid_ptr)

    # 3. Resolve external slid pointers in __DATA_CONST / __DATA (e.g. C++ vtables/RTTI).
    seg_ranges = [
        (s.virtual_address, s.virtual_address + s.virtual_size)
        for s in slid_b.segments if s.name != "__LINKEDIT"
    ]
    ext_data_slots = []
    for segname in ("__DATA_CONST", "__DATA"):
        raw_seg = raw_b.get_segment(segname)
        slid_seg = slid_b.get_segment(segname)
        if not raw_seg or not slid_seg:
            continue
        for ssec in slid_seg.sections:
            if ssec.name in ("__got", "__bss"):
                continue
            rsec = raw_b.get_section(segname, ssec.name)
            if not rsec:
                continue
            rc = bytes(rsec.content)
            sc = bytes(ssec.content)
            for off in range(0, min(len(rc), len(sc)) - 7, 8):
                rv = struct.unpack_from("<Q", rc, off)[0]
                sv = struct.unpack_from("<Q", sc, off)[0]
                if rv != sv and sv and not any(lo <= sv < hi for lo, hi in seg_ranges):
                    ext_data_slots.append((segname, ssec.name, off, sv))

    ext_data_syms = {}
    if ext_data_slots:
        unique_vas = sorted({sv for _, _, _, sv in ext_data_slots})
        va_map = {}
        with ThreadPoolExecutor(8) as ex:
            for sv, res in zip(unique_vas, ex.map(a2s_sym_addend, unique_vas)):
                va_map[sv] = res
        for segname, secname, off, sv in ext_data_slots:
            sym, addend = va_map[sv]
            if sym != "?" and sym.startswith("_"):
                ext_data_syms[f"{segname},{secname},{off}"] = [sym, addend]

    meta = {
        "island_syms": island_syms,
        "ext_got_syms": ext_got_syms,
        "ext_data_syms": ext_data_syms,
    }
    with open(out_json, "w") as f:
        json.dump(meta, f, indent=2, sort_keys=True)
    print(f"dsc-extract: {len(island_syms)} stub islands, {len(ext_got_syms)} ext GOT slots, {len(ext_data_syms)} ext data ptrs -> {out_json}")


if __name__ == "__main__":
    main()
