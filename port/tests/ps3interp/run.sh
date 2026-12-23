#!/usr/bin/env bash
# The picture between two steps (port/ps3/gs_interp3d.c) against the true one half way (test.c), big-endian under qemu.
# Needs the image bt3-test-be (port/tests/ps3vu1/run.sh).
set -e
root="$(cd "$(dirname "$0")/../../.." && pwd)"
command -v cygpath >/dev/null && root="$(cygpath -m "$root")"
MSYS_NO_PATHCONV=1 docker run --rm -v "$root:/repo:ro" -w /repo bt3-test-be bash -e -c '
powerpc64-linux-gnu-gcc -mabi=elfv1 -static -O2 -Wall -Wextra -frounding-math -ffp-contract=off port/tests/ps3interp/test.c port/ps3/gs_interp3d.c -o /tmp/test -lm
qemu-ppc64 -cpu power8 /tmp/test'
