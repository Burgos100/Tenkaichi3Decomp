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


def directives_between(path, start, stop):
    offset = 0
    for directive, args in directives(path):
        after = step(offset, directive, args)
        if start <= offset < stop and after > offset:
            yield directive, args
        offset = after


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


def describe(cc, t, memo, types):
    """Index in `types` of (swap width per byte, {offset of a pointer: what it points to}, C spelling); None for a
    type without a size (void, a function, a struct the file does not define)."""
    t = t.get_canonical()
    spelling = t.spelling
    if spelling not in memo:
        if t.get_size() <= 0:
            memo[spelling] = None
        else:
            memo[spelling] = len(types)
            types.append(None)  # (taken before its members: a menu's items point back to menus)
            types[memo[spelling]] = (*members(cc, t, memo, types), spelling)
    return memo[spelling]


def members(cc, t, memo, types):
    """(swap widths, {offset of a pointer: what it points to}) of one value of the type."""
    t = t.get_canonical()
    size = t.get_size()
    widths, pointers = [0] * max(size, 0), {}

    def place(at, inner, targets):
        for i, width in enumerate(inner, at):
            widths[i] = width if widths[i] in (0, width) else 4  # a union that disagrees: words
        for offset, target in targets.items():
            pointers[at + offset] = target

    if size <= 0:  # (a flexible array member)
        pass
    elif t.kind == cc.TypeKind.CONSTANTARRAY:
        element = members(cc, t.get_array_element_type(), memo, types)
        for i in range(t.get_array_size()):
            place(i * len(element[0]), *element)
    elif t.kind == cc.TypeKind.RECORD:
        for field in t.get_fields():
            at = field.get_field_offsetof() // 8
            if field.is_bitfield():
                at -= at % field.type.get_canonical().get_size()
            place(at, *members(cc, field.type, memo, types))
    else:
        widths = [size] * size
        if t.kind == cc.TypeKind.POINTER:
            target = t.get_pointee().get_canonical()
            if target.kind not in (cc.TypeKind.FUNCTIONPROTO, cc.TypeKind.FUNCTIONNOPROTO):
                pointers[0] = describe(cc, target, memo, types)
    return tuple(w or 1 for w in widths), pointers


def c_types(sources, wanted):
    """The C type of every variable of `wanted` in the preprocessed sources: (types, {(name, unsized, type)})."""
    import clang.cindex as cc
    index_, types, roots = cc.Index.create(), [], set()
    for path in sources:
        unit = index_.parse(str(path), args=["-x", "cpp-output", "--target=x86_64-unknown-linux-gnu", "-std=gnu89",
                                             "-fms-extensions", "-w"])
        memo = {}  # (a struct's name means what its own file says)
        for cursor in unit.cursor.get_children():
            if cursor.kind == cc.CursorKind.VAR_DECL and cursor.spelling in wanted:
                t = cursor.type.get_canonical()
                unsized = t.kind == cc.TypeKind.INCOMPLETEARRAY
                kind = describe(cc, t.get_array_element_type() if unsized else t, memo, types)
                if kind is not None:
                    roots.add((cursor.spelling, unsized, kind))
    return types, roots


def follow(shapes, types, roots):
    """The types of the tables that pointers in other tables lead to, chains included: each pointer
    of a typed table gives its type to the data it points at. shapes: table -> ({label: offset}, {offset of a
    pointer: (symbol, addend)}). Returns (table -> {offset: {(unsized, widths)}}, the targets of void pointers)."""
    at = {label: (name, offset) for name, (labels, _) in shapes.items() for label, offset in labels.items()}
    targets = {(at[sym][0], at[sym][1] + add) for _, pointers in shapes.values()
               for sym, add in pointers.values() if sym in at}
    objects = {name: set() for name in shapes}  # where one thing ends and the next begins
    for name, offset in targets | {at[label] for label, _, _ in roots if label in at}:
        objects[name].add(offset)
    # (position, unsized, type, reached through a pointer: a variable's own type is its declaration's business)
    todo = [(at[label], unsized, kind, False) for label, unsized, kind in sorted(roots) if label in at]
    seen, found, void = set(), {name: {} for name in shapes}, set()
    while todo:
        (name, start), unsized, kind, pointed = todo.pop()
        widths, pointers, _ = types[kind]
        key = (name, start, unsized, pointed, widths,
               tuple((o, None if k is None else types[k][2]) for o, k in sorted(pointers.items())))
        if key in seen:
            continue
        seen.add(key)
        if pointed:
            found[name].setdefault(start, set()).add((unsized, widths))
        longs = shapes[name][1]
        stop = min((o for o in objects[name] if o > start), default=max(longs, default=start) + 1)
        for element in range(start, stop if unsized else start + 1, len(widths)):
            for offset, target in pointers.items():
                sym, add = longs.get(element + offset, (None, 0))
                if element + offset >= stop or sym not in at:
                    continue
                to = (at[sym][0], at[sym][1] + add)
                if target is None:
                    void.add(to)
                else:
                    todo.append((to, True, target, True))
    return found, void


def shape(path):
    """({label: offset}, {offset of an address: (symbol, addend)}) of one table file."""
    labels, pointers, offset = {}, {}, 0
    for directive, args in directives(path):
        if directive.endswith(":"):
            labels[directive[:-1]] = offset
        elif directive in (".long", ".4byte", ".word"):
            for i, value in enumerate(args.split(",")):
                sym, _, add = value.strip().partition("+")
                pointers[offset + 4 * i] = (sym, int(add or "0", 0))
        offset = step(offset, directive, args)
    return labels, pointers


def selftest():
    """A menu whose items and sub menu only its pointers reach (needs libclang: run it in the build container)."""
    import tempfile
    source = """typedef struct Menu Menu;
    typedef struct Item { short text[2]; Menu * __ptr32 __uptr sub; } Item;
    struct Menu { Item * __ptr32 __uptr items; void * __ptr32 __uptr other; };
    extern Menu gMenu;"""
    shapes = {"t": ({"gMenu": 0, "items": 8, "sub": 16, "subItems": 24, "other": 32},
                    {0: ("items", 0), 4: ("other", 0), 12: ("sub", 0), 16: ("subItems", 0)})}
    with tempfile.TemporaryDirectory() as tmp:
        path = pathlib.Path(tmp) / "menu.i"
        path.write_text(source)
        types, roots = c_types([path], {"gMenu"})
    found, void = follow(shapes, types, roots)
    item = (2, 2, 2, 2, 4, 4, 4, 4)
    assert found["t"][8] == {(True, item)} and found["t"][24] == {(True, item)}, found
    assert found["t"][16] == {(True, (4,) * 8)} and void == {("t", 32)}, (found, void)
    print("ok")


def table_widths(path, source, source_offset, decl, pointed, followed):
    """Offset in the table file -> swap width, for every byte a C declaration (or a typed pointer to it) covers."""
    labels, addresses, offset = [], [], 0
    for directive, args in directives(path):
        if directive.endswith(":"):
            labels.append((directive[:-1], offset))
        elif directive in (".long", ".4byte", ".word"):
            addresses.append(offset)
        offset = step(offset, directive, args)
    end, widths = offset, {}
    typed = dict(followed)
    typed.update({start: decl[name] for name, start in labels if name in decl})  # (its own declaration wins)
    for start, kinds in sorted(typed.items()):
        if source == 0 and source_offset + start < VECTOR_END:
            continue
        for unsized, element in sorted(kinds):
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
    shapes = {name: shape(DATA / (name + ".s")) for name in where}
    pointed = {sym for _, pointers in shapes.values() for sym, _ in pointers.values()}
    # the game's own sources (p_* and port_* are the port's, 64-bit pointers)
    sources = [path for path in sorted((ROOT / "port/build/obj_ps3").glob("*.i"))
               if not path.name.startswith(("p_", "port_"))]
    followed, void = follow(shapes, *c_types(sources, {label for labels, _ in shapes.values() for label in labels}))
    untyped = {}  # why no type -> the tables left as words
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
        widths = table_widths(path, source, source_offset, decl, pointed, followed[name])
        labels, _ = shapes[name]
        for label, begin in sorted(labels.items(), key=lambda item: item[1]):
            stop = min([o for o in labels.values() if o > begin] + [consumed])
            # reached only through a pointer, with bytes from the disc, and no type on the way
            if (label in pointed and label not in decl and begin not in followed[name] and begin not in widths
                    and any(d == ".space" for d, _ in directives_between(path, begin, stop))):
                untyped.setdefault("behind a void pointer" if (name, begin) in void else "behind an untyped table", []).append(label)
        offset = 0
        for directive, args in directives(path):
            if directive == ".space":
                length = int(args.split(",", 1)[0], 0)
                if length:  # (the swap width rides in the source's high bits)
                    for at, size, width in runs(offset, length, widths):
                        records.append((start + at, source | width << 8, source_offset + at, size))
            offset = step(offset, directive, args)
    for why, labels_ in untyped.items():
        print(f"table layout: no type for {len(labels_)} tables {why}, left as words: {' '.join(labels_)}")
    out = HAL / "EBOOT.BIN.dat"
    header = struct.pack("<4sIQ", b"BT3D", len(records), checksum)
    out.write_bytes(header + b"".join(struct.pack("<IIII", *record) for record in records))
    print(f"wrote {len(records)} little-endian data runs ({out.stat().st_size} bytes) to {out}")
    print("table bytes by swap width:", {w: sum(r[3] for r in records if r[1] >> 8 == w) for w in (1, 2, 4, 8)})
    return 0


if __name__ == "__main__":
    sys.exit(selftest() if sys.argv[1:] == ["--selftest"] else main())
