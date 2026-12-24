#!/usr/bin/env bash
# The pictures' way to the screen (port/ps3/ps3video.c) with a chip and a display simulated in time (test.c), big-endian
# under qemu. The console's own times (9 to 11) are only of the chip that does not wait: with one that does, they come out at 40
# to 45 pictures a second, and the console showed 55 to 58. Needs the image bt3-test-be (port/tests/ps3vu1/run.sh).
set -e
root="$(cd "$(dirname "$0")/../../.." && pwd)"
command -v cygpath >/dev/null && root="$(cygpath -m "$root")"
export MSYS_NO_PATHCONV=1
docker run --rm -v "$root:/repo:ro" bt3-ps3 bash -e -c '
ppu-gcc -O2 -Wall -std=gnu11 -mhard-float -I/usr/local/ps3dev/ppu/include -I/repo/include -I/repo/port/include -I/repo/port/src -DPORT_PS3_FPU=1 -c /repo/port/tests/ps3video/test.c -o /tmp/test.o
cat /tmp/test.o' | docker run --rm -i bt3-test-be bash -e -c '
cat > /tmp/test.o; powerpc64-linux-gnu-objcopy -R .gnu.attributes /tmp/test.o
{ echo "void *__getreent(void) { static long none[128]; return none; }"
  for f in Port_OnDrawThread Port_WritePath Port_LogPath gcmInitBody gcmMapMainMemory rsxHeapInit rsxSetDefaultCommandBuffer rsxSetTransferScaleMode \
      rsxSetTransferScaleSurface sysMMapperAllocateMemory sysMMapperFreeMemory sysModuleLoad sysUtilCheckCallback sysUtilRegisterCallback \
      sysUtilUnregisterCallback; do echo "long $f(void) { return 0; }"; done; } > /tmp/absent.c
powerpc64-linux-gnu-gcc -mabi=elfv1 -static -Wl,-z,muldefs -Wl,--no-warn-mismatch /tmp/absent.c /tmp/test.o -o /tmp/test
failed=0; for stalls in 0 1; do echo "the chip waits for the blank in a flip'"'"'s command: $stalls"
    for i in 0 1 2 3 4 5 6 7 8 $([ $stalls = 0 ] && echo 9 10 11); do qemu-ppc64 -cpu power8 /tmp/test $i $stalls || failed=1; done; done; exit $failed'
