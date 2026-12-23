#!/usr/bin/env bash
# Builds a game with one executable (eboot.bin) into one APK.
#
#   scripts/android/build-single.sh <game folder under the games dir> <title ID folder> <APK title>
#
# The per-game scripts (build-pt.sh, build-hm1.sh, build-hm2.sh) call this with their game's values.
set -euo pipefail
. "$(dirname "$0")/lib.sh"
[ $# -eq 3 ] || { echo "usage: $0 <game folder> <title ID folder> <APK title>" >&2; exit 2; }
game="$1" title_id="$2" title="$3"
run_logged "$game-all.log" "$0" "$@"
root="$games_dir/$game/$title_id"
out="$out_dir/$game-android"
emit_and_compile "$root" eboot.bin "$out"
package_apk "$out" "$title"
