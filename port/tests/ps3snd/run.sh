#!/usr/bin/env bash
# The PS3's sound against the PC's (test_snd.c): the same orders, the disc's own banks and streams; the PS3 build's
# objects run big-endian under qemu. Needs the images bt3-ps3 (port/ps3/docker), bt3-ref (port/ps3/referencia) and
# bt3-test-be (port/tests/ps3vu1/run.sh). The WAV files are left in <work folder>.
#   run.sh <the disc's DATA folder> <work folder> [seconds]
set -e
root="$(cd "$(dirname "$0")/../../.." && pwd)"; data="$1"; work="$2"; secs="${3:-20}"
command -v cygpath >/dev/null && { root="$(cygpath -m "$root")"; data="$(cygpath -m "$data")"; work="$(cygpath -m "$work")"; }
export MSYS_NO_PATHCONV=1
run() { docker run --rm -v "$root:/repo:ro" -v "$data:/data:ro" -v "$work:/w" -w /repo "$1" bash -e -c "$2"; }
T=port/tests/ps3snd/test_snd.c
run bt3-ps3 '
source port/ps3/env.sh
for f in port/ps3/ps3mix.c port/src/gs/snd_se.c port/src/gs/snd_adx.c port/ps3/le/le_snd.c; do
    ppu-gcc -O2 -c -std=gnu11 -DPORT_PS3 -I$PS3DEV/ppu/include -Iinclude -Iport/include -Iport/src -Iport/ps3 -Iport/ps3/sdl $f -o /w/$(basename $f .c).o
    ppu-objcopy -R .gnu.attributes /w/$(basename $f .c).o # (says that long double, which is not used, is another)
done' &
run bt3-ref "
printf '#include <stdint.h>\nuint8_t *Port_FileLoad(const char *, long *);\n' > /tmp/decl.h # (used before it is declared: task 0.5)
F='-include /tmp/decl.h -O2 -w -no-pie -Iinclude -Iport/include -Iport/src -Iport/ps3'; S='port/src/gs/snd_se.c port/src/gs/snd_adx.c'
gcc \$F -DTEST_SDL $T \$S -o /tmp/sdl -lSDL3 -lm -ldl
gcc \$F -Iport/ps3/sdl $T port/ps3/ps3mix.c \$S -o /tmp/mix -lm
for s in se adx all; do LD_LIBRARY_PATH=/usr/local/lib /tmp/sdl /data \$s /w/sdl_\$s.f32 $secs; /tmp/mix /data \$s /w/mix_\$s.f32 $secs; done" &
wait %1; wait %2
run bt3-test-be "
powerpc64-linux-gnu-gcc -mabi=elfv1 -static -O2 -w -DPORT_PS3 -Iport/ps3 $T port/ps3/le/le.c /w/ps3mix.o /w/snd_se.o /w/snd_adx.o /w/le_snd.o \
    -Wl,--unresolved-symbols=ignore-all -o /tmp/ps3 -lm
for s in se adx all; do qemu-ppc64 -cpu power8 /tmp/ps3 /data \$s /w/ps3_\$s.f32 $secs; done
cd port/tests/ps3snd
for s in se adx all; do echo \"\$s: the PS3's objects against the same code on x86\"; python3 -B compare.py /w/mix_\$s.f32 /w/ps3_\$s.f32 '>' 90 /w/ps3_\$s.wav; done
echo 'se: against the PC (SDL)'; python3 -B compare.py /w/sdl_se.f32 /w/ps3_se.f32 '>' 80
echo 'adx: against the PC (SDL; another resampling filter)'; python3 -B compare.py /w/sdl_adx.f32 /w/ps3_adx.f32 '>' 35"
echo OK
