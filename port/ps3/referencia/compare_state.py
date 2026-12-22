#!/usr/bin/env python3
"""Compares the fight traces (port/src/state_trace.c) of two runs and names what differs first.

  compare_state.py <pc log> <ps3 log>    e.g. port/build/referencia/a/log.txt port/build/run/bt3log.txt
  compare_state.py --selftest
"""
import sys


def read(lines):
    """[(seq, tick)] in order of appearance, and the distinct records of each."""
    keys, recs = [], {}
    for line in lines:
        p = line.split()
        if not p or p[0] != "state" or not line.endswith("\n"):  # a cut last line is not a record
            continue
        f = dict(x.split("=", 1) for x in p[1:])
        k = (int(f.pop("seq")), int(f.pop("tick")))
        if k not in recs:
            keys.append(k)
            recs[k] = []
        recs[k].append(f)
    return keys, recs


def first_difference(a, b):
    """(key, record number, {name: (a, b)}) or None; also the number of (seq, tick) keys that matched."""
    (ka, ra), (_, rb) = a, b
    for n, k in enumerate(ka):
        if k not in rb:
            return (k, 0, {"missing": ("present", "absent")}), n
        for i, (x, y) in enumerate(zip(ra[k], rb[k])):
            d = {name: (x[name], y.get(name)) for name in x if x[name] != y.get(name)}
            if d:
                return (k, i, d), n
        if len(ra[k]) != len(rb[k]) and k != ka[-1]:
            return (k, min(len(ra[k]), len(rb[k])), {"records": (len(ra[k]), len(rb[k]))}), n
    return None, len(ka)


def selftest():
    a = read(["state seq=2 tick=0 x=1\n", "noise\n", "state seq=3 tick=1 x=2 y=3\n"])
    b = read(["state seq=2 tick=0 x=1\n", "state seq=3 tick=1 x=2 y=4\n"])
    assert first_difference(a, a) == (None, 2)
    assert first_difference(a, b) == (((3, 1), 0, {"y": ("3", "4")}), 1)
    print("ok")


def main():
    if sys.argv[1:] == ["--selftest"]:
        return selftest()
    a, b = (read(open(p, errors="replace")) for p in sys.argv[1:3])
    if not a[0] or not b[0]:
        sys.exit(f"no state lines: {len(a[0])} ticks in the first, {len(b[0])} in the second")
    diff, same = first_difference(a, b)
    common = [k for k in a[0] if k in b[1]]
    print(f"first log: {len(a[0])} ticks, second: {len(b[0])}; {same} identical from the start")
    for tick in (1, 60, 300):
        k = (3, tick)
        if k in a[1] and k in b[1]:
            x, y = a[1][k][0], b[1][k][0]
            d = [n for n in x if x[n] != y.get(n)]
            print(f"tick {tick}: " + ("equal" if not d else "differ: " + " ".join(d)))
        else:
            print(f"tick {tick}: not in both")
    if diff is None:
        print(f"no difference in {len(common)} common ticks")
        return
    (seq, tick), i, names = diff
    print(f"first difference: seq {seq}, tick {tick}, record {i}")
    for n, (x, y) in names.items():
        print(f"  {n}: {x} | {y}")
    sys.exit(1)


if __name__ == "__main__":
    main()
