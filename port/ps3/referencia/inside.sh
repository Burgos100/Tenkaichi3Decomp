#!/bin/bash
# Runs inside the bt3-ref container: see run.sh, which holds the usage and the format of what it writes.
set -euo pipefail
TICKS="$1"
KEY="$2"   # image and source tree: names the finished program in the cache
DKEY="$3"  # disc folder: names the split archives in the cache
OUT=/repo/port/build/referencia
# the sources of the commit run.sh chose, on stdin
mkdir -p /src && tar -xf - -C /src
cd /src
mkdir -p port/build "$OUT"
rm -rf "$OUT/a" "$OUT/b"

BIN=/cache/bin/$KEY
if [ ! -f "$BIN/ok" ]; then
    # BT3_SKELETON: the data tables blank, filled at start from the disc's own programs (no split step needed)
    export BT3_CC=clang64 BT3_SKELETON=1
    # 4 compile processes, not 16 (this PC is shared)
    sed -i 's/ProcessPoolExecutor(16)/ProcessPoolExecutor(4)/' port/tools/undefined.py
    PATH="/opt/ccache:$PATH" python3 port/tools/undefined.py > "$OUT/compile.txt" 2>&1 || { tail -20 "$OUT/compile.txt"; exit 1; }
    if grep -q "^FAILED" "$OUT/compile.txt"; then grep "^FAILED" "$OUT/compile.txt" | head -20; exit 1; fi
    python3 port/tools/link.py
    mkdir -p "$BIN"
    cp port/build/bt3_64 port/build/bt3_64.dat port/build/bt3_64.mem port/build/stubs.txt "$BIN/"
    touch "$BIN/ok"
else
    echo "program: from the cache"
    cp "$BIN"/bt3_64* port/build/
fi

# the layout the PC build reads: one file per archive entry, and the disc tree itself as gamedata/disc
DATA=/cache/data-$DKEY
if [ ! -f "$DATA/ok" ]; then
    rm -rf "$DATA"
    python3 - "$DATA" <<'PY'
import pathlib, sys
tool = {}
exec(open("port/tools/extract_disc.py").read().replace("\nmain()\n", "\n"), tool)
for afs in sorted(pathlib.Path("/disc/DATA").glob("*.AFS")):
    print(afs.name, tool["split_afs"](afs, pathlib.Path(sys.argv[1]) / afs.stem.lower()), "files")
PY
    ln -s /disc "$DATA/disc"
    touch "$DATA/ok"
fi

cp port/build/bt3_64.mem "$OUT/globals.mem"
cp "$BIN/stubs.txt" "$OUT/"
nm -n -S port/build/bt3_64 > "$OUT/symbols.txt"

# the two runs at once, each in its own folder; the same environment in both (it is part of the process's memory)
run() {
    mkdir -p "/run/$1/port/build" "$OUT/$1"
    cd "/run/$1"
    ln -sfn "$DATA" gamedata
    env BT3_DEMO=1 BT3_GS=none BT3_NOSOUND=1 BT3_SETTINGS= BT3_SAVES=saves \
        BT3_AT="$TICKS" BT3_HASH=hash.txt BT3_STATE=1 BT3_STATE_DUMP="${BT3_STATE_DUMP:-0}" BT3_SOUND_TICKS=1 timeout 900 /src/port/build/bt3_64 > "$OUT/$1/log.txt" 2>&1 \
        || { echo "run $1 failed"; tail -20 "$OUT/$1/log.txt"; return 1; }
    grep -q "battle finished" "$OUT/$1/log.txt" || { echo "run $1: the fight did not finish"; tail -20 "$OUT/$1/log.txt"; return 1; }
    for t in ${TICKS//,/ }; do
        cp "port/build/heap_$t.bin" "port/build/glob_$t.bin" "$OUT/$1/"
    done
    cp hash.txt "$OUT/$1/"
    if [ -f port/build/heap_state.bin ]; then cp port/build/heap_state.bin "$OUT/$1/"; fi
}
run a & pa=$!
run b & pb=$!
wait $pa
wait $pb
cd /src
for run in a b; do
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
