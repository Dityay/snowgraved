#!/usr/bin/env bash
# Builds snowgraved-cpp for aarch64 (vendor executable) or runs host unit tests.
#
#   ./build.sh         build into build/out/snowgraved
#   ./build.sh test    compile and run host unit tests
set -euo pipefail

TREE="$(cd "$(dirname "$0")" && pwd)"
NDK="${NDK:-${ANDROID_NDK_HOME:-/home/butterscotch/android-ndk-r27d}}"
BUILD_TOOLS="${BUILD_TOOLS:-/home/butterscotch/android-sdk/build-tools/34.0.0}"
ROM="${ROM:-/home/butterscotch/Downloads/MIO-KITCHEN-4.1.5-linux/coslite}"

if [[ "${1:-}" == "test" ]]; then
    mkdir -p "$TREE/build/test"
    CXX="${HOST_CXX:-g++}"
    $CXX -std=c++17 -O2 -Wall -Wextra -pthread \
        -I"$TREE/src" \
        "$TREE/tests/host_tests.cpp" \
        "$TREE/src/crypto.cpp" \
        "$TREE/src/config.cpp" \
        "$TREE/src/sysfs.cpp" \
        "$TREE/src/sensors.cpp" \
        "$TREE/src/thermal_sensors.cpp" \
        "$TREE/src/devices.cpp" \
        "$TREE/src/algos.cpp" \
        "$TREE/src/mi_thermald.cpp" \
        "$TREE/src/idle_fps.cpp" \
        -o "$TREE/build/test/host_tests"
    exec "$TREE/build/test/host_tests"
fi

PREBUILT="$NDK/toolchains/llvm/prebuilt/linux-x86_64"
SYSROOT="$PREBUILT/sysroot"
CC="$PREBUILT/bin/aarch64-linux-android34-clang++"

GEN="$TREE/build/aidl_gen"
OUT="$TREE/build/out"
BUILTINS="$(find "$PREBUILT/lib/clang" -name 'libclang_rt.builtins-aarch64-android.a' | head -n 1)"

rm -rf "$GEN" "$OUT"
mkdir -p "$GEN" "$OUT"

# 1. Generate AIDL V3 NDK bindings (@VintfStability, hash from vendor android.hardware.thermal-V3-ndk.so)
(
    cd "$TREE/aidl"
    "$BUILD_TOOLS/aidl" --lang=ndk --structured --stability=vintf --version=3 \
        --hash=4c4fc474c40b64963eb8d78b713b1095fecd72f0 \
        --out="$GEN" --header_out="$GEN" -I. \
        android/hardware/thermal/*.aidl
)

# 2. Compile C++ sources
CXXFLAGS=(
    -std=c++17 -O2 -fPIE -fvisibility=hidden
    -Wall -Wextra -Wno-unused-parameter
    -I"$TREE/include" -I"$TREE/src" -I"$GEN"
)

OBJS=()
for src in "$TREE"/src/*.cpp; do
    obj="$OUT/$(basename "${src%.cpp}").o"
    "$CC" "${CXXFLAGS[@]}" -c "$src" -o "$obj"
    OBJS+=("$obj")
done

for src in "$GEN"/android/hardware/thermal/*.cpp; do
    obj="$OUT/aidl_$(basename "${src%.cpp}").o"
    "$CC" -std=c++17 -O2 -fPIE -fvisibility=hidden -I"$TREE/include" -I"$GEN" -c "$src" -o "$obj"
    OBJS+=("$obj")
done

# 3. Link: static libc++, device libbinder_ndk + liblog
( cd "$OUT" && "$PREBUILT/bin/llvm-ar" x "$BUILTINS" emutls.c.o )
"$CC" -pie -fPIE \
    "${OBJS[@]}" \
    "$OUT/emutls.c.o" \
    -L"$TREE/lib" -L"$ROM/system/system/lib64" -lbinder_ndk -llog \
    -Wl,--whole-archive \
        "$SYSROOT/usr/lib/aarch64-linux-android/libc++_static.a" \
        "$SYSROOT/usr/lib/aarch64-linux-android/libc++abi.a" \
    -Wl,--no-whole-archive \
    -lm -ldl \
    -o "$OUT/snowgraved"

"$PREBUILT/bin/llvm-strip" --strip-unneeded "$OUT/snowgraved"
echo "built: $OUT/snowgraved"
"$PREBUILT/bin/llvm-readelf" -d "$OUT/snowgraved" | grep NEEDED || true
