#!/bin/bash
set -euo pipefail
ROOT="$(cd "$(dirname "$BASH_SOURCE")/../.." && pwd)"
cd "$ROOT"
source port/ps3/env.sh
mkdir -p port/build/ps3
FLAGS="-O2 -c -I$PS3DEV/ppu/include -Iinclude -Iport/include -Iport/src -std=gnu11"
[ "$BT3_FLOAT" = soft ] && FLOATS=-msoft-float || FLOATS=-DPORT_PS3_FPU=1
echo "== ps3time"
ppu-gcc $FLAGS $FLOATS port/ps3/ps3time.c -o port/build/ps3/ps3time.o
echo "== ps3pad"
ppu-gcc $FLAGS $FLOATS port/ps3/ps3pad.c -o port/build/ps3/ps3pad.o
echo "== main_ps3"
ppu-gcc $FLAGS $FLOATS port/ps3/main_ps3.c -o port/build/ps3/main_ps3.o
echo "== plat_stub"
ppu-gcc $FLAGS $FLOATS -DPORT_PS3 -DCLOCK_MONOTONIC=1 port/src/plat_stub.c -o port/build/ps3/plat_stub.o
echo "== plat_libm (hardware float)"
ppu-gcc $FLAGS ${FLOATS#-msoft-float} -fno-builtin port/src/plat_libm.c -o port/build/ps3/plat_libm.o
echo "== ps3softint"
ppu-gcc $FLAGS $FLOATS port/ps3/ps3softint.c -o port/build/ps3/ps3softint.o
echo "== ps3video"
ppu-gcc $FLAGS $FLOATS -mstrict-align port/ps3/ps3video.c -o port/build/ps3/ps3video.o
echo "== ps3sync"
ppu-gcc $FLAGS $FLOATS port/ps3/ps3sync.c -o port/build/ps3/ps3sync.o
echo "== ps3audio"
# (hardware float throughout; -Iport/ps3/sdl: the few SDL functions the PC's two sound files use)
SND="$FLAGS -DPORT_PS3 -Iport/ps3 -Iport/ps3/sdl"
ppu-gcc $SND port/ps3/ps3audio.c -o port/build/ps3/ps3audio.o
ppu-gcc $SND port/ps3/ps3mix.c -o port/build/ps3/ps3mix.o
ppu-gcc $SND port/src/gs/snd_se.c -o port/build/ps3/snd_se.o
ppu-gcc $SND port/src/gs/snd_adx.c -o port/build/ps3/snd_adx.o
echo "== ps3paths, ps3diag"
ppu-gcc $FLAGS $FLOATS port/ps3/ps3paths.c -o port/build/ps3/ps3paths.o
ppu-gcc $FLAGS $FLOATS port/ps3/ps3diag.c -o port/build/ps3/ps3diag.o
echo "== ps3draw"
ppu-gcc $FLAGS $FLOATS port/ps3/ps3draw.c -o port/build/ps3/ps3draw.o
echo "== ps3bench, and its SPU program"
ppu-gcc $FLAGS $FLOATS port/ps3/ps3bench.c -o port/build/ps3/ps3bench.o
"$PS3DEV/spu/bin/spu-gcc" -O2 -I"$PS3DEV/spu/include" port/ps3/spu/bench.c -o port/build/ps3/bench.elf -L"$PS3DEV/spu/lib" -lsputhread
bin2s -a 128 port/build/ps3/bench.elf | ppu-as - -o port/build/ps3/bench_spu.o
echo "== ps3memcpy"
ppu-gcc $FLAGS $FLOATS -fno-builtin -fno-tree-loop-distribute-patterns port/ps3/ps3memcpy.c -o port/build/ps3/ps3memcpy.o
echo "== ps3compat"
ppu-gcc $FLAGS $FLOATS port/ps3/ps3compat.c -o port/build/ps3/ps3compat.o
echo "== ps3absent"
ppu-gcc $FLAGS $FLOATS port/ps3/ps3absent.c -o port/build/ps3/ps3absent.o
echo "== gs_rsx2d, gs_rsx3d, gs_interp3d (hard float: librsx uses the hard-float ABI)"
# -mstrict-align: a store of 8 bytes to an address that is a multiple of 4 stops the console's thread for good in video
# memory, and the compiler copies a struct with them otherwise. RPCS3 lets it through.
ppu-gcc $FLAGS -mhard-float -mstrict-align port/ps3/gs_rsx2d.c -o port/build/ps3/gs_rsx2d.o
ppu-gcc $FLAGS -mhard-float -mstrict-align port/ps3/gs_rsx3d.c -o port/build/ps3/gs_rsx3d.o
ppu-gcc $FLAGS -mhard-float port/ps3/gs_interp3d.c -o port/build/ps3/gs_interp3d.o
ppu-gcc $FLAGS -mhard-float -mstrict-align port/ps3/ps3panel.c -o port/build/ps3/ps3panel.o
echo "== ps3memory"
ppu-gcc $FLAGS $FLOATS -DPORT_PS3 -I. port/ps3/ps3memory.c -o port/build/ps3/ps3memory.o
echo "== le (disc files to native order)"
for f in le le_snd le_chara le_stage le_battle; do
    ppu-gcc $FLAGS $FLOATS port/ps3/le/$f.c -o port/build/ps3/$f.o
done
ls -la port/build/ps3/*.o | grep -E 'ps3time|ps3pad|main_ps3|plat_stub|plat_libm|ps3softint|ps3audio'
