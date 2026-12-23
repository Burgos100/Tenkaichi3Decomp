#!/usr/bin/env bash
# Draws captured lists (capture.sh) again with this checkout's build, see lists.c.
#   draw.sh <the disc's folder> <capture's work folder> [NNNNN.list...]     TRACE=1: what they take, by function (ppe.c)
set -e
here="$(cd "$(dirname "$0")" && pwd)"; root="$(cd "$here/../../.." && pwd)"; disc="$1"; work="$2"; shift 2
[ $# -gt 0 ] || set -- $(cd "$work/lists" && ls *0.list)
command -v cygpath >/dev/null && { root="$(cygpath -m "$root")"; disc="$(cygpath -m "$disc")"; work="$(cygpath -m "$work")"; }
export MSYS_NO_PATHCONV=1
volume="bt3-ps3-build-$(printf %s "$root" | md5sum | cut -c1-8)"
run() { docker run --rm -v "$root:/repo:ro" -v "$disc:/disc:ro" -v "$work:/w" -v "$volume:/src/port/build:ro" "$@"; }
mkdir -p "$work/draw"
printf '%s\n' fps_unlock=1 rsx3d=1 frame_skip=0 draw_thread=0 > "$work/draw/bt3_settings.txt"
run bt3-ps3 bash -c 'cd /w/draw && cp /usr/local/ps3dev/ppu/lib/librsx.a . &&
    ppu-ar x /usr/local/ps3dev/ppu/powerpc64-ps3-elf/lib/libc.a lib_a-mem{set,cmp,move}.o' # the console's own, to be counted
run bt3-test-be bash -e -c '
mkdir /tmp/o && cd /src/port/build
for o in obj_ps3/*.o obj_ps3_data/*.o ps3/{gs_rsx3d,gs_interp3d,gs_rsx2d,plat_stub,ps3absent,ps3compat,ps3memory,snd_adx,snd_se,ps3mix,le,le_snd,le_chara,le_stage,le_battle,plat_libm,ps3softint}.o; do
    powerpc64-linux-gnu-objcopy -R .gnu.attributes $o /tmp/o/$(basename $o)
done
wrap=$(printf -- "-Wl,--wrap=%s " main Progress_Main Port_StateTraceBlank GsDraw_FrameSkipTick stat opendir open clock_gettime nanosleep pthread_mutex_lock pthread_mutex_unlock)
powerpc64-linux-gnu-gcc -mabi=elfv1 -static -O2 -w -c /repo/port/tests/ps3fight/linux.c -o /tmp/linux.o
powerpc64-linux-gnu-gcc -mabi=elfv1 -static -O2 -w -c /repo/port/tests/ps3spu/lists.c -o /tmp/lists.o
powerpc64-linux-gnu-gcc -mabi=elfv1 -static $wrap -Wl,--unresolved-symbols=ignore-all -Wl,-z,muldefs -Wl,--no-warn-mismatch \
    -Wl,--defsym=D_3BE71C=0x3BE71C -Wl,-Map=/w/draw/fight.map /tmp/lists.o /tmp/o/gs_rsx3d.o /src/port/build/ps3/ps3memcpy.o /tmp/linux.o /tmp/o/*.o /w/draw/lib_a-mem*.o /w/draw/librsx.a -o /w/draw/fight.elf -lm'
run bt3-ps3 bash -e -c '
cp -r /repo/port /tmp/port; cp -r /src/port/build /tmp/port/ 2>/dev/null || true
cd /tmp && PYTHONPATH=/tmp/port/tools python3 -c "
import pathlib, ps3dat
ps3dat.HAL, ps3dat.EXE, ps3dat.MAP = pathlib.Path(\"/w/draw\"), pathlib.Path(\"/w/draw/fight.elf\"), pathlib.Path(\"/w/draw/fight.map\")
raise SystemExit(ps3dat.main())"' > "$work/draw/dat.txt" || { tail "$work/draw/dat.txt"; exit 1; }
for l in "$@"; do
    if [ -n "$TRACE" ]; then
        run -e PPE_COST bt3-test-be bash -e -c "
            gcc -O2 -shared -fPIC -o /tmp/ppe.so /repo/port/tests/ps3spu/ppe.c -ldl
            tool='python3 -B /repo/port/tests/ps3spu/instructions.py'
            \$tool /w/draw/fight.elf /tmp/table
            LD_PRELOAD=/tmp/ppe.so PPE_TABLE=/tmp/table PPE_OUT=/w/lists/$l.cost qemu-ppc64 -cpu power8 -one-insn-per-tb -d nochain,cpu \
                -dfilter \$(\$tool --filter /w/draw/fight.elf /w/draw/fight.map) -D /tmp/log /w/draw/fight.elf /w/draw /disc /w/lists/$l > /w/draw/log.txt 2>&1"
        head -30 "$work/lists/$l.cost"
    else
        run bt3-test-be qemu-ppc64 -cpu power8 /w/draw/fight.elf /w/draw /disc "/w/lists/$l" > "$work/draw/log.txt" 2>&1 || echo "exit code $?"
    fi
    grep -a "^lists\|^signal\|rsx3d: frame" "$work/draw/log.txt" || tail -5 "$work/draw/log.txt"
done
