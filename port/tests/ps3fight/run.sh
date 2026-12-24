#!/usr/bin/env bash
# A fight of the PS3 build on Linux: its own objects (port/ps3/dev/build.sh made them), big-endian under qemu, with
# linux.c in place of the console: no picture or sound. qemu's float unit truncates as the console's does; RPCS3's
# always rounds to nearest. Needs the image bt3-test-be (port/tests/ps3vu1/run.sh).
#   run.sh <the disc's folder> <work folder> [setting=value...]     default: test_demo=1, the attract demo
# Leaves log.txt in <work folder>, for port/ps3/referencia/compare_state.py, and fight.map; PROFILE=1: also
# profile_sum.txt, where the time goes.
set -e
root="$(cd "$(dirname "$0")/../../.." && pwd)"; disc="$1"; work="$2"; shift 2
mkdir -p "$work"
command -v cygpath >/dev/null && { root="$(cygpath -m "$root")"; disc="$(cygpath -m "$disc")"; work="$(cygpath -m "$work")"; }
export MSYS_NO_PATHCONV=1
volume="bt3-ps3-build-$(printf %s "$root" | md5sum | cut -c1-8)"
run() { docker run --rm -v "$root:/repo:ro" -v "$disc:/disc:ro" -v "$work:/w" -v "$volume:/src/port/build:ro" "$@"; }
printf '%s\n' test_demo=1 test_draw_every=1000000 fps_unlock=1 "$@" > "$work/bt3_settings.txt"
run bt3-ps3 cp /usr/local/ps3dev/ppu/lib/librsx.a /w/
run bt3-test-be bash -e -c '
mkdir /tmp/o && cd /src/port/build
for o in obj_ps3/*.o obj_ps3_data/*.o ps3/{gs_rsx3d,ps3panel,gs_interp3d,gs_rsx2d,plat_stub,ps3absent,ps3compat,ps3memory,snd_adx,snd_se,ps3mix,le,le_snd,le_chara,le_stage,le_battle,plat_libm,ps3softint,ps3memcpy}.o; do
    powerpc64-linux-gnu-objcopy -R .gnu.attributes $o /tmp/o/$(basename $o)
done
wrap=$(printf -- "-Wl,--wrap=%s " main Progress_Main Port_StateTraceBlank GsDraw_FrameSkipTick stat opendir open clock_gettime nanosleep pthread_mutex_lock pthread_mutex_unlock scePad2Read sceGsSwapDBuff)
powerpc64-linux-gnu-gcc -mabi=elfv1 -static -O2 -w -c /repo/port/tests/ps3fight/linux.c -o /tmp/linux.o
powerpc64-linux-gnu-gcc -mabi=elfv1 -static $wrap -Wl,--unresolved-symbols=ignore-all -Wl,-z,muldefs -Wl,--no-warn-mismatch \
    -Wl,--defsym=D_3BE71C=0x3BE71C -Wl,-Map=/w/fight.map /tmp/linux.o /tmp/o/*.o /w/librsx.a -o /w/fight.elf -lm'
run bt3-ps3 bash -e -c '
cp -r /repo/port /tmp/port; cp -r /src/port/build /tmp/port/ 2>/dev/null || true
cd /tmp && PYTHONPATH=/tmp/port/tools python3 -c "
import pathlib, ps3dat
ps3dat.HAL, ps3dat.EXE, ps3dat.MAP = pathlib.Path(\"/w\"), pathlib.Path(\"/w/fight.elf\"), pathlib.Path(\"/w/fight.map\")
raise SystemExit(ps3dat.main())"' > "$work/dat.txt" || { tail "$work/dat.txt"; exit 1; }
run bt3-test-be bash -c "${PROFILE:+PROFILE=/w/profile.txt} exec qemu-ppc64 -cpu power8 /w/fight.elf /w /disc > /w/log.txt 2>&1" || echo "exit code $?"
[ -z "$PROFILE" ] || run bt3-test-be python3 -B /repo/port/tests/ps3fight/profile.py /w > "$work/profile_sum.txt"
grep -v '^state' "$work/log.txt" | tail -4
