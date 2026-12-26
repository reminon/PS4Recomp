#!/usr/bin/env bash
# Cross-builds 3rdparty/shadgpu (shadPS4's video core, GnmDriver and VideoOut) for android-arm64
# with the NDK and installs it as 3rdparty/shadgpu/libshadgpu_android_arm64.a. Needs
# 3rdparty/gcn-recompiler (its headers and archive) and a host glslang for the host shaders.
#
# NDK discovery and the third-party sources follow scripts/build-android-gcn.sh and
# scripts/fetch-shadgpu-deps.sh. SHADGPU_ANDROID_BUILD names the build directory.
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
src=$root/3rdparty/shadgpu
build=${SHADGPU_ANDROID_BUILD:-$root/build/shadgpu-android-arm64}
deps=${SHADGPU_DEPS_DIR:-$root/build/shadgpu-deps}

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
if ! command -v glslang >/dev/null && ! command -v glslangValidator >/dev/null; then
    echo "glslang not found on the host (Arch: pacman -S glslang)" >&2
    exit 1
fi

"$root/scripts/fetch-shadgpu-deps.sh"

cmake -S "$src" -B "$build" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$ndk/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-33 -DANDROID_STL=c++_static \
    -DCMAKE_BUILD_TYPE=Release -DSHADGPU_DEPS_DIR="$deps"
cmake --build "$build"

# One archive: the library plus abseil's objects it needs.
out=$src/libshadgpu_android_arm64.a
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
ar=$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-ar
{
    echo "CREATE $out"
    echo "ADDLIB $build/libshadgpu.a"
    find "$build/abseil" -name '*.a' | sort | sed 's/^/ADDLIB /'
    echo "SAVE"
    echo "END"
} | "$ar" -M
echo "installed $out"
