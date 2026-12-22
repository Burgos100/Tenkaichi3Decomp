#!/usr/bin/env bash
# The vertex unit's data on both byte orders (test_vu1.c): the PC build on x86-64 and the PS3 build on big-endian
# ppc64 under qemu, in a container of its own. Prints OK when both leave the same.
#   run.sh [<folder with streams> [<file in it> <offset> <program: 0 model, 4 stage>]...]
set -e
root="$(cd "$(dirname "$0")/../../.." && pwd)"
command -v cygpath >/dev/null && root="$(cygpath -m "$root")"
data="${1:-$root/port/tests/ps3vu1}"
[ $# -gt 0 ] && shift
docker build -q -t bt3-test-be - >/dev/null <<'D'
FROM ubuntu:24.04
RUN apt-get update && apt-get install -y --no-install-recommends gcc libc6-dev gcc-powerpc64-linux-gnu libc6-dev-ppc64-cross qemu-user python3 && rm -rf /var/lib/apt/lists/*
D
MSYS_NO_PATHCONV=1 docker run --rm -v "$root:/repo:ro" -v "$data:/data:ro" -w /data bt3-test-be bash -e -c '
cd /repo
python3 -B scripts/vuasm.py -o /tmp/vutext.bin src/vu1/prog{0,1,2a,2b,4,5,6,7,8}.vsm
F="-std=gnu99 -O2 -static -ffp-contract=off -fno-strict-aliasing -w -DPORT -Iinclude -Iport/include -Iport/src"
S="port/tests/ps3vu1/test_vu1.c port/tests/ps3vu1/core.c -Wl,--unresolved-symbols=ignore-all" # the back end, which nothing here calls
gcc $F $S -o /tmp/pc -lm
powerpc64-linux-gnu-gcc $F -DPORT_PS3=1 -maltivec $S -o /tmp/ps3 -lm
cd /data
/tmp/pc /tmp/vutext.bin "$@" >/tmp/pc.txt 2>/tmp/pc.err || { tail /tmp/pc.err; exit 1; }
qemu-ppc64 /tmp/ps3 /tmp/vutext.bin "$@" >/tmp/ps3.txt 2>/tmp/ps3.err || { tail /tmp/ps3.err; exit 1; }
diff /tmp/pc.txt /tmp/ps3.txt >/tmp/diff || { head -20 /tmp/diff; exit 1; }
tail -1 /tmp/pc.txt; echo "OK: $(wc -l </tmp/pc.txt) lists, the same on both"
' sh "$@"
