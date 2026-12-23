#!/usr/bin/env python3
"""What each instruction of a program needs and takes, for ppe.c: its unit, the cycles until its result can be used (GCC's
cell.md has them), those it keeps the unit for, the registers and the memory it touches.
  instructions.py <program> <out>
  instructions.py --filter <program> <map>      qemu's -dfilter for the renderer's code: without it all else is printed too"""
import re
import struct
import subprocess
import sys

MICRO = {"slw", "srw", "sld", "srd", "sraw", "srad", "rlwnm", "rotlw", "rldcl", "rldcr", "rotld", "lmw", "stmw", "lswi", "stswi", "lhau", "lwaux", "lhaux", "mtcrf"}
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


DRAWS = re.compile(r"gs_core|gs_vu1|gs_rsx3d|gs_rsx2d|gs_interp3d|librsx|lib_a-mem|ps3copy|lists\.o|mem(cpy|set|cmp|move)|softint")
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


SIZES = {"b": 1, "h": 2, "w": 4, "d": 8, "s": 4, "v": 16}


def number(reg):
    return 96 + int(reg[2:]) if reg[0] == "c" else int(reg[1:]) + {"r": 0, "f": 32, "v": 64}[reg[0]]


def table(code, out):
    """ppe.c's Op for each instruction, and the functions' names."""
    first, last = min(code), max(code)
    names = {}
    for c in code.values():
        names.setdefault(c[0], len(names))
    on, off = (next(a for a, c in code.items() if c[0] == n) for n in ("trace_on", "trace_off"))
    with open(out, "wb") as f:
        f.write(struct.pack("<5I", first, (last - first) // 4 + 1, len(names), on, off))
        for at in range(first, last + 4, 4):
            name, op, kind, m, jump, reads, wrote, (which, late, busy), args = code.get(at) or ("", "", "", None, False, [], [], (2, 1, 1), "")
            ahead, zero = op.startswith("dcbt"), op.startswith("dcbz")
            flags = (kind == "load") | (kind == "store") << 1 | jump << 2 | (op == "bctr") << 3 | ahead << 4 | zero << 5
            base = index = 255
            offset = size = 0
            if kind or ahead or zero:
                plain = op.rstrip("x").rstrip("u").lstrip("l").replace("st", "", 1).lstrip("f")
                size = 4 if op == "stfiwx" else 1 if ahead or zero else SIZES.get(plain[:1], 4)
                if m:
                    base, offset = int(m.group(2)[1:]), int(m.group(1))
                else:
                    two = args.split(",")[-2:] if not (ahead or zero) else args.split(",")[:2]
                    base, index = (int(r[1:]) if r[0] == "r" else 255 for r in two)
                if base == 0 and not (m and op.rstrip("x").endswith("u")):
                    base = 255
            pad = lambda regs, n: bytes((sorted({number(r) for r in regs}) + [255] * n)[:n])
            wrote = [number(r) for r in wrote][:3]
            f.write(struct.pack("<7B6s3sHxxi", which, late, busy, flags, size, base, index, pad(reads, 6), bytes(wrote + [255] * (3 - len(wrote))),
                                names.get(name, 0), offset))
        for n in names:
            f.write(n.encode()[:63].ljust(64, b"\0"))


def main():
    if sys.argv[1] == "--filter":
        return print(ranges(sys.argv[2], sys.argv[3]))
    code, name = {}, "?"
    for l in subprocess.Popen(["powerpc64-linux-gnu-objdump", "-d", "--no-show-raw-insn", sys.argv[1]], stdout=subprocess.PIPE, text=True).stdout:
        if l.endswith(">:\n"):
            name = l[l.index("<") + 1:-3].lstrip(".")
        elif ":\t" in l:
            at, text = l.split(":\t", 1)
            op, _, args = text.strip().partition(" ")
            op = op.rstrip("+-")
            args = args.split("<")[0].split("#")[0].strip()
            kind = "store" if op.startswith("st") else "load" if op[0] == "l" and op not in ("li", "lis", "lwsync", "lvsl", "lvsr") else ""
            jump = op[0] == "b" and op not in ("b", "bl", "blr", "bctr", "bctrl")
            regs = REG.findall(args)
            if (op.startswith("cmp") and "cr" not in args) or (jump and "cr" not in args):
                regs.insert(0, "cr0")
            wrote = [] if kind == "store" or op[0] == "b" or not regs else [regs[0]]
            reads = regs if not wrote else regs[1:]
            m = MEM.search(args)
            if kind and op.rstrip("x").endswith("u"):
                wrote = wrote + [m.group(2) if m else regs[1]]
            code[int(at, 16)] = (name, op, kind, m, jump, reads, wrote, unit(op, kind, args), args)
    table(code, sys.argv[2])


main()
