#!/usr/bin/env bash
# The hardware floats of the PS3 build against the PC's software ones, under qemu (test.c).   run.sh exact|fast [millions]
# Needs the images bt3-ps3 (port/ps3/docker/Dockerfile) and bt3-test-be (port/tests/ps3vu1/run.sh).
set -e
root="$(cd "$(dirname "$0")/../../.." && pwd)"
command -v cygpath >/dev/null && root="$(cygpath -m "$root")"
export MSYS_NO_PATHCONV=1
docker run --rm -e BT3_FLOAT="$1" -v "$root:/repo:ro" bt3-ps3 bash -e -c '
mkdir /tmp/t && cd /tmp/t && tar -C /repo --exclude=port/build -cf - port src include | tar -xf -
source port/ps3/env.sh; mkdir -p port/build/obj_ps3
python3 -c "
import sys; sys.path.insert(0, \"port/tools\")
import ps3
o, error = ps3.compile_one(ps3.ROOT / \"port/tests/ps3float/game.c\", route=\"port\")
sys.exit(error)" >&2
cat port/build/obj_ps3/p_port_tests_ps3float_game.o' |
docker run --rm -i -v "$root:/repo:ro" -w /repo bt3-test-be bash -e -c '
cat > /tmp/game.o
gcc="powerpc64-linux-gnu-gcc -mabi=elfv1 -static -O2 -w -std=gnu99 -frounding-math -ffp-contract=off -fno-builtin -Iinclude -Iport/include -Iport/src"
$gcc -c -DREF_VU0_EXTERN_ARITH src/port/vu0_a.c -o /tmp/vu0_a.o
$gcc -c port/src/softfloat_ps2.c -o /tmp/soft.o
$gcc -c -DPORT_PS3_FPU port/src/plat_libm.c -o /tmp/libm.o
$gcc -c -D__ieee754_sqrtf=newlib_sqrtf -Iport/third_party/newlib_libm -include newlib_shim.h port/third_party/newlib_libm/ef_sqrt.c -o /tmp/ef_sqrt.o
$gcc port/tests/ps3float/test.c /tmp/*.o -Wl,--unresolved-symbols=ignore-all -Wl,--no-warn-mismatch -Wl,-z,muldefs -lm -o /tmp/test
qemu-ppc64 -cpu power8 /tmp/test "$@"' sh "$@"
