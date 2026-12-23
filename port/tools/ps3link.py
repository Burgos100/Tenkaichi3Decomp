#!/usr/bin/env python3
"""Link the PS3 program and report unresolved symbols as temporary diagnostic placeholders."""
import os
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
OBJ = ROOT / "port/build/obj_ps3"
DATA_OBJ = ROOT / "port/build/obj_ps3_data"
HAL = ROOT / "port/build/ps3"
SOFT_FLOAT = os.environ["BT3_FLOAT"] == "soft"  # (port/ps3/env.sh)
EXE = HAL / "bt3.elf"
STUBS = HAL / "stubs.c"
STUB_OBJ = HAL / "stubs.o"
MAP = HAL / "bt3.map"
LIBS = ["-Wl,--start-group", "-llv2", "-lio", "-lsysutil", "-lrt", "-lsysfs", "-lsysmodule", "-lrsx", "-lgcm_sys", "-laudio", "-lm", "-lpthread", "-Wl,--end-group"]

HARD_FLOAT = {"plat_libm.o", "ps3audio.o", "ps3mix.o", "snd_se.o", "snd_adx.o", "gs_rsx2d.o", "gs_rsx3d.o", "gs_interp3d.o", "ps3panel.o", "p_port_src_gs_gs_core.o", "p_port_src_gs_gs_vu1.o"}  # built for the FPU (halbuild.sh, ps3port.py)
SOFT_LIBRARY = {"plat_libm.o", "ps3softint.o", "p_port_src_softfloat_ps2.o"}  # the maths soft-float code calls

# Functions of the sound and film library (CRI) and the start-up code of the disc's program, which this one does not
# have: only tables of the game's data name them, and nothing that runs reads those tables. They hold 0 there.
LIBRARY_TABLES = re.compile(r"(dvCi|mfCi|htCi)\w+|func_(00100000|002[789AB][0-9A-F]{4})")


def objects(include_stubs=False):
    keep = {"ps3time.o", "ps3pad.o", "main_ps3.o", "plat_stub.o", "plat_libm.o", "ps3softint.o", "ps3video.o", "ps3memory.o", "ps3sync.o", "ps3draw.o", "ps3bench.o", "bench_spu.o", "ps3memcpy.o", "ps3compat.o", "ps3paths.o", "ps3diag.o", "ps3absent.o", "ps3audio.o", "ps3mix.o", "snd_se.o", "snd_adx.o", "gs_rsx2d.o", "gs_rsx3d.o", "gs_interp3d.o", "ps3panel.o",
            "le.o", "le_snd.o", "le_chara.o", "le_stage.o", "le_battle.o"}
    hal = [obj for obj in sorted(HAL.glob("*.o")) if obj.name in keep]
    extra = [STUB_OBJ] if include_stubs and STUB_OBJ.exists() else []
    return hal + sorted(DATA_OBJ.glob("*.o")) + sorted(OBJ.glob("*.o")) + extra


def symbol_sizes():
    out = {}
    paths = [ROOT / "config/symbol_addrs.txt", ROOT / "config/symbol_addrs_dbzp.txt"] + \
            sorted((ROOT / "config/symbols").glob("*.txt"))
    for path in paths:
        if not path.exists():
            continue
        for line in path.read_text().splitlines():
            match = re.match(r"(\w+)\s*=\s*0x[0-9A-Fa-f]+;\s*//\s*size:(0x[0-9A-Fa-f]+)", line)
            if match:
                out[match.group(1)] = int(match.group(2), 16)
    return out


def stub_fail(callsites):
    sizes = symbol_sizes()
    lines = ['/* Generated diagnostic placeholders; unresolved behavior remains. */',
             'extern void Port_StageTrace(const char *);',
             '#define STUB_FN(name) long name(void) { static char told; '
             'if (!told) { told = 1; Port_StageTrace("STUB " #name); } return 0; }']
    funcs, data = [], []
    for name in callsites:
        if re.match(r"^(D_[0-9A-F]{8}|g[A-Za-z])", name):
            size = min(sizes.get(name) or (0x4000 if name.startswith("g") else 0x1000), 0x100000)
            data.append(f"char {name}[{size}];")
        elif re.match(r"^[A-Za-z_]", name):
            funcs.append(f"STUB_FN({name})")
    lines += funcs + ["/* data placeholders */"] + data
    STUBS.write_text("\n".join(lines) + "\n")
    print(f"  diagnostic placeholders: {len(funcs)} functions, {len(data)} zeroed objects")
    print("  not classified (see port/ps3/ps3absent.c): " + " ".join(callsites))


def link(extra_args, include_stubs=False):
    cmd = (["ppu-gcc", "-w", "-Wl,--wrap=main", "-Wl,--wrap=Progress_Main", "-Wl,--wrap=__librt_read_r", "-Wl,--wrap=__librt_open_r", "-Wl,--no-warn-mismatch",
           "-Wl,--defsym=D_3BE71C=0x3BE71C",
           "-Wl,-Map=" + str(MAP), "-o", str(EXE)] + extra_args +
          [str(obj) for obj in objects(include_stubs)] +
          ["-L/usr/local/ps3dev/ppu/lib"] + LIBS)
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)


def missing(result):
    return sorted(set(re.findall(r"undefined reference to \x60([A-Za-z_][A-Za-z0-9_]*)'", result.stderr)))


def symbols(flag, files):
    out = subprocess.run(["ppu-nm", "-A", flag] + [str(f) for f in files], capture_output=True, text=True).stdout
    return {(line.split(":")[0], line.split()[-1]) for line in out.splitlines()}


def wrong_abi():
    """Floating-point routines on the wrong side. The console's libraries (and HARD_FLOAT) pass floats in the
    FPU's registers, the rest of the program in integer ones: nothing fails, the values are just wrong."""
    files = objects()
    if not SOFT_FLOAT:  # every object passes floats as the libraries do: one that calls the software routines was left behind
        soft = {name for _, name in symbols("--defined-only", [f for f in files if f.name in SOFT_LIBRARY]) if re.match(r"__\w*[sd][fi]", name)}
        return sorted(f"{pathlib.Path(obj).name} calls {name}" for obj, name in symbols("-u", files)
                      if name in soft - {"__divsf3"} and pathlib.Path(obj).name not in SOFT_LIBRARY)  # (__divsf3: ps2float.py)
    own = {name for _, name in symbols("--defined-only", files)}
    libm, libgcc = [subprocess.run(["ppu-gcc", option], capture_output=True, text=True).stdout.strip()
                    for option in ("-print-file-name=libm.a", "-print-libgcc-file-name")]
    console = {name for _, name in symbols("--defined-only", [libm])} | {"atof", "strtod", "strtof", "strtold"}
    console |= {name for _, name in symbols("--defined-only", [libgcc]) if re.match(r"__\w*[sdt][fc]", name)}
    assert {"sinf", "__fixunssfdi"} <= console, "the console's libm.a or libgcc.a was not found"
    soft = {name for _, name in symbols("--defined-only", [f for f in files if f.name in SOFT_LIBRARY or "newlib_libm" in f.name])}
    return sorted(f"{pathlib.Path(obj).name} calls {name}" for obj, name in symbols("-u", files)
                  if name in (soft if pathlib.Path(obj).name in HARD_FLOAT else console - own))


def library_tables():
    """The LIBRARY_TABLES names that no code has or asks for."""
    code = {name for _, name in symbols("-g", [f for f in objects() if f.parent != DATA_OBJ])}
    return sorted({name for _, name in symbols("-u", DATA_OBJ.glob("*.o")) if LIBRARY_TABLES.fullmatch(name)} - code)


def main():
    HAL.mkdir(parents=True, exist_ok=True)
    wrong = wrong_abi()
    if wrong:
        print("LINK FAILED: floats would be passed in the wrong registers (see port/include/port_libm.h):")
        print("\n".join("  " + line for line in wrong))
        return 1
    print("link layout: standard PSL1GHT")
    STUBS.unlink(missing_ok=True)  # (an earlier link's list)
    tables = library_tables()
    print(f"left out: {len(tables)} functions that only the library's tables name")
    options = ["-msoft-float"] * SOFT_FLOAT + [f"-Wl,--defsym={name}=0" for name in tables]
    result = link(options)
    count = 0
    for attempt in range(12):
        unresolved = missing(result)
        if not unresolved:
            break
        print(f"link pass {attempt + 1}: {len(unresolved)} unresolved symbols")
        stub_fail(unresolved)
        compiled = subprocess.run(["ppu-gcc", "-c", str(STUBS), "-o", str(STUB_OBJ)] + ["-msoft-float"] * SOFT_FLOAT,
                                  cwd=ROOT, capture_output=True, text=True)
        if compiled.returncode:
            print("diagnostic placeholders did not compile:")
            print("\n".join(compiled.stderr.splitlines()[-12:]))
            return 1
        count += len(unresolved)
        result = link(options, include_stubs=True)
    if result.returncode:
        print("LINK FAILED:")
        errors = [line for line in result.stderr.splitlines()
                  if "undefined reference" in line or "multiple definition" in line or "error:" in line]
        print("\n".join(errors[-24:]))
        print("--- linker stderr tail ---")
        print("\n".join(result.stderr.splitlines()[-60:]))
        return 1
    print("LINK OK:", EXE)
    if count:
        print(f"temporary diagnostic placeholders used: {count}; this ELF is not a runnable game build")
    subprocess.run(["ppu-readelf", "-lW", str(EXE)], check=False)
    return 0


if __name__ == "__main__":
    sys.exit(main())
