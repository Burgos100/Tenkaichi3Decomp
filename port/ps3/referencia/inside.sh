#!/bin/bash
# Runs inside the bt3-ref container: see run.sh, which holds the usage and the format of what it writes.
set -euo pipefail
TICKS="$1"
OUT=/repo/port/build/referencia
# the sources of the commit run.sh chose, on stdin
mkdir -p /src && tar -xf - -C /src
cd /src
mkdir -p port/build "$OUT"
rm -rf "$OUT/a" "$OUT/b"
# BT3_SKELETON: the data tables blank, filled at start from the disc's own programs (no split step needed)
export BT3_CC=clang64 BT3_SKELETON=1
# 4 compile processes, not 16 (this PC is shared)
sed -i 's/ProcessPoolExecutor(16)/ProcessPoolExecutor(4)/' port/tools/undefined.py
python3 port/tools/undefined.py > "$OUT/compile.txt" 2>&1 || { tail -20 "$OUT/compile.txt"; exit 1; }
if grep -q "^FAILED" "$OUT/compile.txt"; then grep "^FAILED" "$OUT/compile.txt" | head -20; exit 1; fi
python3 port/tools/link.py
# the layout the PC build reads: one file per archive entry, and the disc tree itself as gamedata/disc
python3 - <<'PY'
import pathlib
tool = {}
exec(open("port/tools/extract_disc.py").read().replace("\nmain()\n", "\n"), tool)
for afs in sorted(pathlib.Path("/disc/DATA").glob("*.AFS")):
    print(afs.name, tool["split_afs"](afs, pathlib.Path("gamedata") / afs.stem.lower()), "files")
PY
ln -s /disc gamedata/disc
cp port/build/bt3_64.mem "$OUT/globals.mem"
nm -n -S port/build/bt3_64 > "$OUT/symbols.txt"
for run in a b; do
    rm -rf port/build/heap_*.bin port/build/glob_*.bin /tmp/saves
    mkdir -p "$OUT/$run"
    # the same environment both times: it is part of the process's memory
    env BT3_DEMO=1 BT3_GS=none BT3_NOSOUND=1 BT3_SETTINGS= BT3_SAVES=/tmp/saves \
        BT3_AT="$TICKS" BT3_HASH=/tmp/hash.txt timeout 600 port/build/bt3_64 > "$OUT/$run/log.txt" 2>&1 \
        || { echo "run $run failed"; tail -20 "$OUT/$run/log.txt"; exit 1; }
    grep -q "battle finished" "$OUT/$run/log.txt" || { echo "run $run: the fight did not finish"; tail -20 "$OUT/$run/log.txt"; exit 1; }
    for t in ${TICKS//,/ }; do
        mv "port/build/heap_$t.bin" "port/build/glob_$t.bin" "$OUT/$run/"
    done
    cp /tmp/hash.txt "$OUT/$run/"
    # zero everything in the glob dumps that is not the game's (the port's own variables hold host addresses that
    # change from run to run); the game's ranges are the ones make_state.py listed in globals.mem
    python3 - "$OUT/globals.mem" "$OUT/$run"/glob_*.bin <<'PY'
import struct, sys
ranges = [[int(x, 16) for x in l.split()] for l in open(sys.argv[1]).read().split("\n")[2:] if l]
for path in sys.argv[2:]:
    data = open(path, "rb").read()
    base = struct.unpack("<I", data[:4])[0]
    out = bytearray(len(data))
    out[:4] = data[:4]
    for start, size in ranges:
        a = max(start - base + 4, 4)
        b = min(start + size - base + 4, len(data))
        if a < b:
            out[a:b] = data[a:b]
    assert len(out) == len(data) and any(out[4:])
    open(path, "wb").write(out)
PY
done
grep "^bt3: tick" "$OUT/a/log.txt"
(cd "$OUT/a" && sha256sum heap_*.bin glob_*.bin hash.txt) > "$OUT/a.sha256"
(cd "$OUT/b" && sha256sum heap_*.bin glob_*.bin hash.txt) > "$OUT/b.sha256"
cat "$OUT/a.sha256"
if cmp -s "$OUT/a.sha256" "$OUT/b.sha256"; then
    echo "IDENTICAL: the two runs gave the same dumps ($(wc -l < "$OUT/a/hash.txt") vertical blanks hashed)"
else
    echo "DIFFERENT:"; diff "$OUT/a.sha256" "$OUT/b.sha256"; exit 1
fi
