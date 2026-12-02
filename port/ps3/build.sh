#!/bin/bash
set -euo pipefail
ROOT="$(cd "$(dirname "$BASH_SOURCE[0]")/../.." && pwd)"
cd "$ROOT"
source port/ps3/env.sh
mkdir -p port/build/ps3 port/build/obj_ps3
bash port/ps3/halbuild.sh
python3 port/tools/ps3all.py
python3 port/tools/ps3data.py
python3 port/tools/ps3port.py
python3 port/tools/ps3link.py
# Fill the .lib.stub import headers (function/variable counts). Without this the loader patches no
# imports and the first firmware stub call jumps into the stub itself.
"$PS3DEV/bin/sprxlinker" port/build/ps3/bt3.elf
python3 port/tools/ps3dat.py
