#!/bin/bash
# PC reference: builds this checkout for Linux in Docker and runs the game's demo fight (BT3_DEMO, CPU against CPU)
# twice, with no window or sound, dumping the state at some battle ticks; the two runs must be identical.
# For Git Bash on Windows (or Linux):
#     port/ps3/referencia/run.sh <folder of the extracted disc> [ticks, default 1,60,300]
# The folder holds SLUS_216.78, BIN/DBZP.BIN and DATA/*.AFS; it is mounted read-only.
# The split archives, the finished program of each source tree and the compiler cache are kept in the Docker volume
# bt3-ref-cache (disc data: delete it with `docker volume rm bt3-ref-cache`, also if the disc folder's content changes).
#
# What is built: the commit BT3_REF, not the working tree (commit first, or BT3_REF=$(git stash create)). Default HEAD.
# BT3_REF=48d66c1, the last commit before the PS3 port, is what HEAD was checked against (its PC build reproduces the
# console's recorded fight): same heap and globals at ticks 1, 60 and 300, except words that hold program addresses.
#
# Output in port/build/referencia/ (never commit it: it holds disc data):
#   a/, b/            the two runs
#     heap_<tick>.bin   the game heap, PS2 addresses 0x3BE730..0x1EFB014 (file offset 0 = 0x3BE730), taken at the first
#                       vertical blank at which the battle clock (BtlSeq_GetClock()[0]) reads <tick>. Game pointers are
#                       4 bytes, little-endian like every value in it.
#     glob_<tick>.bin   4 bytes: the address A (little-endian) of the first byte that follows; then the program's
#                       memory [__data_start, _end). A variable at address V is at file offset 4 + V - A. Only the
#                       game's variables (the ranges of globals.mem) are kept; every other byte is zero. The scratchpad
#                       is not dumped (hash.txt covers it).
#     hash.txt          one line per vertical blank: number, checksum of the whole state (the game's globals, heap,
#                       scratchpad), checksum of the fight's values, then health, positions, clock and libc rand state
#                       (port/src/gs/state.c)
#     log.txt           the program's output
#   globals.mem       the game's global variables: "address size" (hex) per line, after two marker lines "0 x", "1 x"
#   symbols.txt       `nm -n -S` of the program: address, size, type, name
#
# Comparing with another build: the heap is at the same addresses (PS2 ones) everywhere; globals are matched by name
# through symbols.txt; words that hold the address of a function or a global differ between builds (match by name).
# (The PS3 build renames gProgress and gCommonRes: Port_Progress, Port_CommonRes. include/common.h.)
#
# Randomness: nothing to set. The seed libc rand() starts from is the constant in port/src/plat_sys.c
# (func_002BB390, 0x12345678 unless BT3_SEED), the Mersenne twister is seeded from rand() (src/sys/rand.c) and the
# vector unit's generator from a constant. The PS3 build compiles the same plat_sys.c, so it starts the same.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
DISC="${1:?usage: port/ps3/referencia/run.sh <folder of the extracted disc> [ticks]}"
TICKS="${2:-1,60,300}"
REF="${BT3_REF:-HEAD}"
if command -v cygpath > /dev/null; then ROOT="$(cygpath -m "$ROOT")"; DISC="$(cygpath -m "$DISC")"; fi
[ -f "$DISC/SLUS_216.78" ] || { echo "no SLUS_216.78 in $DISC"; exit 2; }
export MSYS_NO_PATHCONV=1
docker image inspect bt3-ps3 > /dev/null 2>&1 || docker build -t bt3-ps3 "$ROOT/port/ps3/docker"
docker build -q -t bt3-ref "$ROOT/port/ps3/referencia" > /dev/null
TREE="$(git -C "$ROOT" rev-parse "$REF^{tree}")"
IMAGE="$(docker image inspect bt3-ref --format '{{.Id}}')"
KEY="${IMAGE:7:12}-${TREE:0:16}"
DKEY="$(printf %s "$DISC" | md5sum | cut -c1-8)"
git -C "$ROOT" archive "$TREE" | docker run --rm -i --cpus=4 -e BT3_STATE_DUMP -e BT3_TEST_KO -e BT3_ROSTER -e BT3_ROSTER_START -e BT3_ROSTER_TICKS -v "$ROOT:/repo" -v "$DISC:/disc:ro" -v bt3-ref-cache:/cache \
    bt3-ref bash /repo/port/ps3/referencia/inside.sh "$TICKS" "$KEY" "$DKEY"
