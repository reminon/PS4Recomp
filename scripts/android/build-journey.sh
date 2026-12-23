#!/usr/bin/env bash
# Builds the Journey collection as one APK: the collection's launcher (eboot.bin, whose menu starts the games
# with sceSystemServiceLoadExec) plus Journey, Flower and flOw as its extra executables. Log: ~/journey-all.log
set -euo pipefail
. "$(dirname "$0")/lib.sh"
run_logged journey-all.log "$0" "$@"
root="$games_dir/journey/CUSA02172"
emit_and_compile "$root" eboot.bin "$out_dir/journey-android"
extras=()
for e in journey:Journey/Journey.elf flower:Flower/flower.elf flow:FlOw/flOw.elf; do
    name="${e%%:*}"
    emit_and_compile "$root" "${e#*:}" "$out_dir/journey-$name-android"
    extras+=("$name=$out_dir/journey-$name-android")
done
package_apk "$out_dir/journey-android" Journey "${extras[@]}"
