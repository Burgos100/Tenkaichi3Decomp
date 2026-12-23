#!/usr/bin/env python3
"""Sums up what run.sh leaves with PROFILE=1: the share of a fight's time by function and by file, measured in qemu's
work, which goes with the instructions carried out and says nothing of the console's waits.
  profile.py <work folder> [lines]        (run.sh runs it)"""
import bisect
import collections
import pathlib
import re
import subprocess
import sys

FLOAT = re.compile(r"__\w+[sd][fi]\d?$|(RefVu0|Sf)_\w+Bits|fpu_add|(add|mul)_core|round_pack|f_(add|sub|mul|div)$|divide$|cmp$")  # the arithmetic, not who asks for it


def main():
    work = pathlib.Path(sys.argv[1])
    lines = int(sys.argv[2]) if len(sys.argv) > 2 else 20
    names = subprocess.run(["powerpc64-linux-gnu-nm", "--synthetic", "-n", work / "fight.elf"], capture_output=True, text=True).stdout
    code = sorted((int(a, 16), n[1:]) for a, _, n in (l.split() for l in names.splitlines() if len(l.split()) == 3) if n[0] == ".")
    files = sorted((int(a, 16), f) for a, f in re.findall(r"^ \.text\S*\s+0x(\w+)\s+0x(?!0\s)\w+ (?:\S*/)?(\S+)$", (work / "fight.map").read_text(), re.M))

    def at(table, address):
        i = bisect.bisect_right(table, (address, "~")) - 1
        return table[i][1] if i >= 0 else "?"

    own, by_file, asked = collections.Counter(), collections.Counter(), collections.Counter()
    total = 0
    for line in open(work / "profile.txt"):
        pc, lr = (int(x, 16) for x in line.split())
        name = at(code, pc)
        total += 1
        own[name] += 1
        by_file[at(files, pc)] += 1
        asked[at(code, lr) if FLOAT.match(name) else name] += 1
    for title, table in (("function", own), ("file", by_file), ("function, with the float routines it calls", asked)):
        print(f"\n{'%':>6}  {title}")
        for name, n in table.most_common(lines):
            print(f"{100 * n / total:6.1f}  {name}")
    print(f"\n{total} samples; float routines {100 * sum(n for name, n in own.items() if FLOAT.match(name)) / total:.1f} %")


main()
