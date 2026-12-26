#!/bin/bash
# Flash and capture images built by ab_build.sh. PORT is the board's serial port; or, for boards shared
# between sessions, WITH_BOARD is a command that sets PORT and is run as `$WITH_BOARD BOARD -- command`.
#
#   ab_run.sh BOARD CONFIG...     output in ../build/results/CONFIG_{base,new}.txt (VARIANTS as in ab_build.sh)
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
board=${1:?usage: ab_run.sh BOARD CONFIG...}
shift
turn=()
[[ -n ${WITH_BOARD:-} ]] && turn=("$WITH_BOARD" "$board" --)
results=$here/../build/results
mkdir -p "$results"
for config in "$@"; do
    variants="base new"
    [[ $config == lpc_* ]] && variants=new
    variants=${VARIANTS:-$variants}
    for variant in $variants; do
        image=$here/../build/board/$config/$variant
        if ! grep -q 'Smallest app partition' "$image/build.log" 2> /dev/null; then
            echo "$board $config $variant: no image" >&2
            continue
        fi
        ${turn[@]+"${turn[@]}"} python3 "$here/flash_and_capture.py" "$image" > "$results/${config}_$variant.txt" 2> "$results/${config}_$variant.err"
        echo "$board $config $variant: exit $?, $(grep -c . "$results/${config}_$variant.txt") lines"
    done
done
