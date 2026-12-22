#!/bin/bash
# Builds the PS3 program in the bt3-ps3 container (see Dockerfile) into port/build/ps3 of this checkout.
#   docker run --rm -v <checkout>:/repo -v bt3-ps3-build:/src/port/build bt3-ps3 bash /repo/port/ps3/docker/build.sh [rpcs3|usb|usb-update|pkg]
# (the volume keeps the objects, to look into one after a build)
# Compiles in a copy inside the container: a Windows bind mount is slow, and the checkout stays clean.
set -euo pipefail
MODE="${1:-rpcs3}"
tar -C /repo --exclude=./.git --exclude=./.claude --exclude=./port/build -cf - . | tar -C /src -xf -
cd /src
# from its source, not the committed binary
g++ -O2 port/tools/lower271.cpp -o port/tools/lower271 $(llvm-config --cxxflags --ldflags --libs core irreader support)
mkdir -p /repo/port/build/ps3
trap 'cp -r port/build/ps3/. /repo/port/build/ps3/' EXIT
time bash port/ps3/build.sh
bash port/ps3/package.sh "$MODE"
