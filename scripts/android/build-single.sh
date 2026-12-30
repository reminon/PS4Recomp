#!/usr/bin/env bash
# Builds a game with one executable (eboot.bin) into one APK.
#
#   scripts/android/build-single.sh <game folder under the games dir> <title ID folder> <APK title> [icon id]
#
# The per-game scripts (build-pt.sh, build-hm1.sh, build-hm2.sh) call this with their game's values.
# The optional icon id selects assets/android-icons/<icon id>/res without changing the APK title or app id.
set -euo pipefail
. "$(dirname "$0")/lib.sh"
[ $# -ge 3 ] && [ $# -le 4 ] || { echo "usage: $0 <game folder> <title ID folder> <APK title> [icon id]" >&2; exit 2; }
game="$1" title_id="$2" title="$3" icon_id="${4:-}"
run_logged "$game-all.log" "$0" "$@"
root="$games_dir/$game/$title_id"
out="$out_dir/$game-android"
if [ -n "$icon_id" ]; then
    export PS4_ANDROID_ICON_RES="${PS4_ANDROID_ICON_RES:-$repo/assets/android-icons/$icon_id/res}"
fi
emit_and_compile "$root" eboot.bin "$out"
package_apk "$out" "$title"
