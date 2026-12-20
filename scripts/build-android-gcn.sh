#!/usr/bin/env bash
# Cross-builds the GCN shader translator (3rdparty/gcn-recompiler) for android-arm64 with the NDK
# and installs it as 3rdparty/gcn-recompiler/libgcn_recompiler_android_arm64.a, the library the
# android-arm64 target links. SPIRV-Cross is not needed: the translator's SPIR-V goes to Vulkan.
#
# The NDK is found as the CLI finds it: ANDROID_NDK_HOME, ANDROID_NDK_ROOT or ANDROID_NDK, else
# the newest ndk/<version> under ANDROID_HOME, ANDROID_SDK_ROOT, /opt/android-sdk or
# /usr/lib/android-sdk. GCN_ANDROID_BUILD names the build directory.
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
src=$root/3rdparty/gcn-recompiler
build=${GCN_ANDROID_BUILD:-$root/build/gcn-android-arm64}

ndk=${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-${ANDROID_NDK:-}}}
if [ -z "$ndk" ]; then
    for sdk in "${ANDROID_HOME:-}" "${ANDROID_SDK_ROOT:-}" /opt/android-sdk /usr/lib/android-sdk; do
        [ -n "$sdk" ] || continue
        cand=$(ls -d "$sdk"/ndk/* 2>/dev/null | sort -V | tail -n 1 || true)
        if [ -n "$cand" ]; then
            ndk=$cand
            break
        fi
    done
fi
if [ -z "$ndk" ] || [ ! -f "$ndk/build/cmake/android.toolchain.cmake" ]; then
    echo "no Android NDK found; set ANDROID_NDK_HOME" >&2
    exit 1
fi

cmake -S "$src" -B "$build" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$ndk/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-33 -DANDROID_STL=c++_static \
    -DCMAKE_BUILD_TYPE=Release -DGCN_BUILD_MSL=OFF -DGCN_BUILD_TOOLS=OFF
cmake --build "$build"
cp "$build/libgcn_recompiler.a" "$src/libgcn_recompiler_android_arm64.a"
echo "installed $src/libgcn_recompiler_android_arm64.a"
