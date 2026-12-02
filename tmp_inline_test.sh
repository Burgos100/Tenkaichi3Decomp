#!/bin/bash
cd /home/renzo/BT3Test/Tenkaichi3PS3 || exit 1
clang --version | head -2
echo -n 'default STDC: '
clang -dM -E -x c /dev/null | grep __STDC_VERSION__
run() {
  label="$1"; shift
  clang --target=powerpc64-unknown-linux-gnu "$@" -S -emit-llvm -fms-extensions -w -x cpp-output -o /tmp/v.ll port/build/obj_ps3/sys_movie.i 2>/dev/null
  n=$(grep -c 'define.*@vprintf' /tmp/v.ll)
  echo "$label -> $n"
}
run default
run gnu17 -std=gnu17
run gnu99 -std=gnu99
run gnu89 -std=gnu89
run gnu89-no-inline -std=gnu89 -fno-gnu89-inline
run gnu17-no-inline -std=gnu17 -fno-gnu89-inline
