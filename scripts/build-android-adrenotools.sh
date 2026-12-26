#!/usr/bin/env bash
# Builds libadrenotools (bylaws/libadrenotools, BSD-2-Clause) for android-arm64 with the NDK. It lets
# the app load a custom Vulkan driver (a Turnip build) in place of the system one. Installs into
# 3rdparty/adrenotools/: libadrenotools.a and liblinkernsbypass.a (linked into the game, see
# pkg/cli/cli.go), the hook libraries lib*.so (packed into the APK by scripts/build-android-apk.sh)
# and the header.
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
src=$root/build/adrenotools-src
build=$root/build/adrenotools-android-arm64
dst=$root/3rdparty/adrenotools
rev=8fae8ce254dfc1344527e05301e43f37dea2df80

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

if [ ! -d "$src/.git" ]; then
    mkdir -p "$(dirname "$src")"
    git clone https://github.com/bylaws/libadrenotools.git "$src"
fi
git -C "$src" fetch -q origin "$rev" 2>/dev/null || true
git -C "$src" checkout -q "$rev"
git -C "$src" submodule update --init --recursive

cmake -S "$src" -B "$build" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$ndk/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-33 -DANDROID_STL=c++_static \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON
cmake --build "$build"

mkdir -p "$dst/include"
cp -r "$src/include/adrenotools" "$dst/include/"
cp "$build/libadrenotools.a" "$dst/"
cp "$build/lib/linkernsbypass/liblinkernsbypass.a" "$dst/"
for l in hook_impl main_hook gsl_alloc_hook file_redirect_hook; do
    cp "$build/src/hook/lib$l.so" "$dst/"
done
echo "installed $dst"
ls -l "$dst"
