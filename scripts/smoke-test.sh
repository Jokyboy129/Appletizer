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
    tlog=$(vesay "$engine" "$tts" de-DE "Tidal ist eine Musik-App.") || true
    if echo "$tlog" | grep -q "loading .* failed"; then
        echo "smoke-test: $engine de-DE rules failed: $tlog" >&2
        failed=1
    fi
    tn=$(sed -n 's/^vesay: \([0-9]*\) samples.*/\1/p' <<< "$tlog")
    [ "${tn:-0}" -gt 0 ] || { echo "smoke-test: $engine de-DE Tidal: $tlog" >&2; failed=1; }
done

# Verify macOS Mavericks (mac109) AnnaCompact suppresses legacy user_rules.dat when iOS 16 rules are active,
# and also works cleanly with -D (shared rules disabled).
if [ -d "$fw/mac109/AnnaCompact" ]; then
    for flag in "" "-D"; do
        mlog=$(LD_LIBRARY_PATH=$AARCH64_LIBCXX qemu-aarch64 -L "$AARCH64_SYSROOT" "$build/vesay" \
            $flag -e "$build/libve131.so" -v "$fw/mac109/AnnaCompact" -c "$fw/ios7/TTSResources/common" \
            -o "$out/out.wav" "Audible und Tidal." 2>&1) || true
        if echo "$mlog" | grep -q "loading .* failed"; then
            echo "smoke-test: mac109 AnnaCompact ($flag) rules failed: $mlog" >&2
            failed=1
        fi
        mn=$(sed -n 's/^vesay: \([0-9]*\) samples.*/\1/p' <<< "$mlog")
        [ "${mn:-0}" -gt 0 ] || { echo "smoke-test: mac109 AnnaCompact ($flag): $mlog" >&2; failed=1; }
    done
fi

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
        failed=1
    fi
done
if ! LD_LIBRARY_PATH="$build:$AARCH64_LIBCXX" qemu-aarch64 -L "$AARCH64_SYSROOT" "$build/vesay" \
    -e "$build/libeci.so" -v "$fw/ios16/kona/voices/en-US_Reed" -c "$fw/ios16/kona/voices/common" \
    -o "$out/out.wav" "Party 🎉 tonight." 2>&1 | grep -q " samples"; then
    echo "smoke-test: libeci.so: emoji text failed" >&2
    failed=1
fi

# Verify MacinTalk (libmacintalk.so): built-in MT3 (Fred, Zarvox, Bells) + downloadable Pro (Agnes) + MEOW AAC (Vicki).
for mv in en-US_Fred en-US_Zarvox en-US_Bells en-US_Whisper; do
    log=$(LD_LIBRARY_PATH="$build:$AARCH64_LIBCXX:$AARCH64_FAAD2_LIB" qemu-aarch64 -L "$AARCH64_SYSROOT" "$build/vesay" \
        -e "$build/libmacintalk.so" -v "$fw/ios16/macintalk/voices/$mv" -c "$fw/ios16/macintalk/voices/common" \
        -o "$out/out.wav" "Hello from MacinTalk 1, 2, 3. Signed in to account user@gmail.com." 2>&1) || true
    n=$(sed -n 's/^vesay: \([0-9]*\) samples.*/\1/p' <<< "$log")
    if [ "${n:-0}" -gt 0 ]; then
        voices=$((voices + 1))
        echo "smoke-test: libmacintalk.so $mv: $log"
    else
        echo "smoke-test: libmacintalk.so $mv: $log" >&2
        failed=1
    fi
done
mt_cdn="https://updates.cdn-apple.com/2025/mobileassets/082-62626/B1B8CB34-7558-406C-9AE6-85D29312E72B/com_apple_MobileAsset_TTSAXResourceModelAssets"
for pair in "Agnes:c4682b1a5c02f50384e16f7d0e512d399051b5a4.zip" "Vicki:93ba97a72e82c9eb2f4526fe1f41fe996545c9b6.zip"; do
    mname=${pair%%:*} mzip=${pair#*:}
    rm -rf "$out/mt_$mname" "$out/mt_$mname.zip"
    mkdir -p "$out/mt_$mname"
    curl -fsSL "$mt_cdn/$mzip" -o "$out/mt_$mname.zip"
    7zz x -y -bso0 -bsp0 -o"$out/mt_$mname" "$out/mt_$mname.zip"
    log=$(LD_LIBRARY_PATH="$build:$AARCH64_LIBCXX:$AARCH64_FAAD2_LIB" qemu-aarch64 -L "$AARCH64_SYSROOT" "$build/vesay" \
        -e "$build/libmacintalk.so" -v "$out/mt_$mname/AssetData" -c "$fw/ios16/macintalk/voices/common" \
        -o "$out/out.wav" "Testing $mname on MacinTalk." 2>&1) || true
    n=$(sed -n 's/^vesay: \([0-9]*\) samples.*/\1/p' <<< "$log")
    if [ "${n:-0}" -gt 0 ]; then
        voices=$((voices + 1))
        echo "smoke-test: libmacintalk.so $mname: $log"
    else
        echo "smoke-test: libmacintalk.so $mname: $log" >&2
        failed=1
    fi
done

# Verify classic 68k MacinTalk 1 (1984), MacinTalk 2 (1992), and MacinTalk Pro Spanish (1996).
for spec in \
    "macintalk1:en-US_Male:Hello, I am Macintosh." \
    "macintalk1:en-US_Female:Testing MacinTalk one female voice." \
    "macintalk2:en-US_Boris:Hello from MacinTalk two, this is Boris." \
    "macintalk2:en-US_Brenda:Hello from Brenda on MacinTalk two." \
    "macintalk2:en-US_Mr_Hughes:Hello from Mister Hughes." \
    "macintalk2:en-US_RoboVox:RoboVox is online." \
    "macintalkpro_es:es-MX_Carlos:Hola, soy Carlos y tengo 25 anos." \
    "macintalkpro_es:es-MX_Catalina:Hola, soy Catalina en MacinTalk Pro."; do
    gen=${spec%%:*} rest=${spec#*:}
    vdir=${rest%%:*} txt=${rest#*:}
    log=$(LD_LIBRARY_PATH="$build" qemu-aarch64 -L "$AARCH64_SYSROOT" "$build/vesay" \
        -e "$build/liboutspoken.so" -v "$fw/macintalk68k/$gen/$vdir" -c "$fw/macintalk68k/$gen/common" \
        -o "$out/out.wav" "$txt" 2>&1) || true
    n=$(sed -n 's/^vesay: \([0-9]*\) samples.*/\1/p' <<< "$log")
    if [ "${n:-0}" -gt 0 ]; then
        voices=$((voices + 1))
        echo "smoke-test: liboutspoken.so $gen/$vdir: $log"
    else
        echo "smoke-test: liboutspoken.so $gen/$vdir: $log" >&2
        failed=1
    fi
done

[ "$failed" = 0 ] || exit 1
echo "smoke-test: $voices voices spoke on eight engines, empty and emoji text ok"
