#!/usr/bin/env python3
"""Build the port's pre-cut menu font (bt3_menu_font.bin) from the USA disc's menu archives.

The Options screen used to cut its lettering out of the disc's label pictures every time it opened; that is what
made it freeze. This tool cuts the same letters once, off-line, and writes a small font file the game only has to
read. The letters are cut by port/tools/make_menu_font.c, which reuses namefont.c's own cutter, so the size, fill
and spacing are exactly the ones the game measured from the disc.

    python3 port/tools/make_menu_font.py [--data DIR] [--out FILE]

`--data` is the folder that holds the game data (the one with pzs3us1/00453.bin); the default is BT3_DATA, then
gamedata. The font goes to port/ps3/assets/bt3_menu_font.bin unless --out says otherwise. Needs a C compiler and
Pillow-free standard Python; the texture decoding is menu_font.py's.
"""
import argparse
import os
import pathlib
import struct
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'port/tools'))
import menu_font as mf  # noqa: E402

SHEET_W, SHEET_H = 512, 256


def archive(path):
    return path.read_bytes()


def packed_member(raw, outer):
    """The BPE-compressed member `outer` of an archive (its member table starts at word 0)."""
    return mf.unpack(mf.section(raw, outer))


def write_sheet(out, name, rgba, width=SHEET_W, height=SHEET_H):
    if rgba is None:
        raise SystemExit(f'make_menu_font: texture {name} could not be decoded')
    src_w = width
    data = bytearray(SHEET_W * SHEET_H * 4)
    for y in range(min(height, SHEET_H)):
        row = rgba[y * src_w * 4:(y + 1) * src_w * 4]
        data[y * SHEET_W * 4:y * SHEET_W * 4 + min(src_w, SHEET_W) * 4] = row[:min(src_w, SHEET_W) * 4]
    (out / f'{name}.rgba').write_bytes(data)


def texture(data, index):
    entry = data[mf.u32(data, 4) * 4 + index * 64:][:64]
    tex0 = struct.unpack_from('<Q', entry, 48)[0]
    width, height = 1 << ((tex0 >> 26) & 15), 1 << ((tex0 >> 30) & 15)
    rgba = mf.texture(data, index)
    return width, height, rgba


def extract(data_dir, work):
    paths = {n: data_dir / 'pzs3us1' / f'{n:05d}.bin' for n in (448, 449, 453)}
    if not all(p.is_file() for p in paths.values()):
        paths = {n: data_dir / f'{n:05d}.bin' for n in (448, 449, 453)}
    for p in paths.values():
        if not p.is_file():
            raise SystemExit(f'make_menu_font: {p} is missing (the USA disc data is needed)')
    stage = packed_member(archive(paths[448]), 2)
    main = packed_member(archive(paths[449]), 2)
    option = packed_member(archive(paths[453]), 1)
    groups = [
        (stage, 6, 'stage', 0, 9),
        (main, 5, 'main', 0, 2),
        (main, 6, 'main_sel', 0, 2),
        (option, 16, 'option', 0, 2),
        (option, 16, 'option_sel', 2, 2),
        (option, 14, 'value', 0, 2),
        (option, 14, 'value_sel', 2, 2),
    ]
    for pack, part, prefix, first, count in groups:
        data = mf.section(pack, part)
        for i in range(count):
            width, height, rgba = texture(data, first + i)
            write_sheet(work, f'{prefix}{i}', rgba, width, height)
            print(f'  {prefix}{i}: {width}x{height}')
    # The action rows (EXIT, Default) are a 256x64 sheet with two 32-pixel rows. Put them in rows 5 and 6 of the
    # value/control sheet, whose own five rows are in rows 0..4, so each style is two 512x256 sheets as the cutter
    # expects (eight rows each).
    for prefix, part, first in (('value', 27, 0), ('value_sel', 27, 1)):
        data = mf.section(option, part)
        width, height, rgba = texture(data, first)
        base = bytearray((work / f'{prefix}1.rgba').read_bytes())
        for y in range(min(height, 64)):
            base[(5 * 32 + y) * SHEET_W * 4:(5 * 32 + y) * SHEET_W * 4 + 256 * 4] = rgba[y * width * 4:(y + 1) * width * 4]
        (work / f'{prefix}1.rgba').write_bytes(base)
        print(f'  {prefix}1 + actions: 512x256')


def shipped_texts():
    """The shipped tree's titles and values, plus the Back bar, in the order the runtime adds them."""
    import json
    labels = []

    def walk(items):
        for item in items:
            if isinstance(item, dict):
                if isinstance(item.get('title'), str):
                    labels.append(item['title'])
                for value in item.get('values', []) or []:
                    if isinstance(value, dict) and isinstance(value.get('text'), str):
                        labels.append(value['text'])
                walk(item.get('items', []) or [])

    path = ROOT / 'port/ps3/bt3_menu.json'
    if path.is_file():
        walk(json.loads(path.read_text(encoding='utf-8')).get('screen', []))
    if not labels:
        raise SystemExit(f'make_menu_font: {path} has no titles or values')
    labels.append('Back')
    return list(dict.fromkeys(labels))


def required_chars():
    """The letters the shipped menu tree asks the font for."""
    text = set()
    for label in shipped_texts():
        text.update(label)
    return text


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--data', default=os.environ.get('BT3_DATA', str(ROOT / 'gamedata')))
    parser.add_argument('--out', default=str(ROOT / 'port/ps3/assets/bt3_menu_font.bin'))
    parser.add_argument('--out-labels', default=None)
    args = parser.parse_args()
    data_dir = pathlib.Path(args.data)
    out = pathlib.Path(args.out)
    labels_out = pathlib.Path(args.out_labels) if args.out_labels else out.with_name('bt3_menu_labels.bin')
    out.parent.mkdir(parents=True, exist_ok=True)
    labels_out.parent.mkdir(parents=True, exist_ok=True)
    texts = shipped_texts()
    with tempfile.TemporaryDirectory(prefix='bt3font-') as temporary:
        work = pathlib.Path(temporary)
        print(f'make_menu_font: reading {data_dir}')
        extract(data_dir, work)
        labels_in = work / 'labels.txt'
        labels_in.write_text('\n'.join(texts) + '\n', encoding='utf-8')
        tool = work / 'make_menu_font'
        subprocess.run(['cc', '-O2', '-o', str(tool), str(ROOT / 'port/tools/make_menu_font.c'), '-lm'],
                       check=True)
        subprocess.run([str(tool), str(work), str(out), str(labels_in), str(labels_out)], check=True)
    raw = out.read_bytes()
    if len(raw) < 24 or raw[:8] != b'BT3MFONT':
        raise SystemExit('make_menu_font: the tool did not write a font file')
    labels_raw = labels_out.read_bytes()
    if len(labels_raw) < 16 or labels_raw[:8] != b'BT3MLBL\x00':
        raise SystemExit('make_menu_font: the tool did not write a label file')
    print(f'make_menu_font: {out} ({len(raw)} bytes)')
    print(f'make_menu_font: {labels_out} ({len(labels_raw)} bytes, {len(texts)} labels)')
    needed = required_chars()
    if needed:
        print('make_menu_font: shipped titles/values use: ' + ''.join(sorted(needed)))


if __name__ == '__main__':
    main()
