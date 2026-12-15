#!/usr/bin/env bash
# Fetch the pieces the build takes from Apple into work/firmware, each checked
# against pinned hashes. Run inside `nix develop`; parts already in place stay.
#   ios4   iOS 4.3.5, iPhone3,1: voiced (32-bit vmobile_tts) and its built-in voices
#   ios6   iOS 6.1.4, iPhone5,2: voiced (32-bit vauto_tts) and its built-in voices
#   ios7   iOS 7.1.2, iPhone6,1: voiced (VE 1.3.1) and its built-in voices
#   ios10  iOS 10.3.3, iPhone9,1: TTSSpeechBundle, the VE 1.5.1 engine
#   ios15  iOS 15.8.8, iPhone9,1: the last built-in voices VE 1.5.1 shipped with
#   ios16  iOS 16.7.16, iPhone10,6: TextToSpeechMauiSupport, the VE 2 engine
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
fw=$root/work/firmware
vs=System/Library/PrivateFrameworks/VoiceServices.framework

tree_hash() {
    (cd "$1" 2> /dev/null && find . -type f | LC_ALL=C sort | xargs -d '\n' sha256sum | sha256sum | cut -d' ' -f1)
}
file_hash() { { sha256sum < "$1"; } 2> /dev/null | cut -d' ' -f1; }

mkdir -p "$fw"
tmp=$(mktemp -d "$fw/.fetch.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

# rootfs URL MEMBER: stream the root filesystem image out of an IPSW.
rootfs() {
    "$M2E_PYTHON" -I "$root/scripts/zipmember.py" "$1" "$2" "$tmp/rootfs.dmg"
}

# place NAME: replace work/firmware/NAME with what was staged in $tmp/out.
place() {
    rm -rf "${fw:?}/$1"
    mv "$tmp/out" "$fw/$1"
    rm -rf "$tmp"/*
    echo "fetch-firmware: $fw/$1"
}

if [ "$(file_hash "$fw/ios4/voiced")" != 92c1cd631c95e2775f9d117cae776e88377ae66fcf7de8638a47abbc416155e1 ] ||
   [ "$(tree_hash "$fw/ios4/TTSResources")" != c683971b0ae8cc8fa71c9a05243853c9fc1c52777f9f3aa9b755f2f3c8d26db3 ]; then
    echo "fetch-firmware: downloading iOS 4.3.5"
    rootfs https://secure-appldnld.apple.com/iPhone4/041-1966.20110721.V3Ufe/iPhone3,1_4.3.5_8L1_Restore.ipsw 038-2288-002.dmg
    dmg extract "$tmp/rootfs.dmg" "$tmp/rootfs.img" \
        -k e5e061077217c4937e14d9c4ae1eeb8d69827aa4838168033dd5f1806ab485306a8aa3cf > /dev/null
    rm "$tmp/rootfs.dmg"
    7zz x -y -snl -bso0 -bsp0 -o"$tmp/x" "$tmp/rootfs.img" "Durango8L1.N90OS/$vs/*" 2> /dev/null || true
    mkdir "$tmp/out"
    mv "$tmp/x/Durango8L1.N90OS/$vs/Support/voiced" "$tmp/x/Durango8L1.N90OS/$vs/TTSResources" "$tmp/out/"
    [ "$(file_hash "$tmp/out/voiced")" = 92c1cd631c95e2775f9d117cae776e88377ae66fcf7de8638a47abbc416155e1 ] &&
    [ "$(tree_hash "$tmp/out/TTSResources")" = c683971b0ae8cc8fa71c9a05243853c9fc1c52777f9f3aa9b755f2f3c8d26db3 ] ||
        { echo "fetch-firmware: iOS 4.3.5 files do not match the pinned hashes" >&2; exit 1; }
    place ios4
fi

if [ "$(file_hash "$fw/ios6/voiced")" != 7718ebca2ed064e573f1d2bbc145d825f3f734f13fe18c0f368b8d77f1f3024e ] ||
   [ "$(tree_hash "$fw/ios6/TTSResources")" != f7453a0a7fe6514d82b3aba031e7844c29d5d1bd789b5995a8804bbb288ea263 ]; then
    echo "fetch-firmware: downloading iOS 6.1.4"
    rootfs https://secure-appldnld.apple.com/iOS6.1/091-3423.20130502.Tr3Lz/iPhone5,2_6.1.4_10B350_Restore.ipsw 048-2944-001.dmg
    dmg extract "$tmp/rootfs.dmg" "$tmp/rootfs.img" \
        -k 26636364204d5705d7aace7293e740616323eae2fd6c2d5aa7915b2ce7b22fa4ad8f7669 > /dev/null
    rm "$tmp/rootfs.dmg"
    7zz x -y -snl -bso0 -bsp0 -o"$tmp/x" "$tmp/rootfs.img" "BrightonMaps10B350.N42OS/$vs/*" 2> /dev/null || true
    mkdir "$tmp/out"
    mv "$tmp/x/BrightonMaps10B350.N42OS/$vs/Support/voiced" "$tmp/x/BrightonMaps10B350.N42OS/$vs/TTSResources" "$tmp/out/"
    [ "$(file_hash "$tmp/out/voiced")" = 7718ebca2ed064e573f1d2bbc145d825f3f734f13fe18c0f368b8d77f1f3024e ] &&
    [ "$(tree_hash "$tmp/out/TTSResources")" = f7453a0a7fe6514d82b3aba031e7844c29d5d1bd789b5995a8804bbb288ea263 ] ||
        { echo "fetch-firmware: iOS 6.1.4 files do not match the pinned hashes" >&2; exit 1; }
    place ios6
fi

if [ "$(file_hash "$fw/ios7/voiced")" != c612358d842b23ffb0de478d19808ee29a9050cd45eb1ab362299e3d59843d5c ] ||
   [ "$(tree_hash "$fw/ios7/TTSResources")" != 5ba0f3034f7cb917c923d0b264dc745efcdd772eebfad03ce231f714dfbaeb10 ]; then
    echo "fetch-firmware: downloading iOS 7.1.2"
    rootfs https://secure-appldnld.apple.com/iOS7.1/031-4821.20140627.ZhtJx/iPhone6,1_7.1.2_11D257_Restore.ipsw 058-4438-009.dmg
    dmg extract "$tmp/rootfs.dmg" "$tmp/rootfs.img" \
        -k ff95d392a307dfd6bb4f6d9ad4ef5db2ab50e015cee5366b5195090a1b4f4c84a86f30f5 > /dev/null
    rm "$tmp/rootfs.dmg"
    # The image holds symlinks pointing outside it; -snl keeps them as links.
    7zz x -y -snl -bso0 -bsp0 -o"$tmp/x" "$tmp/rootfs.img" "Sochi11D257.N51OS/$vs/*" 2> /dev/null || true
    mkdir "$tmp/out"
    mv "$tmp/x/Sochi11D257.N51OS/$vs/Support/voiced" "$tmp/x/Sochi11D257.N51OS/$vs/TTSResources" "$tmp/out/"
    [ "$(file_hash "$tmp/out/voiced")" = c612358d842b23ffb0de478d19808ee29a9050cd45eb1ab362299e3d59843d5c ] &&
    [ "$(tree_hash "$tmp/out/TTSResources")" = 5ba0f3034f7cb917c923d0b264dc745efcdd772eebfad03ce231f714dfbaeb10 ] ||
        { echo "fetch-firmware: iOS 7.1.2 files do not match the pinned hashes" >&2; exit 1; }
    place ios7
fi

if [ "$(file_hash "$fw/ios10/TTSSpeechBundle.arm64")" != c9edde136b44bd4f27ee94627bf79bf8596f8970f90f108dd190a9626fa59f28 ]; then
    echo "fetch-firmware: downloading iOS 10.3.3"
    rootfs http://appldnld.apple.com/ios10.3.3/091-23304-20170719-CA9AC9AC-6977-11E7-9507-349100BA0AE3/iPhone_7_10.3.3_14G60_Restore.ipsw 058-75436-063.dmg
    b=System/Library/TTSPlugins/TTSSpeechBundle.speechbundle
    7zz x -y -bso0 -bsp0 -o"$tmp/x" "$tmp/rootfs.dmg" "$b/TTSSpeechBundle*" 2> /dev/null || true
    rm "$tmp/rootfs.dmg"
    "$M2E_PYTHON" -I "$root/scripts/decmpfs.py" "$tmp/x"
    mkdir "$tmp/out"
    llvm-lipo -thin arm64 "$tmp/x/$b/TTSSpeechBundle" -output "$tmp/out/TTSSpeechBundle.arm64"
    [ "$(file_hash "$tmp/out/TTSSpeechBundle.arm64")" = c9edde136b44bd4f27ee94627bf79bf8596f8970f90f108dd190a9626fa59f28 ] ||
        { echo "fetch-firmware: iOS 10.3.3 engine does not match the pinned hash" >&2; exit 1; }
    place ios10
fi

if [ "$(tree_hash "$fw/ios15/TTSResources")" != 46866091ae04b5ac745c910e8c5e14445014f788b7b52cbb75c1175dded28ead ]; then
    echo "fetch-firmware: downloading iOS 15.8.8"
    rootfs https://updates.cdn-apple.com/2025FallFCS/fullrestores/122-77496/774C7319-F63C-4C05-9C6C-49F5F0966540/iPhone_4.7_P3_15.8.8_19H422_Restore.ipsw 098-68844-067.dmg
    7zz x -y -bso0 -bsp0 -o"$tmp/x" "$tmp/rootfs.dmg" "$vs/TTSResources/*" 2> /dev/null || true
    rm "$tmp/rootfs.dmg"
    "$M2E_PYTHON" -I "$root/scripts/decmpfs.py" "$tmp/x"
    mkdir "$tmp/out"
    mv "$tmp/x/$vs/TTSResources" "$tmp/out/"
    [ "$(tree_hash "$tmp/out/TTSResources")" = 46866091ae04b5ac745c910e8c5e14445014f788b7b52cbb75c1175dded28ead ] ||
        { echo "fetch-firmware: iOS 15.8.8 voices do not match the pinned hash" >&2; exit 1; }
    place ios15
fi

if [ "$(file_hash "$fw/ios16/TextToSpeechMauiSupport")" != 6d918505998fbc7a593347ee3274cb2faf0de6ab686fcbc17da37d6c7e9438b0 ] ||
   [ ! -s "$fw/ios16/dsc-meta.json" ] ||
   [ "$(tree_hash "$fw/ios16/TTSResources/common")" != 754ea71b19e794a920abdcef44b6f02c2dd3eb7cd6ddbc932abb64fe4bffe34c ] ||
   [ ! -s "$fw/ios16/TTSResources/rules/de-DE/user.rules" ] ||
   [ "$(file_hash "$fw/ios16/kona/eci.dylib")" != fc1e73dada638454a3c3b3fc425af32a0c814152c3df3eb3873acaecc3d2029a ] ||
   [ ! -s "$fw/ios16/kona/voices/en-US_Reed/broker.hdr" ] ||
   [ "$(file_hash "$fw/ios16/macintalk/MacinTalk")" != 6a8f7223a885d3c4a53bc3776537734a26854b207bdce4a48962a973fdce4cd7 ] ||
   [ "$(file_hash "$fw/ios16/macintalk/SpeechDictionary")" != e5ce8032c94e69c3db7cad3660672e8cfe610612ab0eecac6ce7c4da06af3436 ] ||
   [ ! -s "$fw/ios16/macintalk/voices/en-US_Fred/broker.hdr" ]; then
    echo "fetch-firmware: downloading iOS 16.7.16"
    ipsw16=https://updates.cdn-apple.com/2025FallFCS/fullrestores/122-77006/1158E502-D76D-4226-AA06-ED5E30CD1111/iPhone10,3,iPhone10,6_16.7.16_20H392_Restore.ipsw
    rootfs "$ipsw16" 087-86593-047.dmg
    7zz x -y -bso0 -bsp0 -o"$tmp/x" "$tmp/rootfs.dmg" "System/Library/Caches/com.apple.dyld/*" 2> /dev/null || true
    rm "$tmp/rootfs.dmg"
    "$M2E_PYTHON" -I "$root/scripts/decmpfs.py" "$tmp/x"
    dsc=$tmp/x/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64
    mkdir -p "$tmp/raw" "$tmp/out/kona" "$tmp/out/macintalk"
    "${IPSW:-ipsw}" dyld extract "$dsc" TextToSpeechMauiSupport --output "$tmp/raw"
    "${IPSW:-ipsw}" dyld extract --slide "$dsc" TextToSpeechMauiSupport --output "$tmp/out"
    [ "$(file_hash "$tmp/out/TextToSpeechMauiSupport")" = 6d918505998fbc7a593347ee3274cb2faf0de6ab686fcbc17da37d6c7e9438b0 ] ||
        { echo "fetch-firmware: iOS 16.7.16 engine does not match the pinned hash" >&2; exit 1; }
    "$M2E_PYTHON" -I "$root/scripts/dsc-extract.py" \
        "$tmp/raw/TextToSpeechMauiSupport" "$tmp/out/TextToSpeechMauiSupport" \
        "$dsc" "$tmp/out/dsc-meta.json"
    # Extract MacinTalk + SpeechDictionary from the same shared cache.
    for pair in \
        MacinTalk:6a8f7223a885d3c4a53bc3776537734a26854b207bdce4a48962a973fdce4cd7 \
        SpeechDictionary:e5ce8032c94e69c3db7cad3660672e8cfe610612ab0eecac6ce7c4da06af3436; do
        mname=${pair%%:*} mhash=${pair#*:}
        "${IPSW:-ipsw}" dyld extract "$dsc" "$mname" --output "$tmp/raw"
        "${IPSW:-ipsw}" dyld extract --slide "$dsc" "$mname" --output "$tmp/out/macintalk"
        [ "$(file_hash "$tmp/out/macintalk/$mname")" = "$mhash" ] ||
            { echo "fetch-firmware: iOS 16.7.16 $mname does not match the pinned hash" >&2; exit 1; }
        "$M2E_PYTHON" -I "$root/scripts/dsc-extract.py" \
            "$tmp/raw/$mname" "$tmp/out/macintalk/$mname" \
            "$dsc" "$tmp/out/macintalk/${mname}-meta.json"
    done
    # Extract ETI Eloquence (Kona) engine and all 10 language dylibs from the same shared cache.
    for pair in \
        eci:fc1e73dada638454a3c3b3fc425af32a0c814152c3df3eb3873acaecc3d2029a \
        enu:68ebcfbc36557e9424a537db2bb2d9a993b0b5dea72f0d4d9013d80d4a24d6dd \
        eng:31c8d41ce239c059e00192d8513a84dffa3e234176c89b0c923942ede9e25cdf \
        esp:07e50b09c35263160276986b15ae15df950ab75946f1dd5772c1251f45e08a66 \
        esm:dacc1f50dd21b4dc427d5303fc20a0846067532bbc7866693505d198952c5273 \
        fra:6563552acc7b58f0fdc2b95672f482a55e3d8a3856469a2857e698888a523f39 \
        frc:5f45184040d02dcac6d20fd13c5a7631a43b30a9da71476fe607789e8a589cde \
        deu:fee064b8d87939526a675d8a7a835f814ec6a4acd9ce9c26b2b6324de699b8ab \
        ita:b5e8ae8d70b9e7b2cef3646c332ea9c6525c363fc507da78d98be91fd4bdabaa \
        ptb:a556686a6dbcd3ced099428178e23ca29560691c88bdd125a16f7218616cc9f2 \
        fin:1365cd93f02dedab6f8e7abaf4799a05263d26171e92e9442a3d8e2f7e4bfe4d; do
        kname=${pair%%:*} khash=${pair#*:}
        "${IPSW:-ipsw}" dyld extract "$dsc" "${kname}.dylib" --output "$tmp/raw"
        "${IPSW:-ipsw}" dyld extract --slide "$dsc" "${kname}.dylib" --output "$tmp/out/kona"
        [ "$(file_hash "$tmp/out/kona/${kname}.dylib")" = "$khash" ] ||
            { echo "fetch-firmware: iOS 16.7.16 ${kname}.dylib does not match the pinned hash" >&2; exit 1; }
        "$M2E_PYTHON" -I "$root/scripts/dsc-extract.py" \
            "$tmp/raw/${kname}.dylib" "$tmp/out/kona/${kname}.dylib" \
            "$dsc" "$tmp/out/kona/${kname}-meta.json"
    done
    rm -rf "$tmp/x" "$tmp/raw"
    rootfs "$ipsw16" 087-86698-044.dmg
    maui=System/Library/PrivateFrameworks/TextToSpeechMauiSupport.framework
    kona=System/Library/PrivateFrameworks/TextToSpeechKonaSupport.framework
    sdict=System/Library/PrivateFrameworks/SpeechDictionary.framework
    7zz x -y -bso0 -bsp0 -o"$tmp/x" "$tmp/rootfs.dmg" \
        "$maui/TTSResources/common/*" \
        "$maui/TTSResources/*/pronunciation_rules" \
        "$maui/TTSResources/*/*/Contents/userdct_*.dat" \
        "$maui/TTSResources/en-US/*/Info.plist" \
        "$maui/TTSResources/en-US/*/Contents/VoiceBundle/*" \
        "$sdict/*" \
        "$kona/KonaVoicePresets.plist" \
        "$kona/Dictionaries/*" 2> /dev/null || true
    rm "$tmp/rootfs.dmg"
    "$M2E_PYTHON" -I "$root/scripts/decmpfs.py" "$tmp/x"
    mkdir -p "$tmp/out/TTSResources"
    mv "$tmp/x/$maui/TTSResources/common" "$tmp/out/TTSResources/"
    [ "$(tree_hash "$tmp/out/TTSResources/common")" = 754ea71b19e794a920abdcef44b6f02c2dd3eb7cd6ddbc932abb64fe4bffe34c ] ||
        { echo "fetch-firmware: iOS 16.7.16 common resources do not match the pinned hash" >&2; exit 1; }
    "$M2E_PYTHON" -I "$root/scripts/unpack-ios16-resources.py" "$tmp/x" "$tmp/out"
    place ios16
fi

for era in mac107 mac108 mac109; do
    if [ ! -f "$fw/$era/.compacts" ]; then
        "$M2E_PYTHON" -I "$root/scripts/fetch-mac-compacts.py" "$fw" "$era"
    fi
done

if [ ! -s "$fw/macintalk68k/macintalk1/common/macintalk1/DRVR_1030.bin" ] ||
   [ ! -s "$fw/macintalk68k/macintalk2/common/macintalk2/Cecy_1.bin" ] ||
   [ ! -s "$fw/macintalk68k/macintalkpro_es/common/macintalkespanol/gtse_99.bin" ] ||
   [ ! -s "$fw/macintalk68k/macintalkpro_es/es-MX_Carlos/broker.hdr" ]; then
    echo "fetch-firmware: downloading classic 68k MacinTalk 1, MacinTalk 2, and PlainTalk 1.5 (Spanish Pro)"
    mkdir -p "$tmp/mt68k"
    fetch_mg() {
        local file=$1 sha=$2 dest=$3
        for base in https://old.mac.gdn/apps https://gardenmirror.oldapplestuff.com/apps; do
            if curl -fsSL -o "$dest" "$base/$file"; then
                if [ "$(file_hash "$dest")" = "$sha" ]; then
                    return 0
                fi
                echo "fetch-firmware: hash mismatch for $base/$file" >&2
            fi
        done
        echo "fetch-firmware: failed to fetch $file" >&2
        exit 1
    }
    fetch_mg outSPOKEN.bin 55e62b2374d1314674ab8f2a080ff4f7fd3f7b6c5253f1f3c971b7f7e468e73b "$tmp/mt68k/outSPOKEN.bin"
    fetch_mg PlainTalk_1.5.sit 400b799e6e733ab8a04589a339dd1be7b2f06035e19e01e2c0e0ad9e3a8ffcd9 "$tmp/mt68k/PlainTalk_1.5.sit"
    unar -q -f -forks visible -o "$tmp/mt68k/pt15" "$tmp/mt68k/PlainTalk_1.5.sit"
    "$M2E_PYTHON" -I "$root/scripts/unpack-macintalk68k.py" \
        "$tmp/mt68k/outSPOKEN.bin" "$tmp/mt68k/pt15" "$tmp/out"
    place macintalk68k
fi
