#!/usr/bin/env python3
"""Counts what the console's PPU would carry out to draw a list: every instruction between lists.c's trace_on() and
trace_off(), by function, out of qemu's log (draw.sh with TRACE=1), and the events the Cell is slow at:
  store->load   a load of bytes stored less than 50 instructions before (by register and offset, so a lower bound)
  mispredicted  conditional branches a table of 4096 two-bit counters with 6 bits of history gets wrong; bctr's jumps
  microcoded    shifts and rotates by a register, lwa/lha with update, lmw..., which the PPU takes from a slow table
  mul/div       64-bit products and all divisions
  cycles        what they take in order, two at a time if of different units, each when what it reads is there (GCC's
                cell.md has the latencies), with every load found in the first cache and every jump foreseen: to compare
                compilers. A store->load is some 40 more, a mispredicted jump 23, a load from memory 400
It knows nothing of the caches: that part is the bytes a list moves.
  instructions.py <program> <log> [lines]
  instructions.py --filter <program> <map>      qemu's -dfilter for the renderer's code: without it the log is endless"""
import collections
import re
import subprocess
import sys

MICRO = {"slw", "srw", "sld", "srd", "sraw", "srad", "rlwnm", "rotlw", "rldcl", "rldcr", "rotld", "lmw", "stmw", "lswi", "stswi", "lhau", "lwaux", "lhaux", "mtcrf"}
MULDIV = {"mulld", "mulhd", "mulhdu", "divd", "divdu", "divw", "divwu", "fdiv", "fdivs", "fsqrt", "fsqrts"}
LONG = {"mullw": 9, "mulli": 6, "mulhw": 9, "mulhwu": 9, "mulld": 15, "mulhd": 15, "mulhdu": 15, "divw": 32, "divwu": 32, "divd": 64, "divdu": 64,
        "fdiv": 74, "fdivs": 74, "fsqrt": 84, "fsqrts": 84, "mfcr": 34}


def unit(op, kind, args):
    """The unit that carries it out, the cycles until its result can be used, and those it blocks the unit for."""
    if kind:
        return 0, 2, 11 if op in MICRO or op.startswith(("lha", "lwa")) else 1
    if op[0] == "b":
        return 1, 1, 1
    if op in MICRO or op.rstrip(".") in MICRO:
        return 2, 11, 11
    if op in LONG:
        return 3 if op[0] == "f" else 2, LONG[op], LONG[op]
    if op[0] == "f":
        return 3, 10, 1
    if op[0] == "v":
        return 3, 12 if "fp" in op else 9 if op.startswith(("vm", "vsum")) and not op.startswith(("vmr", "vmax", "vmin")) else 4, 1
    return 2, 2, 1


REG = re.compile(r"\b(?:r\d+|f\d+|v\d+|cr\d)\b")
MEM = re.compile(r"(-?\d+)\((r\d+)\)")


DRAWS = re.compile(r"gs_core|gs_vu1|gs_rsx3d|gs_rsx2d|librsx|lib_a-mem|ps3copy|lists\.o|mem(cpy|set|cmp|move)|softint")
ONCE = re.compile(r"Gs_VramRead|vram_rw|Gs_Expand|selftest|tables_init|le_\w+")  # the textures' making, in the first drawing


def ranges(program, link_map):
    names = subprocess.run(["powerpc64-linux-gnu-nm", "--synthetic", "-n", program], capture_output=True, text=True).stdout
    code = sorted((int(a, 16), n[1:]) for a, _, n in (l.split() for l in names.splitlines() if len(l.split()) == 3) if n[0] == ".")
    files = sorted((int(a, 16), int(s, 16), f) for a, s, f in
                   re.findall(r"^ \.text\S*\s+0x(\w+)\s+0x(?!0\s)(\w+) (?:\S*/)?(\S+)$", open(link_map).read(), re.M))
    out = []
    for a, s, f in files:
        inside = [c for c in code if a <= c[0] < a + s] + [(a + s, "")]
        for (at, name), (end, _) in zip(inside, inside[1:]):
            if DRAWS.search(f) and not ONCE.search(name):
                if out and out[-1][1] == at:
                    out[-1][1] = end
                else:
                    out.append([at, end])
    return ",".join(f"{a:#x}..{b - 1:#x}" for a, b in out)


def main():
    if sys.argv[1] == "--filter":
        return print(ranges(sys.argv[2], sys.argv[3]))
    program, log = sys.argv[1], sys.argv[2]
    lines = int(sys.argv[3]) if len(sys.argv) > 3 else 45
    code, name = {}, "?"
    for l in subprocess.Popen(["powerpc64-linux-gnu-objdump", "-d", "--no-show-raw-insn", program], stdout=subprocess.PIPE, text=True).stdout:
        if l.endswith(">:\n"):
            name = l[l.index("<") + 1:-3].lstrip(".")
        elif ":\t" in l:
            at, text = l.split(":\t", 1)
            op, _, args = text.strip().partition(" ")
            op = op.rstrip("+-")
            args = args.split("<")[0].split("#")[0].strip()
            m = MEM.search(args)
            kind = "store" if op.startswith("st") else "load" if op[0] == "l" and op not in ("li", "lis", "lwsync") else ""
            size = 16 if "v" in op[:3] else 8 if op[-1] == "d" or op.endswith("du") else 1 if "b" in op[1:3] else 2 if "h" in op[1:3] else 4
            jump = op[0] == "b" and op not in ("b", "bl", "blr", "bctrl") and op != "bctr"
            dest = args.split(",")[0] if kind != "store" and op[0] not in "bc" else ""
            regs = REG.findall(args)
            if (op.startswith("cmp") and "cr" not in args) or (jump and "cr" not in args):
                regs.insert(0, "cr0")
            wrote = [] if kind == "store" or op[0] == "b" or not regs else [regs[0]]
            reads = regs if not wrote else regs[1:]
            if kind and op.rstrip("x").endswith("u"):
                wrote = wrote + [m.group(2) if m else regs[1]]
            code[int(at, 16)] = (name, op, kind, (m.group(2), int(m.group(1)), size) if m and kind else None, jump, dest, reads, wrote, unit(op, kind, args))
    on = {a for a, c in code.items() if c[0] == "trace_on"}
    off = {a for a, c in code.items() if c[0] == "trace_off"}
    total, events, fn, ops = 0, collections.defaultdict(collections.Counter), collections.Counter(), collections.Counter()
    table, history, before = [2] * 4096, 0, None
    stored = {}
    counting = False
    clock, used, free, ready = 0, 0, [0] * 4, {} # of the pipeline: the cycle, its units taken, when each is free, and each register
    find = re.compile(rb"\[\w+/(\w+)/")
    # (sed throws away what comes before, hundreds of millions of lines, many times faster than this would)
    part = "/%s/,/%s/p" % tuple("|".join(f"/{a:016x}/".replace("/", r"\/") for a in s) for s in (on, off))
    for l in subprocess.Popen(["sed", "-n", "-E", part, log], stdout=subprocess.PIPE).stdout:
        m = find.search(l)
        if m is None:
            continue
        pc = int(m.group(1), 16)
        if not counting:
            counting = pc in on
            continue
        if pc in off:
            counting = False
            continue
        c = code.get(pc)
        if before is not None: # the jump before this instruction: taken?
            taken, slot = pc != before + 4, ((before >> 2) ^ (history << 6)) & 4095
            if (table[slot] >= 2) != taken:
                events["mispredicted"][code[before][0]] += 1
            table[slot] = min(3, table[slot] + 1) if taken else max(0, table[slot] - 1)
            history = (history << 1 | taken) & 63
            before = None
        if c is None:
            continue
        name, op, kind, mem, jump, dest, reads, wrote, (which, late, busy) = c
        at = max(clock, free[which])
        for r in reads:
            if ready.get(r, 0) > at:
                at = ready[r]
        if at == clock and used == 2:
            at += 1
        used = used + 1 if at == clock else 1
        events["cycles"][name] += at - clock
        clock = at
        free[which] = at + busy
        for r in wrote:
            ready[r] = at + late
        total += 1
        fn[name] += 1
        ops[op] += 1
        if jump:
            before = pc
        elif op == "bctr":
            events["mispredicted"][name] += 1
        if op in MICRO or (op.endswith(".") and op[:-1] in MICRO):
            events["microcoded"][name] += 1
        elif op in MULDIV:
            events["mul/div"][name] += 1
        if kind:
            events[kind][name] += 1
        if mem is not None:
            base, offset, size = mem
            if kind == "store":
                for b in range(offset & ~7, offset + size, 8):
                    stored[base, b] = total
            elif any(total - stored.get((base, b), -99) < 50 for b in range(offset & ~7, offset + size, 8)):
                events["store->load"][name] += 1
        if dest and dest[0] == "r" and stored:
            for k in [k for k in stored if k[0] == dest]:
                del stored[k]
        if len(stored) > 400:
            stored = {k: v for k, v in stored.items() if total - v < 50}
    names = ["cycles", "load", "store", "store->load", "mispredicted", "microcoded", "mul/div"]
    print(f"{total} instructions; " + ", ".join(f"{n} {sum(events[n].values())}" for n in names))
    print(f"{'instr.':>9} {'%':>5} " + " ".join(f"{n:>12}" for n in names) + "  function")
    for f, n in fn.most_common(lines):
        print(f"{n:9} {100 * n / total:5.1f} " + " ".join(f"{events[k][f]:12}" for k in names) + f"  {f}")
    print("most used:", ", ".join(f"{o} {n}" for o, n in ops.most_common(24)))


main()
