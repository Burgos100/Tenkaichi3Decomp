#!/usr/bin/env bash
# The uploads the PS3 build puts off against the PC build's (test_upload.c), on x86-64 and on big-endian ppc64 under
# qemu, in ps3vu1's container (run that test once before). Prints OK when both leave the same.
set -e
root="$(cd "$(dirname "$0")/../../.." && pwd)"
command -v cygpath >/dev/null && root="$(cygpath -m "$root")"
MSYS_NO_PATHCONV=1 docker run --rm -v "$root:/repo:ro" bt3-test-be bash -e -c '
cd /repo
F="-std=gnu99 -O2 -static -ffp-contract=off -fno-strict-aliasing -w -DPORT -Iinclude -Iport/include -Iport/src"
S="-include sys/mman.h port/tests/ps3upload/test_upload.c -Wl,--unresolved-symbols=ignore-all" # the back end, which nothing here calls
gcc $F $S -o /tmp/pc -lm
powerpc64-linux-gnu-gcc $F -DPORT_PS3=1 -maltivec $S -o /tmp/ps3 -lm
/tmp/pc >/tmp/pc.txt
qemu-ppc64 /tmp/ps3 >/tmp/ps3.txt
diff /tmp/pc.txt /tmp/ps3.txt >/tmp/diff || { head -20 /tmp/diff; exit 1; }
tail -1 /tmp/pc.txt; echo "OK: $(wc -l </tmp/pc.txt) lines, the same on both"'
