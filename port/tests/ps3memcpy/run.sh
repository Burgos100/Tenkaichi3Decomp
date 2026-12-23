#!/usr/bin/env bash
# The PS3 build's memcpy against a byte loop (test.c), big-endian under qemu. Needs the image bt3-test-be (port/tests/ps3vu1/run.sh).
set -e
root="$(cd "$(dirname "$0")/../../.." && pwd)"
command -v cygpath >/dev/null && root="$(cygpath -m "$root")"
MSYS_NO_PATHCONV=1 docker run --rm -v "$root:/repo:ro" -w /repo bt3-test-be bash -e -c '
powerpc64-linux-gnu-gcc -mabi=elfv1 -static -O2 -maltivec -fno-builtin -fno-tree-loop-distribute-patterns -DTEST port/tests/ps3memcpy/test.c -o /tmp/test
qemu-ppc64 -cpu power8 /tmp/test'
