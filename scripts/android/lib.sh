#!/usr/bin/env bash
# Shared helpers of the per-game Android build scripts in this folder.
#
# A game is built in three steps: emit the guest executable to ARM64 assembly (ps4-recomp), compile it
# (ninja), and package the result into an APK (scripts/build-android-apk.sh). Each build-<game>.sh
# sets the game's folder, executables and APK title and calls these helpers.
#
# Environment:
#   PS4_GAMES_DIR  folder holding the extracted games (default ~/games)
#   PS4_OUT_DIR    folder for the build output (default ~/out)
#   PS4_KEEP_SYMBOLS is set to 1 so that the profile symbolizer can name guest functions.
set -euo pipefail

repo="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
games_dir="${PS4_GAMES_DIR:-$HOME/games}"
out_dir="${PS4_OUT_DIR:-$HOME/out}"
export PS4_KEEP_SYMBOLS=1

# run_logged <log name> <script> [args...]: runs the calling script again under `script -e`, so that
# progress bars stay live and the whole output goes to ~/<log name>. Call it first in a build script.
run_logged() {
    local log="$1"
    shift
    if [ -z "${PS4_BUILD_LOGGED:-}" ]; then
        PS4_BUILD_LOGGED=1 exec script -e -c "$(printf '%q ' bash "$@")" "$HOME/$log"
    fi
}

# emit_and_compile <game root> <executable, relative to the game root> <out dir>
emit_and_compile() {
    local root="$1" elf="$2" out="$3"
    [ -f "$root/$elf" ] || { echo "$root/$elf not found" >&2; return 1; }
    (cd "$repo" && go run ./cmd/ps4-recomp -target android-arm64 -compile=false -elf "$root/$elf" -app-dir "$root" -out "$out")
    ninja -C "$out"
}

# package_apk <out dir> <title> [name=<out dir>]...
package_apk() {
    (cd "$repo" && scripts/build-android-apk.sh "$@")
}
