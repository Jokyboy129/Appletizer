#!/usr/bin/env bash
# Build the engines and have every built-in voice speak on its own engine,
# plus the texts that once failed whole utterances. Run inside `nix develop`,
# after fetch-firmware.sh.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
fw=$root/work/firmware
build=$root/work/build/linux-arm64
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

"$root/scripts/build-engine.sh" linux-arm64 > /dev/null

# vesay ENGINE VOICES LANG TEXT: run vesay, printing its output. The iOS 3 to 6
# bridges are built for this machine; the converted engines run under qemu.
vesay() {
    if [ "$1" = libvauto.so ] || [ "$1" = libvmobile.so ]; then
        "$build/host/vesay" -e "$build/host/$1" -v "$2/$3" -c "$2/common" -o "$out/out.wav" "$4" 2>&1
    else
        LD_LIBRARY_PATH=$AARCH64_LIBCXX qemu-aarch64 -L "$AARCH64_SYSROOT" "$build/vesay" \
            -e "$build/$1" -v "$2/$3" -c "$2/common" -o "$out/out.wav" "$4" 2>&1
    fi
}

failed=0 voices=0
for pair in "libvmobile.so:$fw/ios4/TTSResources" "libvauto.so:$fw/ios6/TTSResources" "libve131.so:$fw/ios7/TTSResources" "libve151.so:$fw/ios15/TTSResources"; do
    engine=${pair%%:*} tts=${pair#*:}
    for dir in "$tts"/*/; do
        lang=$(basename "$dir")
        case $lang in common|Tones) continue ;; esac
        voices=$((voices + 1))
        log=$(vesay "$engine" "$tts" "$lang" "1, 2, 3.") || true
        n=$(sed -n 's/^vesay: \([0-9]*\) samples.*/\1/p' <<< "$log")
        [ "${n:-0}" -gt 0 ] || { echo "smoke-test: $engine $lang: ${log##*$'\n'}" >&2; failed=1; }
    done
    # vesay exits nonzero on silence, so judge empty text by the engine's verdict.
    if vesay "$engine" "$tts" en-US "" | grep -q "synthesis failed"; then
        echo "smoke-test: $engine: empty text failed" >&2
        failed=1
    fi
    if ! vesay "$engine" "$tts" en-US "Party 🎉 tonight." | grep -q " samples"; then
        echo "smoke-test: $engine: emoji text failed" >&2
        failed=1
    fi
done

# Verify VE 2 (libve2.so) on both a compact voice and a multi-threaded enhanced voice.
for spec in "en-US::compact" "de-DE:Viktor:enhanced"; do
    ve2_url=$("$M2E_PYTHON" -I -c '
import json, sys
lang, name, fp = sys.argv[2].split(":")
cat = json.load(open(sys.argv[1]))
for p in cat["packs"]:
    if p["engine"] == "ve2" and p["language"] == lang and p["voices"][0]["footprint"] == fp and (not name or p["name"] == name):
        print(p["url"]); break
' "$root/android/app/src/main/assets/catalog.json" "$spec")
    if [ -n "$ve2_url" ]; then
        rm -rf "$out/ve2" "$out/ve2.zip"
        mkdir -p "$out/ve2"
        curl -fsSL "$ve2_url" -o "$out/ve2.zip"
        7zz x -y -bso0 -bsp0 -o"$out/ve2" "$out/ve2.zip"
        ve2_dir=$(dirname "$(find "$out/ve2" -name '*.hdr' | head -1)")
        hdr=$(find "$ve2_dir" -maxdepth 1 -name '*.hdr' | head -1)
        [ "$hdr" = "$ve2_dir/broker.hdr" ] || mv "$hdr" "$ve2_dir/broker.hdr"
        log=$(LD_LIBRARY_PATH=$AARCH64_LIBCXX qemu-aarch64 -L "$AARCH64_SYSROOT" "$build/vesay" \
            -e "$build/libve2.so" -v "$ve2_dir" -c "$fw/ios16/TTSResources/common" -o "$out/out.wav" "1, 2, 3." 2>&1) || true
        n=$(sed -n 's/^vesay: \([0-9]*\) samples.*/\1/p' <<< "$log")
        if [ "${n:-0}" -gt 0 ]; then
            voices=$((voices + 1))
            echo "smoke-test: libve2.so ($spec): $log"
        else
            echo "smoke-test: libve2.so ($spec): $log" >&2
            failed=1
        fi
        if [ "$spec" = "de-DE:Viktor:enhanced" ]; then
            tlog=$(LD_LIBRARY_PATH=$AARCH64_LIBCXX qemu-aarch64 -L "$AARCH64_SYSROOT" "$build/vesay" \
                -e "$build/libve2.so" -v "$ve2_dir" -c "$fw/ios16/TTSResources/common" -o "$out/out.wav" "Tidal ist eine Musik-App." 2>&1) || true
            if echo "$tlog" | grep -q "loading .* failed"; then
                echo "smoke-test: libve2.so ($spec) rules failed: $tlog" >&2
                failed=1
            fi
            tn=$(sed -n 's/^vesay: \([0-9]*\) samples.*/\1/p' <<< "$tlog")
            [ "${tn:-0}" -gt 0 ] || { echo "smoke-test: libve2.so ($spec) Tidal: $tlog" >&2; failed=1; }
        fi
        if [ "$spec" = "en-US::compact" ]; then
            if LD_LIBRARY_PATH=$AARCH64_LIBCXX qemu-aarch64 -L "$AARCH64_SYSROOT" "$build/vesay" \
                -e "$build/libve2.so" -v "$ve2_dir" -c "$fw/ios16/TTSResources/common" -o "$out/out.wav" "" 2>&1 | grep -q "synthesis failed"; then
                echo "smoke-test: libve2.so: empty text failed" >&2
                failed=1
            fi
            if ! LD_LIBRARY_PATH=$AARCH64_LIBCXX qemu-aarch64 -L "$AARCH64_SYSROOT" "$build/vesay" \
                -e "$build/libve2.so" -v "$ve2_dir" -c "$fw/ios16/TTSResources/common" -o "$out/out.wav" "Party 🎉 tonight." 2>&1 | grep -q " samples"; then
                echo "smoke-test: libve2.so: emoji text failed" >&2
                failed=1
            fi
        fi
    fi
done

# Verify ETI Eloquence (libeci.so + all 10 language modules).
for kv in en-US_Reed en-US_Shelley en-GB_Reed es-ES_Reed es-MX_Reed fr-FR_Jacques fr-CA_Reed de-DE_Reed it-IT_Reed pt-BR_Reed fi-FI_Reed; do
    txt="1, 2, 3."
    [ "$kv" = "de-DE_Reed" ] && txt="Übergröße und Straße."
    log=$(LD_LIBRARY_PATH="$build:$AARCH64_LIBCXX" qemu-aarch64 -L "$AARCH64_SYSROOT" "$build/vesay" \
        -e "$build/libeci.so" -v "$fw/ios16/kona/voices/$kv" -c "$fw/ios16/kona/voices/common" \
        -o "$out/out.wav" "$txt" 2>&1) || true
    n=$(sed -n 's/^vesay: \([0-9]*\) samples.*/\1/p' <<< "$log")
    if [ "${n:-0}" -gt 0 ]; then
        voices=$((voices + 1))
    else
        echo "smoke-test: libeci.so $kv: $log" >&2
        if [ "$kv" = "es-MX_Reed" ]; then
            echo "--- esm vs esp binary audit ---" >&2
            "$M2E_PYTHON" -I -c '
import json, struct, sys, lief
for name in ("esm", "esp"):
    p = f"{sys.argv[1]}/{name}.dylib"
    meta = json.load(open(f"{sys.argv[1]}/{name}-meta.json"))
    b = lief.MachO.parse(p).at(0)
    print(f"=== {name} ===")
    for s in b.segments:
        if s.name != "__LINKEDIT":
            print(f"  seg {s.name}: {s.virtual_address:#x}..{s.virtual_address+s.virtual_size:#x} (sz={s.virtual_size:#x})")
            for sec in s.sections:
                print(f"    sec {sec.name}: {sec.virtual_address:#x} sz={sec.size:#x} off%8={sec.virtual_address%8}")
    # Check unrewritten out-of-image ADRP instructions in .m2e_text
    tsec = b.get_section("__TEXT", "__text")
    code = bytes(tsec.content)
    tbase = tsec.virtual_address
    seg_pages = [(s.virtual_address & ~0xFFF, (s.virtual_address + s.virtual_size + 0xFFF) & ~0xFFF)
                 for s in b.segments if s.name != "__LINKEDIT"]
    ext_got = {int(k, 0) for k in meta["ext_got_syms"]}
    missed_adrp = []
    for off in range(0, len(code), 4):
        insn = struct.unpack_from("<I", code, off)[0]
        if (insn & 0x9F000000) != 0x90000000: continue
        imm = (((insn >> 5) & 0x7FFFF) << 2) | ((insn >> 29) & 3)
        if imm & (1 << 20): imm -= 1 << 21
        page = ((tbase + off) & ~0xFFF) + (imm << 12)
        if any(lo <= page < hi for lo, hi in seg_pages): continue
        rd = insn & 0x1F
        matched = False
        for k in range(1, 9):
            if off + 4*k >= len(code): break
            u = struct.unpack_from("<I", code, off + 4*k)[0]
            if ((u >> 5) & 0x1F) == rd and (u & 0xFFC00000) == 0xF9400000:
                if page + ((u >> 10) & 0xFFF) * 8 in ext_got:
                    matched = True
                break
        if not matched:
            nxt = [hex(struct.unpack_from("<I", code, off + 4*k)[0]) for k in range(1, 5) if off + 4*k < len(code)]
            missed_adrp.append((hex(tbase + off), hex(page), rd, nxt))
    print(f"  missed out-of-image ADRP: {len(missed_adrp)} sample={missed_adrp[:10]}")
    # Check DSC-like pointers in __DATA_CONST/__DATA not covered by internal rebase or ext_data_syms
    ranges = [(s.virtual_address, s.virtual_address + s.virtual_size) for s in b.segments if s.name != "__LINKEDIT"]
    ext_data = meta.get("ext_data_syms", {})
    unhandled_ptrs = []
    for segname in ("__DATA_CONST", "__DATA"):
        seg = b.get_segment(segname)
        for sec in seg.sections:
            if sec.name in ("__got", "__bss", "__common"): continue
            sc = bytes(sec.content)
            for off in range(0, len(sc) - 7, 4):
                sv = struct.unpack_from("<Q", sc, off)[0]
                if 0x180000000 <= sv < 0x260000000:
                    in_img = any(lo <= sv < hi for lo, hi in ranges)
                    in_ext = f"{segname},{sec.name},{off}" in ext_data
                    if (off % 8 != 0) or (not in_img and not in_ext):
                        unhandled_ptrs.append((segname, sec.name, off, hex(sv), in_img, in_ext))
    print(f"  unhandled DSC ptrs: {len(unhandled_ptrs)} sample={unhandled_ptrs[:10]}")
' "$fw/ios16/kona" >&2 || true
            echo "--- stub.s stats ---" >&2
            for n in esm esp; do
                echo "$n: quads=$(grep -c '\.quad' "$build/m2e-libeci_$n/stub.s") init=$(readelf -SW "$build/libeci_$n.so" | grep init_array || echo none) relas=$(readelf -rW "$build/libeci_$n.so" | wc -l)" >&2
            done
        fi
        failed=1
    fi
done
if ! LD_LIBRARY_PATH="$build:$AARCH64_LIBCXX" qemu-aarch64 -L "$AARCH64_SYSROOT" "$build/vesay" \
    -e "$build/libeci.so" -v "$fw/ios16/kona/voices/en-US_Reed" -c "$fw/ios16/kona/voices/common" \
    -o "$out/out.wav" "Party 🎉 tonight." 2>&1 | grep -q " samples"; then
    echo "smoke-test: libeci.so: emoji text failed" >&2
    failed=1
fi

[ "$failed" = 0 ] || exit 1
echo "smoke-test: $voices voices spoke on six engines, empty and emoji text ok"
