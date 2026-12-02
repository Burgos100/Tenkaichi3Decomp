#!/bin/bash
# Package the linked ELF as a SELF.
#   rpcs3: plain type-4 SELF, copied as EBOOT.BIN (RPCS3 has no RAP license for exdata)
#   hw:    NPDRM type-8 EBOOT.BIN (the XMB rejects a plain type-4 SELF with 80029530)
# Usage: package.sh rpcs3|hw [outdir]
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"
source port/ps3/env.sh
MODE="${1:?usage: package.sh rpcs3|hw [outdir]}"
OUTDIR="${2:-$ROOT/port/build/ps3}"
ELF="$ROOT/port/build/ps3/bt3.elf"
mkdir -p "$OUTDIR"
if [ "$MODE" = rpcs3 ]; then
    make_self "$ELF" "$OUTDIR/EBOOT.BIN"
elif [ "$MODE" = hw ]; then
    make_self_npdrm "$ELF" "$OUTDIR/EBOOT.BIN" UP0001-BT3P00001_00-0000000000000000
    cp "$ROOT/port/build/ps3/EBOOT.BIN.dat" "$OUTDIR/EBOOT.BIN.dat"
else
    echo "unknown mode: $MODE" >&2
    exit 1
fi
sha256sum "$OUTDIR/EBOOT.BIN"
