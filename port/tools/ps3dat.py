#!/usr/bin/env python3
"""Write the little-endian .dat list that loads game tables from the user's own disc."""
import pathlib
import re
import struct
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
DATA = ROOT / "port/data"
DATA_OBJ = ROOT / "port/build/obj_ps3_data"
HAL = ROOT / "port/build/ps3"
EXE = HAL / "bt3.elf"
MAP = HAL / "bt3.map"


def index():
    where, checksum = {}, None
    for line in (DATA / "index.txt").read_text().splitlines():
        parts = line.split()
        if len(parts) == 3 and not line.startswith("#"):
            where[parts[0]] = (int(parts[1]), int(parts[2], 16))
        elif len(parts) == 2 and parts[0] == "checksum":
            checksum = int(parts[1], 16)
    if checksum is None:
        raise ValueError("port/data/index.txt has no checksum")
    return where, checksum


def placed_objects():
    pattern = re.compile(r"^\s*\.data\s+0x([0-9a-fA-F]+)\s+0x([0-9a-fA-F]+)\s+(\S+\.o)\s*$")
    placed = {}
    for line in MAP.read_text(errors="replace").splitlines():
        match = pattern.match(line)
        if match:
            obj = pathlib.Path(match.group(3)).name[:-2]
            if (DATA_OBJ / (obj + ".o")).exists():
                placed[obj] = (int(match.group(1), 16), int(match.group(2), 16))
    return placed


def directives(path):
    for raw in path.read_text().splitlines():
        line = raw.split("#", 1)[0].strip()
        if line.endswith(":"):
            yield line, ""
        elif line:
            parts = line.split(None, 1)
            yield parts[0], parts[1].strip() if len(parts) > 1 else ""


def step(offset, directive, args):
    if directive in (".space", ".zero"):
        return offset + int(args.split(",", 1)[0], 0)
    if directive in (".long", ".4byte", ".word"):
        return offset + 4 * max(1, len(args.split(",")))
    if directive in (".short", ".2byte"):
        return offset + 2 * max(1, len(args.split(",")))
    if directive == ".byte":
        return offset + len(args.split(","))
    if directive == ".p2align":
        align = 1 << int(args.split(",", 1)[0], 0)
        return (offset + align - 1) & ~(align - 1)
    return offset


def layout(t, structs):
    """(one swap width per byte, alignment) of an IR type."""
    t = t.strip()
    scalar = {"i8": 1, "i16": 2, "i32": 4, "float": 4, "ptr": 4, "i64": 8, "double": 8}
    if t in scalar:
        return [scalar[t]] * scalar[t], scalar[t]
    if t.startswith("%"):
        return layout(structs[t], structs)
    if t.startswith("["):
        count, element = t[1:-1].split(" x ", 1)
        bytes_, align = layout(element, structs)
        return bytes_ * int(count), align
    packed = t.startswith("<{")
    fields, depth, start = [], 0, 0
    body = t[2:-2] if packed else t[1:-1]
    for i, c in enumerate(body + ","):
        depth += c in "[{<"
        depth -= c in "]}>"
        if c == "," and depth == 0:
            fields.append(body[start:i].strip())
            start = i + 1
    out, most = [], 1
    for field in filter(None, fields):
        bytes_, align = layout(field, structs)
        align = 1 if packed else align
        out += [1] * (-len(out) % align) + bytes_
        most = max(most, align)
    return out + [1] * (-len(out) % most), most


def declarations():
    """What the game's C declares each table to be, from its own IR: name -> {(unsized, swap width per byte)}; an
    unsized array's widths are those of one element."""
    decl = {}
    for path in sorted((ROOT / "port/build/obj_ps3").glob("*.ll")):
        if path.name.endswith(".opt.ll"):
            continue
        structs, types = {}, []  # (a struct's name means what its own file says)
        for line in path.read_text(errors="replace").splitlines():
            if line.startswith("%") and " = type " in line:
                name, body = line.split(" = type ", 1)
                structs[name] = body
            elif line.startswith("@"):
                match = re.match(r"@([\w.$]+) = (?:[a-z_]+ )*?(?:global|constant) (.*?)(?:, align \d+.*)?$", line)
                if match:
                    types.append(match.groups())
        for name, kind in types:
            unsized = kind.startswith("[0 x ")
            try:
                widths = layout(kind[5:-1] if unsized else kind, structs)[0]
            except (KeyError, ValueError):
                continue  # an opaque type: left as words
            decl.setdefault(name, set()).add((unsized, tuple(widths)))
    if not decl:
        raise SystemExit("no IR in port/build/obj_ps3: the tables' types are unknown")
    return decl


VECTOR_END = 0x1C3380  # in SLUS: before it the vector unit's programs and their packets, read as words whatever C says


def table_widths(path, source, source_offset, decl, pointed):
    """Offset in the table file -> swap width, for every byte a C declaration covers."""
    labels, addresses, offset = [], [], 0
    for directive, args in directives(path):
        if directive.endswith(":"):
            labels.append((directive[:-1], offset))
        elif directive in (".long", ".4byte", ".word"):
            addresses.append(offset)
        offset = step(offset, directive, args)
    end, widths = offset, {}
    for name, start in labels:
        if source == 0 and source_offset + start < VECTOR_END:
            continue
        for unsized, element in sorted(decl.get(name, ())):
            # an unsized array of smaller elements runs to the next label that is an object of its own (declared,
            # or pointed to); one of words stops at any label, what follows is words anyway
            words = set(element) == {4}
            stop = min([o for n, o in labels
                        if o > start and (n in decl or (unsized and (words or n in pointed)))] + [end])
            # a "byte array" with addresses in it is a record the C only passes around (the task classes)
            if set(element) == {1} and any(start <= at < stop for at in addresses):
                continue
            covered = element * ((stop - start) // len(element) + 1) if unsized else element
            for i, width in enumerate(covered[:stop - start]):
                widths[start + i] = width
    return widths


def runs(offset, length, widths):
    """A run from the disc cut where the swap width changes; what no declaration covers is words, as before."""
    default = 4 if length % 4 == 0 else 1
    out = []
    for at in range(offset, offset + length):
        width = widths.get(at, default)
        if out and out[-1][2] == width:
            out[-1][1] += 1
        else:
            out.append([at, 1, width])
    for i in range(len(out) - 1, -1, -1):  # (a unit cut by the run's end cannot be swapped: left as bytes)
        at, size, width = out[i]
        if size % width:
            print(f"table layout: {size % width} bytes at {at + size - size % width:#x} are not a whole {width}-byte unit")
            out[i:i + 1] = [r for r in ([at, size - size % width, width], [at + size - size % width, size % width, 1]) if r[1]]
    return out


def main():
    if not EXE.exists() or not MAP.exists():
        print("PS3 ELF or linker map is missing; run make -C port/ps3 first")
        return 1
    where, checksum = index()
    placed = placed_objects()
    records = []
    decl = declarations()
    pointed = {args.strip() for name in where for directive, args in directives(DATA / (name + ".s"))
               if directive in (".long", ".4byte", ".word")}
    for name in sorted(where):
        if name not in placed:
            raise SystemExit(f"{name}: not present in {EXE.name}.map")
        source, source_offset = where[name]
        start, section_size = placed[name]
        path = DATA / (name + ".s")
        consumed = 0
        for directive, args in directives(path):
            consumed = step(consumed, directive, args)
        if consumed > section_size or section_size - consumed > 15:
            raise SystemExit(f"{name}: table is {consumed} bytes, linked section is {section_size}")
        widths = table_widths(path, source, source_offset, decl, pointed)
        offset = 0
        for directive, args in directives(path):
            if directive == ".space":
                length = int(args.split(",", 1)[0], 0)
                if length:  # (the swap width rides in the source's high bits)
                    for at, size, width in runs(offset, length, widths):
                        records.append((start + at, source | width << 8, source_offset + at, size))
            offset = step(offset, directive, args)
    out = HAL / "EBOOT.BIN.dat"
    header = struct.pack("<4sIQ", b"BT3D", len(records), checksum)
    out.write_bytes(header + b"".join(struct.pack("<IIII", *record) for record in records))
    print(f"wrote {len(records)} little-endian data runs ({out.stat().st_size} bytes) to {out}")
    print("table bytes by swap width:", {w: sum(r[3] for r in records if r[1] >> 8 == w) for w in (1, 2, 4, 8)})
    return 0


if __name__ == "__main__":
    sys.exit(main())
