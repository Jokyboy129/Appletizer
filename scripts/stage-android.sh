#!/usr/bin/env bash
# Prepare everything the Android build takes from Apple: both converted engines
# and each engine's built-in voices. Run inside `nix develop`, after
# fetch-firmware.sh.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
fw=$root/work/firmware
assets=$root/android/app/src/main/assets/voices

"$root/scripts/build-engine.sh" android-arm64

rm -rf "$assets"
for pair in vmobile:ios4 vauto:ios6 ve131:ios7 ve151:ios15 ve2:ios16; do
    gen=${pair%%:*} tts=$fw/${pair#*:}/TTSResources
    mkdir -p "$assets/$gen"
    for dir in "$tts"/*/; do
        name=$(basename "$dir")
        [ "$name" = Tones ] && continue
        cp -r "$dir" "$assets/$gen/$name"
    done
    (cd "$assets/$gen" && ls -d */ | tr -d / | grep -vxE 'common|rules' || true) > "$assets/$gen/index.txt"
    echo "stage-android: $gen: $(wc -l < "$assets/$gen/index.txt") built-in voices"
done
mkdir -p "$assets/kona"
for dir in "$fw/ios16/kona/voices"/*/; do
    name=$(basename "$dir")
    cp -r "$dir" "$assets/kona/$name"
done
(cd "$assets/kona" && ls -d */ | tr -d / | grep -vx common || true) > "$assets/kona/index.txt"
echo "stage-android: kona: $(wc -l < "$assets/kona/index.txt") built-in voices"

mkdir -p "$assets/macintalk"
for dir in "$fw/ios16/macintalk/voices"/*/; do
    name=$(basename "$dir")
    cp -r "$dir" "$assets/macintalk/$name"
done
(cd "$assets/macintalk" && ls -d */ | tr -d / | grep -vx common || true) > "$assets/macintalk/index.txt"
echo "stage-android: macintalk: $(wc -l < "$assets/macintalk/index.txt") built-in voices"

for mt68k in macintalk1 macintalk2 macintalkpro_es; do
    mkdir -p "$assets/$mt68k"
    for dir in "$fw/macintalk68k/$mt68k"/*/; do
        name=$(basename "$dir")
        cp -r "$dir" "$assets/$mt68k/$name"
    done
    (cd "$assets/$mt68k" && ls -d */ | tr -d / | grep -vx common || true) > "$assets/$mt68k/index.txt"
    echo "stage-android: $mt68k: $(wc -l < "$assets/$mt68k/index.txt") built-in voices"
done

for era in mac107 mac108 mac109; do
    mkdir -p "$assets/$era/common"
    for dir in "$fw/$era"/*Compact/; do
        name=$(basename "$dir")
        cp -r "$dir" "$assets/$era/$name"
    done
    if [ "$era" = mac109 ]; then
        cp "$fw/ios7/TTSResources/common/lid.dat" "$assets/$era/common/"
        cp "$fw/ios7/TTSResources/common/synth_med_fxd_bet3f22.dat" "$assets/$era/common/"
    else
        cp "$fw/ios6/TTSResources/common/lid.dat" "$assets/$era/common/"
        cp "$fw/ios6/TTSResources/common/synth_med_fxd_bet2f22.dat" "$assets/$era/common/"
        if [ "$era" = mac108 ]; then
            cp "$fw/ios7/TTSResources/common/synth_med_fxd_bet3f22.dat" "$assets/$era/common/"
        fi
    fi
    (cd "$assets/$era" && ls -d */ | tr -d / | grep -vx common || true) > "$assets/$era/index.txt"
    echo "stage-android: $era: $(wc -l < "$assets/$era/index.txt") built-in voices"
done

echo "stage-android: $(du -sh "$assets" | cut -f1) of voices"
