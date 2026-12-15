#!/usr/bin/env bash
# Convert both engines for linux-arm64 or android-arm64, and on linux-arm64
# also build vesay. Run inside `nix develop`, after fetch-firmware.sh.
#   libve131.so  VE 1.3.1 from iOS 7.1.2's voiced: iOS 7 and 8 voices
#   libve151.so  VE 1.5.1 from iOS 10.3.3's TTSSpeechBundle: iOS 9 to 15 voices
#   libve2.so    VE 2 from iOS 16.7.16's TextToSpeechMauiSupport: iOS 16+ voices
set -euo pipefail

target=${1:?usage: build-engine.sh linux-arm64|android-arm64}
root=$(cd "$(dirname "$0")/.." && pwd)
fw=$root/work/firmware
macho2elf=${MACHO2ELF:-$root/scripts/macho2elf.py}
out=$root/work/build/$target
ndk_bin=${ANDROID_NDK_ROOT:-}/toolchains/llvm/prebuilt/linux-x86_64/bin

# Gradle packages everything under jniLibs; vesay finds the engines next to it.
case $target in
linux-arm64)
    os=linux cc=aarch64-unknown-linux-gnu-gcc libs=$out
    cxx=(--lib-dir "$AARCH64_LIBCXX") ;;
android-arm64)
    os=android cc=$ndk_bin/aarch64-linux-android26-clang libs=$out/jniLibs/arm64-v8a
    cxx=() ;;
*) echo "build-engine: unknown target $target" >&2; exit 2 ;;
esac

rm -rf "$out"
mkdir -p "$libs"

# convert LIB SOURCE MACHO2ELF_FLAGS...
convert() {
    local lib=$1 src=$2 log=$out/${1%.so}.log
    shift 2
    [ -f "$src" ] || { echo "build-engine: no $src; run fetch-firmware.sh" >&2; exit 1; }
    echo "build-engine: converting $lib for $target"
    "$M2E_PYTHON" -I "$macho2elf" "$src" -o "$libs/$lib" --workdir "$out/m2e-${lib%.so}" \
        --os "$os" --cc "$cc" --trap-missing "$@" > "$log" 2>&1 || { tail -20 "$log" >&2; exit 1; }
}

# VE 1.3.1's own code calls only libc; Apple's daemon code around it never runs.
convert libve131.so "$fw/ios7/voiced" --skip-initializers --no-cxx-runtime
# VE 1.5.1 runs Apple's C++ Gryphon components, whose globals its initializers build.
# On Android its std::string calls go to applestring.cpp, built with Apple's
# string layout, instead of libc++_shared.
case $target in
android-arm64)
    "$ndk_bin/aarch64-linux-android26-clang++" -std=c++17 -O2 -fPIC -fvisibility=hidden -Wall -Wextra \
        -D_LIBCPP_DISABLE_VISIBILITY_ANNOTATIONS -D_LIBCPP_ABI_ALTERNATE_STRING_LAYOUT \
        -c "$root/native/applestring.cpp" -o "$out/applestring.o"
    cxx+=(--extra-object "$out/applestring.o") ;;
esac
convert libve151.so "$fw/ios10/TTSSpeechBundle.arm64" "${cxx[@]}"
# VE 2 (Maui) is pure C extracted from iOS 16.7.16's dyld_shared_cache.
convert libve2.so "$fw/ios16/TextToSpeechMauiSupport" \
    --dsc-meta "$fw/ios16/dsc-meta.json" --skip-initializers --no-cxx-runtime
# ETI Eloquence (Kona) from iOS 16.7.16: C++ core engine + 10 language modules.
convert libeci.so "$fw/ios16/kona/eci.dylib" \
    --dsc-meta "$fw/ios16/kona/eci-meta.json" "${cxx[@]}"
for klang in enu eng esp esm fra frc deu ita ptb fin; do
    convert "libeci_${klang}.so" "$fw/ios16/kona/${klang}.dylib" \
        --dsc-meta "$fw/ios16/kona/${klang}-meta.json" "${cxx[@]}"
done

# MacinTalk (MacinTalk 3 + Pro + MEOW/Alex) from iOS 16.7.16:
# Darwin shim (+ FAAD2 AAC decoder for Vicki/Alex), SpeechDictionary, and MacinTalk.
mt_cxx=("${cxx[@]}")
case $target in
linux-arm64)
    if [ -n "${AARCH64_LIBCXX_DEV:-}" ] && [ -d "$AARCH64_LIBCXX_DEV/include/c++/v1" ]; then
        "${HOST_CLANGXX:-clang++}" --target=aarch64-unknown-linux-gnu -std=c++17 -O2 -fPIC -fvisibility=hidden \
            -Wall -Wextra -nostdinc++ \
            -isystem "$AARCH64_LIBCXX_DEV/include/c++/v1" \
            -isystem "$AARCH64_SYSROOT_DEV/include" \
            -D_LIBCPP_DISABLE_VISIBILITY_ANNOTATIONS -D_LIBCPP_ABI_ALTERNATE_STRING_LAYOUT \
            -c "$root/native/applestring.cpp" -o "$out/applestring-linux.o"
        mt_cxx+=(--extra-object "$out/applestring-linux.o")
    fi
    echo "build-engine: building libmacintalk_shim.so for $target"
    $cc -std=c11 -O2 -fPIC -shared -Wall -Wextra -DHAVE_FAAD2 \
        -I"$AARCH64_FAAD2_INC" "$root/native/macintalk_shim.c" \
        -L"$AARCH64_FAAD2_LIB" -lfaad -Wl,-rpath,"$AARCH64_FAAD2_LIB" \
        -Wl,-soname,libmacintalk_shim.so -Wl,-z,max-page-size=16384 \
        -lpthread -lm -ldl -o "$libs/libmacintalk_shim.so"
    ;;
android-arm64)
    faad=$root/work/build/faad2-android
    cm=$ANDROID_HOME/cmake/3.22.1/bin
    if [ "$(cat "$faad/.source" 2> /dev/null)" != "$FAAD2_SRC" ]; then
        echo "build-engine: building faad2 for $target"
        rm -rf "$faad"
        { "$cm/cmake" -S "$FAAD2_SRC" -B "$faad" -G Ninja -DCMAKE_MAKE_PROGRAM="$cm/ninja" \
              -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_ROOT/build/cmake/android.toolchain.cmake" \
              -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=26 \
              -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
              -DFAAD_BUILD_CLI=OFF &&
          "$cm/cmake" --build "$faad" --target faad -j"$(nproc)"; } > "$out/faad2.log" 2>&1 ||
            { tail -20 "$out/faad2.log" >&2; exit 1; }
        echo "$FAAD2_SRC" > "$faad/.source"
    fi
    faad_a=$(find "$faad" -name 'libfaad.a' | head -1)
    echo "build-engine: building libmacintalk_shim.so for $target"
    "$ndk_bin/aarch64-linux-android26-clang" -std=c11 -O2 -fPIC -shared -Wall -Wextra -DHAVE_FAAD2 \
        -I"$FAAD2_SRC/include" "$root/native/macintalk_shim.c" "$faad_a" \
        -Wl,--exclude-libs,ALL -Wl,-soname,libmacintalk_shim.so -Wl,-z,max-page-size=16384 -Wl,-s \
        -lm -ldl -o "$libs/libmacintalk_shim.so"
    ;;
esac
convert libspeechdict.so "$fw/ios16/macintalk/SpeechDictionary" \
    --dsc-meta "$fw/ios16/macintalk/SpeechDictionary-meta.json" \
    --darwin-abi --extra-lib "$libs/libmacintalk_shim.so" "${mt_cxx[@]}"
convert libmacintalk.so "$fw/ios16/macintalk/MacinTalk" \
    --dsc-meta "$fw/ios16/macintalk/MacinTalk-meta.json" \
    --darwin-abi --extra-lib "$libs/libmacintalk_shim.so" \
    --extra-lib "$libs/libspeechdict.so" "${mt_cxx[@]}"

# Classic 68k MacinTalk 1 (1984), MacinTalk 2 (1992), and MacinTalk Pro Spanish
# (cami, 1996) via Musashi 68k emulator + outspoken-nvda pure-C Toolbox host.
echo "build-engine: building liboutspoken.so for $target"
mus=$root/third_party/musashi
osp=$root/third_party/outspoken
mus_gen=$out/musashi-gen
if [ ! -f "$mus_gen/m68kops.c" ]; then
    mkdir -p "$mus_gen"
    cp "$mus/m68k_in.c" "$mus/m68kmake.c" "$mus_gen/"
    "${HOST_CC:-cc}" -O1 -o "$mus_gen/m68kmake" "$mus_gen/m68kmake.c"
    (cd "$mus_gen" && ./m68kmake . m68k_in.c > "$out/m68kmake.log")
fi
osp_srcs=(
    "$mus/m68kcpu.c" "$mus_gen/m68kops.c" "$mus/m68kdasm.c"
    "$mus/softfloat/softfloat.c"
    "$osp/osp_host.c" "$osp/osp_plat_posix.c"
    "$root/native/outspoken_bridge.c"
)
osp_cflags=(-O2 -fno-strict-aliasing -fPIC -shared -Wall -Wno-unused-function -Wno-unused-variable -DNDEBUG
    -I"$mus_gen" -I"$mus" -I"$osp" -I"$root/native")
case $target in
linux-arm64)
    $cc "${osp_cflags[@]}" "${osp_srcs[@]}" \
        -Wl,-soname,liboutspoken.so -Wl,-z,max-page-size=16384 \
        -lm -lpthread -o "$libs/liboutspoken.so" ;;
android-arm64)
    "$ndk_bin/aarch64-linux-android26-clang" "${osp_cflags[@]}" "${osp_srcs[@]}" \
        -Wl,-soname,liboutspoken.so -Wl,-z,max-page-size=16384 -Wl,-s \
        -lm -o "$libs/liboutspoken.so" ;;
esac

# Apple iOS 13-15 Neural Siri (Tacotron 2 + Subscale-2 WaveRNN + libve151.so frontend).
echo "build-engine: building libneuralsiri.so for $target"
ns_cxxflags=(-std=c++17 -O3 -fPIC -shared -Wall -Wextra -I"$root/native")
case $target in
linux-arm64)
    aarch64-unknown-linux-gnu-g++ "${ns_cxxflags[@]}" "$root/native/neural_siri.cpp" \
        -Wl,--version-script="$root/native/vauto/exports.map" -Wl,--gc-sections \
        -Wl,-soname,libneuralsiri.so -Wl,-z,max-page-size=16384 \
        -lm -ldl -lpthread -o "$libs/libneuralsiri.so" ;;
android-arm64)
    "$ndk_bin/aarch64-linux-android26-clang++" "${ns_cxxflags[@]}" "$root/native/neural_siri.cpp" \
        -static-libstdc++ \
        -Wl,--version-script="$root/native/vauto/exports.map" -Wl,--gc-sections \
        -Wl,-soname,libneuralsiri.so -Wl,-z,max-page-size=16384 -Wl,-s \
        -lm -ldl -o "$libs/libneuralsiri.so" ;;
esac

if [ "$target" = linux-arm64 ]; then
    $cc -O2 -Wall -Wextra -o "$out/vesay" "$root/native/vesay.c" "$root/native/engine.c" \
        -Wl,-rpath,'$ORIGIN' -ldl -lpthread
fi

# The iOS 3 to 6 engines are 32-bit ARM, which arm64-only phones cannot run,
# so each bridge library carries one as an image and runs it inside dynarmic.
if [ "$target" = android-arm64 ]; then
    # Kept between builds, since dynarmic takes minutes; rebuilt when its source changes.
    dyn=$root/work/build/dynarmic-android
    cm=$ANDROID_HOME/cmake/3.22.1/bin
    if [ "$(cat "$dyn/.source" 2> /dev/null)" != "$DYNARMIC_SRC" ]; then
        echo "build-engine: building dynarmic for $target"
        rm -rf "$dyn"
        { "$cm/cmake" -S "$DYNARMIC_SRC" -B "$dyn" -G Ninja -DCMAKE_MAKE_PROGRAM="$cm/ninja" \
              -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_ROOT/build/cmake/android.toolchain.cmake" \
              -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=26 -DANDROID_STL=c++_shared \
              -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
              -DDYNARMIC_USE_BUNDLED_EXTERNALS=ON -DDYNARMIC_TESTS=OFF -DDYNARMIC_WARNINGS_AS_ERRORS=OFF \
              -DDYNARMIC_USE_PRECOMPILED_HEADERS=OFF -DBoost_INCLUDE_DIR="$BOOST_INCLUDE" -DBoost_NO_BOOST_CMAKE=ON \
              -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=BOTH -DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=BOTH &&
          "$cm/cmake" --build "$dyn" -j"$(nproc)"; } > "$out/dynarmic.log" 2>&1 ||
            { tail -20 "$out/dynarmic.log" >&2; exit 1; }
        echo "$DYNARMIC_SRC" > "$dyn/.source"
    fi
fi

# bridge LIB VOICED [ENTRY=ADDRESS...]
bridge() {
    local lib=$1 voiced=$2 img=$out/${1%.so}.img
    shift 2
    echo "build-engine: building $lib for $target"
    [ -f "$voiced" ] || { echo "build-engine: no $voiced; run fetch-firmware.sh" >&2; exit 1; }
    "$M2E_PYTHON" -I "$root/scripts/armv7-image.py" "$voiced" "$img" "$@" > /dev/null
    local src=("$root/native/vauto/bridge.cpp" -x assembler-with-cpp "-DIMAGE=\"$img\""
               "$root/native/vauto/image.S" -x none)
    case $target in
    android-arm64)
        # Only atzb_* is exported; the static C++ runtime and dynarmic stay private.
        "$ndk_bin/aarch64-linux-android26-clang++" -std=c++20 -O2 -fPIC -shared -Wall -Wextra \
            -I"$root/native" -I"$DYNARMIC_SRC/src" -I"$DYNARMIC_SRC/externals/mcl/include" -I"$BOOST_INCLUDE" \
            "${src[@]}" "$dyn/src/dynarmic/libdynarmic.a" "$dyn/externals/mcl/src/libmcl.a" \
            "$dyn/externals/fmt/libfmt.a" -static-libstdc++ \
            -Wl,--version-script="$root/native/vauto/exports.map" -Wl,--gc-sections \
            -Wl,-z,max-page-size=16384 -Wl,-s -o "$libs/$lib" ;;
    linux-arm64)
        # Tested on this machine's own architecture, where nixpkgs builds dynarmic.
        mkdir -p "$out/host"
        c++ -std=c++20 -O2 -fPIC -shared -Wall -Wextra -I"$root/native" -I"$HOST_DYNARMIC/include" \
            "${src[@]}" -L"$HOST_DYNARMIC/lib" -ldynarmic -Wl,-rpath,"$HOST_DYNARMIC/lib" \
            -o "$out/host/$lib" ;;
    esac
}

# iOS 5 and 6: Vocalizer for Automotive, symbols intact.
bridge libvauto.so "$fw/ios6/voiced"
# iOS 3 and 4: Vocalizer for Mobile, stripped; its entry points were found by
# the API's own log strings and the "SLCs" handle magic.
bridge libvmobile.so "$fw/ios4/voiced" ttsInitialize=0xc9618 ttsOpen=0xc90f0 \
    ttsSetParamList=0xca98c ttsSetOutDevice=0xc83b0 ttsProcessText2Speech=0xca738 \
    ttsResourceLoad=0xca85c ttsStop=0xc86f8

if [ "$target" = linux-arm64 ]; then
    cc -O2 -Wall -Wextra -o "$out/host/vesay" "$root/native/vesay.c" "$root/native/engine.c" \
        -Wl,-rpath,'$ORIGIN' -ldl -lpthread
fi
echo "build-engine: $(ls "$libs"/*.so | tr '\n' ' ')"
