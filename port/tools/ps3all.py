#!/usr/bin/env python3
"""Compile the decompiled game's sources for the PS3 PPU target."""
import pathlib
import sys
from concurrent.futures import ProcessPoolExecutor

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "port/tools"))
import ps3
import portsrc

def main():
    ps3.OBJ.mkdir(parents=True, exist_ok=True)
    files = portsrc.sources()
    errors = []
    with ProcessPoolExecutor(max_workers=8) as pool:
        results = list(pool.map(ps3.compile_one, files))
    for source, (_, error) in zip(files, results):
        if error:
            errors.append((source.name, error))
        else:
            print("ok", source.name)
    for name, error in errors:
        print("FAILED", name, error[:400].replace("\\n", " | "))
    print("compiled:", len(files) - len(errors), "of", len(files))
    return 1 if errors else 0

if __name__ == "__main__":
    sys.exit(main())
