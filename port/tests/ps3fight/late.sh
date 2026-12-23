#!/usr/bin/env bash
# late_input (port/src/plat_stub.c): the attract demo's fight with the blanks waited for after the pads are read, and
# before. It must be the same fight, and what the game waits for between its pads and its picture must be gone.
#   late.sh <the disc's folder> <work folder>      as run.sh
set -e
here="$(cd "$(dirname "$0")" && pwd)"
for on in 0 1; do
    bash "$here/run.sh" "$1" "$2/$on" fps_unlock=0 late_input=$on > /dev/null
    grep -a '^state' "$2/$on/log.txt" > "$2/$on.txt"
    echo "late_input=$on: $(wc -l < "$2/$on.txt") states, $(grep -a '^lag:' "$2/$on/log.txt")"
done
cmp "$2/0.txt" "$2/1.txt" && echo "ok      the same fight"
