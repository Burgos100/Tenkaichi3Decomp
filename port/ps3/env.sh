#!/bin/bash
# BT3 PS3 environment: call with `bash port/ps3/env.sh` from the repo top, or source it.
export PS3DEV=/usr/local/ps3dev
export PSL1GHT=/usr/local/ps3dev
export PATH="$PS3DEV/bin:$PS3DEV/ppu/bin:$PATH"
# The game's float arithmetic: "soft" in integer routines, bit for bit the PC's; "exact" in the PPU's float unit with
# the same results; "fast" the same with the PPU's own subtraction, up to one unit off in the last place
# (docs/ps3/float.md). It changes how every object passes its floats: build everything again.
export BT3_FLOAT="${BT3_FLOAT:-exact}"
export OBJ=port/build/obj_ps3
export LOG=port/build/ps3
