#!/bin/bash
# Packages the linked program, into port/build/ps3:
#   rpcs3       EBOOT.BIN, a plain (disc game's) SELF
#   usb         usb/GAMES/BT3, a disc game's folder for webMAN MOD, to copy to a USB drive. The disc's data is not in
#               it: it goes to PS3_GAME/USRDIR/bt3-usa (docs/ps3/consola.md)
#   usb-update  usb-update/GAMES/BT3, only what a new build changes, to copy over the folder above
#   pkg         BT3P00001.pkg, to install (its EBOOT.BIN is NPDRM: the XMB rejects a plain SELF there with 80029530)
# Usage: package.sh rpcs3|usb|usb-update|pkg
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"
source port/ps3/env.sh
MODE="${1:?usage: package.sh rpcs3|usb|usb-update|pkg}"
OUT=port/build/ps3
ELF=$OUT/bt3.elf
TITLE="Dragon Ball Z: Budokai Tenkaichi 3"
ID=BT3P00001
DISC_ID=BTKD00001 # not the installed one's: both can be on the same console
CONTENT_ID=UP0001-${ID}_00-0000000000000000
FOLDER=$OUT/$MODE/GAMES/BT3

make_self "$ELF" $OUT/EBOOT.BIN
[ "$MODE" = rpcs3 ] || python3 port/tools/ps3check.py "$ELF" $OUT/EBOOT.BIN.dat
rm -rf "${OUT:?}/$MODE"

param_sfo() { # category, title id, file
    sed "s/^\t\tHG\$/\t\t$1/" "$PS3DEV/bin/sfo.xml" > $OUT/sfo.xml
    sfo --title "$TITLE" --appid "$2" -f $OUT/sfo.xml "$3"
}
usrdir() { # what goes beside EBOOT.BIN (the icon is for the save data)
    cp $OUT/EBOOT.BIN.dat port/ps3/ICON0.PNG "$1"
    echo test_console_log=1 > "$1/bt3_settings.txt"
}

case "$MODE" in
rpcs3) ;;
usb)
    mkdir -p "$FOLDER/PS3_GAME/USRDIR"
    # as on the discs: two entries (name, offset, size), then their values
    python3 - "$FOLDER/PS3_DISC.SFB" ${DISC_ID:0:4}-${DISC_ID:4} <<'P'
import struct, sys
entry = lambda name, offset, size: struct.pack(">16sII8x", name, offset, size)
head = b".SFB" + struct.pack(">I24x", 0x10000) + entry(b"HYBRID_FLAG", 0x200, 0x20) + entry(b"TITLE_ID", 0x220, 0x10)
open(sys.argv[1], "wb").write((head.ljust(0x200, b"\0") + b"gu".ljust(0x20, b"\0") + sys.argv[2].encode()).ljust(0x600, b"\0"))
P
    param_sfo DG $DISC_ID "$FOLDER/PS3_GAME/PARAM.SFO"
    cp port/ps3/ICON0.PNG "$FOLDER/PS3_GAME/"
    usrdir "$FOLDER/PS3_GAME/USRDIR"
    cp $OUT/EBOOT.BIN "$FOLDER/PS3_GAME/USRDIR/"
    ;;
usb-update)
    mkdir -p "$FOLDER/PS3_GAME/USRDIR"
    cp $OUT/EBOOT.BIN $OUT/EBOOT.BIN.dat "$FOLDER/PS3_GAME/USRDIR/"
    ;;
pkg)
    mkdir -p $OUT/pkg/USRDIR
    make_self_npdrm "$ELF" $OUT/pkg/USRDIR/EBOOT.BIN $CONTENT_ID
    param_sfo HG $ID $OUT/pkg/PARAM.SFO
    cp port/ps3/ICON0.PNG $OUT/pkg/
    usrdir $OUT/pkg/USRDIR
    pkg --contentid $CONTENT_ID $OUT/pkg/ $OUT/$ID.pkg
    pkg -l $OUT/$ID.pkg # (it cannot read a finalized one)
    package_finalize $OUT/$ID.pkg
    ;;
*)
    echo "unknown mode: $MODE" >&2
    exit 1
    ;;
esac
sha256sum $OUT/EBOOT.BIN
