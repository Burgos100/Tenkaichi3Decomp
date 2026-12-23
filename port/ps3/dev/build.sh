#!/bin/bash
# Builds this checkout in Docker, for Git Bash on Windows (or Linux). Every checkout (git worktree) has its own
# volume of objects, and only two builds run at a time: each takes 8 processes.
#   port/ps3/dev/build.sh [rpcs3|usb|usb-update|pkg]      the log is port/build/ps3-build.log
#   BT3_FLOAT=soft|exact|fast port/ps3/dev/build.sh       the game's float arithmetic (port/ps3/env.sh)
set -u
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
command -v cygpath > /dev/null && ROOT="$(cygpath -m "$ROOT")"
LOCKS="${TMPDIR:-/tmp}/bt3-ps3-build"
mkdir -p "$ROOT/port/build"
until { mkdir "$LOCKS.1" 2>/dev/null && LOCK="$LOCKS.1"; } || { mkdir "$LOCKS.2" 2>/dev/null && LOCK="$LOCKS.2"; }; do
    # a build killed half way leaves its lock behind
    find "$LOCKS.1" "$LOCKS.2" -maxdepth 0 -mmin +15 -exec rmdir {} \; 2>/dev/null
    sleep 3
done
trap 'rmdir "$LOCK"' EXIT
VOLUME="bt3-ps3-build-$(printf %s "$ROOT" | md5sum | cut -c1-8)"
MSYS_NO_PATHCONV=1 docker run --rm -e BT3_FLOAT -v "$ROOT:/repo" -v "$VOLUME:/src/port/build" bt3-ps3 \
    bash /repo/port/ps3/docker/build.sh "${1:-rpcs3}" > "$ROOT/port/build/ps3-build.log" 2>&1
rc=$?
grep -aE "^FAILED|^compiled|placeholders|undefined reference|error:" "$ROOT/port/build/ps3-build.log" | head -40
echo "build rc=$rc"
[ $rc = 0 ] || tail -15 "$ROOT/port/build/ps3-build.log"
exit $rc
