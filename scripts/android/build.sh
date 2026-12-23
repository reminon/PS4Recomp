#!/usr/bin/env bash
# Interactive master build script: lists the per-game build scripts of this folder and builds the chosen ones.
#
#   scripts/android/build.sh              asks which games to build (numbers separated by spaces, a for all, q to quit)
#   scripts/android/build.sh pt hm1       builds the named games without asking
#
# Every game is built by its own build-<game>.sh, which logs to ~/<game>-all.log. A failed game does not stop the
# ones after it; the summary at the end lists each result.
set -uo pipefail
dir="$(cd "$(dirname "$0")" && pwd)"

games=()
for f in "$dir"/build-*.sh; do
    n="$(basename "$f" .sh)"
    n="${n#build-}"
    [ "$n" = single ] && continue
    games+=("$n")
done
[ ${#games[@]} -gt 0 ] || { echo "no build-<game>.sh scripts in $dir" >&2; exit 1; }

chosen=()
if [ $# -gt 0 ]; then
    for n in "$@"; do
        [ -f "$dir/build-$n.sh" ] && [ "$n" != single ] || { echo "unknown game '$n' (known: ${games[*]})" >&2; exit 2; }
        chosen+=("$n")
    done
else
    echo "Games:"
    i=1
    for n in "${games[@]}"; do
        printf '  %d) %s\n' "$i" "$n"
        i=$((i + 1))
    done
    printf '  a) all\n  q) quit\n'
    read -r -p "Build which (numbers separated by spaces)? " answer
    for tok in $answer; do
        case "$tok" in
            q) exit 0 ;;
            a) chosen=("${games[@]}") ;;
            *[!0-9]* | "") echo "not a choice: $tok" >&2; exit 2 ;;
            *)
                [ "$tok" -ge 1 ] && [ "$tok" -le ${#games[@]} ] || { echo "not a choice: $tok" >&2; exit 2; }
                chosen+=("${games[$((tok - 1))]}")
                ;;
        esac
    done
    [ ${#chosen[@]} -gt 0 ] || { echo "nothing chosen" >&2; exit 2; }
fi

results=()
for n in "${chosen[@]}"; do
    echo "== building $n =="
    if "$dir/build-$n.sh"; then
        results+=("$n: ok (log ~/$n-all.log)")
    else
        results+=("$n: FAILED (log ~/$n-all.log)")
    fi
done
echo "== summary =="
printf '%s\n' "${results[@]}"
