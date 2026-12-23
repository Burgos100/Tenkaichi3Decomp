#!/usr/bin/env bash
# Display lists of a real fight as files, for run.sh: the fight of port/tests/ps3fight with capture.c in it.
#   [SPLIT=1] capture.sh <the disc's folder> <work folder> [<list>,<list>... [setting=value...]]
# Leaves <work folder>/lists/NNNNN.list. They hold the disc's data: outside the repository, or in port/build.
set -e
here="$(cd "$(dirname "$0")" && pwd)"; root="$(cd "$here/../../.." && pwd)"; disc="$1"; work="$2"; at="${3:-100,600,1000}"; shift 2; [ $# -gt 0 ] && shift
mkdir -p "$work/lists"
# the same script, with one more object, two more wrapped functions and the settings of capture.c
sed -e "s|^root=.*|root=\"$root\"; disc=\"\$1\"; work=\"\$2\"; shift 2|" \
    -e 's|pthread_mutex_unlock)$|pthread_mutex_unlock Port_GsVif1Chain Port_TestScreen)|' \
    -e 's|-o /tmp/linux.o$|&\npowerpc64-linux-gnu-gcc -mabi=elfv1 -static -O2 -w -c /repo/port/tests/ps3spu/capture.c -o /tmp/capture.o|' \
    -e 's|/tmp/linux.o /tmp/o|/tmp/linux.o /tmp/capture.o /tmp/o|' \
    -e "s|exec qemu-ppc64|CAPTURE=/w/lists CAPTURE_AT=$at ${SPLIT:+SPLIT=1} &|" "$here/../ps3fight/run.sh" > "$work/run.sh"
bash "$work/run.sh" "$disc" "$work" "$@"
grep -a "^capture" "$work/log.txt"
