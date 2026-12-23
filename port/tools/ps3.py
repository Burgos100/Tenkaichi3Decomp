#!/usr/bin/env python3
"""PS3 (ps3dev PPU + PSL1GHT) build of Tenkaichi3Decomp — workhorse experiment.

Compiles one game file through the PS3 pipeline and links its object:
  prepare (portsrc) -> preprocess (host gcc, exact flags of the PC build)
  -> eeconst.transform (PS2 float constants)
  -> ptr32.transform (4-byte pointers, libclang)
  -> clang -emit-llvm -target powerpc64-unknown-linux-gnu
     -> irfix.fix (memcpy/call-through-ptr32/datasection repairs)
     -> llc -mtriple=powerpc64-unknown-linux-gnu -filetype=obj
  -> ppu-gcc link (PSL1GHT)

Usage: python3 port/tools/ps3.py src/main.c ...
"""
import os, pathlib, re, subprocess, sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "port/tools"))
import portsrc, eeconst, ptr32, irfix, ps2float

FLOAT = os.environ["BT3_FLOAT"] # how the game's floats are done and passed: soft, exact or fast (port/ps3/env.sh)
assert FLOAT in ("soft", "exact", "fast"), f"BT3_FLOAT={FLOAT}?"
FPU = FLOAT != "soft"

OBJ = ROOT / "port/build/obj_ps3"
OUT = ROOT / "port/build/ps3"
# The target's own C headers (the newlib ppu-gcc links against): the port's files should be seen by the
# preprocessor exactly as the target will see them, not by the host's glibc.
LIBCINC = pathlib.Path("/usr/local/ps3dev/ppu/powerpc64-ps3-elf/include")
CPP = ["gcc", "-m32", "-std=gnu89", "-D_POSIX_THREADS=1", "-D_POSIX_MONOTONIC_CLOCK=1", "-E", "-O2", "-U_FORTIFY_SOURCE", "-D_FORTIFY_SOURCE=0", "-fno-strict-aliasing", "-ffp-contract=off", "-fcommon", "-w",
       "-fno-pic", "-fno-builtin", "-msoft-float", "-mno-sse", "-mno-mmx", "-malign-double", "-include", "port_libm.h",
       "-Iinclude", "-Iport/include", "-include", "port_compat.h"]
# The game's sources go through the x86-64 frontend, the only one that honours __ptr32/__uptr (ptr32.py):
# it emits address-space-271 pointers, which lower271 turns into plain i32 values (port/tools/lower271.cpp)
# before the module is retargeted to the PPU. Without that, every game pointer field is 8 bytes wide while
# the game's data tables and the .dat loader use the PS2's 4-byte layout. The port's own sources stay on the
# PPU frontend: their pointers are native 64-bit.
TARGET = ["--target=x86_64-unknown-linux-gnu"]
PPC_TARGET = ["--target=powerpc64-unknown-linux-gnu"]
PPC_DATALAYOUT = "E-m:e-Fi64-i64:64-i128:128-n32:64-S128-v256:256:256-v512:512:512"
LOWER271 = ROOT / "port/tools/lower271"

def compile_one(f, route="game", extra_cpp=(), hard_float=False, altivec=False, vu0=False):
    """route "game": the game's sources (compat header, port_libm forced in).
       route "port": the port's own sources (no compat header; PORT_PS3 defined; flags of undefined.py's
       port rules minus SF_FAST_CALLS, the PC's fast paths).
       hard_float: use the PPU's own floating-point unit even with BT3_FLOAT=soft. Only for code whose outside functions take
       integers (the renderer: Vertex fields are read from memory, so no float ABI crosses an object).
       altivec: let the file use the PPU's vector unit (the renderer's blend loops).
       vu0: the vector library, whose arithmetic (the VU0's) is in its source: port/ps3/ps2float.h."""
    if route == "port":
        # LP64, like the PPU target: with -m32 the target's <stdint.h> picks "unsigned long" for
        # uint32_t, and clang (powerpc64) then makes those fields 64 bits wide.
        cpp = ["gcc", "-m64", "-std=gnu99", "-D_POSIX_THREADS=1", "-D_POSIX_MONOTONIC_CLOCK=1", "-E", "-O2", "-U_FORTIFY_SOURCE", "-D_FORTIFY_SOURCE=0", "-fno-strict-aliasing", "-ffp-contract=off", "-fcommon", "-w",
               "-fno-pic", "-fno-builtin", "-msoft-float", "-mno-sse", "-mno-mmx",
               "-DPORT_PS3=1", "-include", "port_libm.h",
               "-Iinclude", "-Iport/include", "-Iport/src",
               "-isystem", LIBCINC]
    elif route == "newlib":
        # The PS2's maths library: no port_libm.h here (its #define pow Port_pow would rename the
        # library's own __DECL_SIMD_pow macro); newlib_shim.h comes in on top (see ps3port.py).
        # LP64, like the PPU target: with -m32 the target's <stdint.h> picks "unsigned long" for
        # uint32_t, and clang (powerpc64) then makes those fields 64 bits wide. The bit-twiddling
        # routines (floorf's union, for one) read a 64-bit word and return 0 for every x >= 0.
        cpp = ["gcc", "-m64", "-std=gnu99", "-D_POSIX_THREADS=1", "-D_POSIX_MONOTONIC_CLOCK=1", "-E", "-O2", "-U_FORTIFY_SOURCE", "-D_FORTIFY_SOURCE=0", "-fno-strict-aliasing", "-ffp-contract=off", "-fcommon", "-w",
               "-fno-pic", "-fno-builtin", "-msoft-float", "-mno-sse", "-mno-mmx", "-malign-double",
               "-Iport/include", "-isystem", LIBCINC]
    else:
        cpp = ["gcc", "-m32", "-std=gnu89", "-D_POSIX_THREADS=1", "-D_POSIX_MONOTONIC_CLOCK=1", "-DPORT_PS3=1", "-E", "-O2", "-U_FORTIFY_SOURCE", "-D_FORTIFY_SOURCE=0", "-fno-strict-aliasing", "-ffp-contract=off", "-fcommon", "-w",
               "-fno-pic", "-fno-builtin", "-msoft-float", "-mno-sse", "-mno-mmx", "-malign-double", "-include", "port_libm.h",
               "-Iinclude", "-Iport/include", "-include", "port_compat.h"]
    if FPU:
        cpp.append("-DPORT_PS3_FPU=1")
    try:
        rel = f.relative_to(ROOT / "src")
        name = str(rel)[:-2].replace("/", "_")
    except ValueError:
        name = "p_" + str(f.relative_to(ROOT))[:-2].replace("/", "_")
    src, done, missing = portsrc.prepare(f)
    if missing:
        print("no C for:", f.name, " ".join(missing))
    o = OBJ / (name + ".o")
    i = pathlib.Path(str(o)[:-2] + ".i")
    r = subprocess.run(cpp + list(extra_cpp) + [f"-I{f.parent}", "-E", str(src)], cwd=ROOT, capture_output=True, text=True)
    if r.returncode:
        return None, f"cpp: {r.stderr[-400:]}"
    i.write_text(eeconst.transform(r.stdout))
    # ptr32: the game's pointers, 4 bytes
    frontend = TARGET if route == "game" else PPC_TARGET
    std = "-std=gnu89"
    try:
        text = ptr32.transform(i, ["-x", "cpp-output", frontend[0], std, "-fms-extensions", "-w",
                                   "-Wno-error=return-mismatch"])
    except RuntimeError as e:
        return None, f"ptr32: {e}"
    i.write_text(text, encoding="latin-1")
    # LLVM IR
    ll = pathlib.Path(str(o)[:-2] + ".ll")
    # -std=gnu89 -fno-gnu89-inline: the game sources see the host's glibc <stdio.h>, whose extern-inline
    # helpers (vprintf, getchar, ...) would otherwise be emitted as strong definitions in every object that
    # includes it. The target's libc supplies the real ones. The port's own sources are C99.
    cstd = ["-std=gnu89", "-fno-gnu89-inline"] if route == "game" else []
    cmd = ["clang"] + frontend + cstd + ["-S", "-emit-llvm", "-fms-extensions", "-w", "-Wno-error=return-mismatch",
                                "-Wno-error=implicit-function-declaration", "-Wno-error=implicit-int",
                                "-Wno-error=incompatible-function-pointer-types", "-Wno-error=incompatible-pointer-types",
                                "-x", "cpp-output", "-o", str(ll)]
    if FPU and not hard_float:
        cmd.append("-ffp-contract=off") # (a * b + c in one rounding)
    if route == "game":
        cmd.append("-ftrivial-auto-var-init=zero") # (the PS2 has no NaN: nought times what nobody wrote was nought)
    # strip -D flags: the input is preprocessed already
    c2 = [a for a in cmd]
    r = subprocess.run(c2 + [str(i)], cwd=ROOT, capture_output=True, text=True)
    if r.returncode:
        return None, "clang: " + (r.stderr or r.stdout)[-500:]
    text, _ = irfix.fix(ll.read_text())
    # clang emits the IR at -O0, which marks every function "noinline optnone": optnone tells every later pass
    # (llc included) to leave the function alone, so every local stayed in its stack slot and the GS rasteriser
    # ran at 158 ns a pixel. Drop both, keep noinline on the few functions that must stay out of their huge
    # callers, and optimise here so llc gets ordinary -O2 IR.
    text = text.replace("noinline ", "").replace(" optnone", "")
    text = re.sub(r"(define [^\n]*@(?:menu_span_opaque|menu_span_blend(?:_fast)?|sprite_span|menu_blend8_vec)\([^\n]*\)) #0 \{", r"\1 #1 {", text)
    if "#1 {" in text:
        text += "\nattributes #1 = { noinline }\n"
    # The PPE issues in order and LLVM has no model of it: the A2's is the nearest, and only orders the instructions
    # (-mcpu=a2 would also use some that the PPE lacks). Nothing here walks the stack by its frame pointers.
    text = re.sub(r' "(?:frame-pointer|tune-cpu)"="[^"]*"', "", text)
    text = re.sub(r"^(attributes #\d+ = \{.*) \}$", r'\1 "tune-cpu"="a2" }', text, flags=re.M)
    ll.write_text(text)
    if route == "game":
        # The x86 frontend's address-space-271 pointers become i32, then the module is retargeted to the
        # big-endian PPU before opt/llc see it.
        raw = pathlib.Path(str(o)[:-2] + ".raw.ll")
        r = subprocess.run([str(LOWER271), str(ll), str(raw)], cwd=ROOT, capture_output=True, text=True)
        if r.returncode:
            return None, "lower271: " + (r.stderr or r.stdout)[-600:]
        text = raw.read_text()
        raw.unlink(missing_ok=True)
        text = re.sub(r'target datalayout = "[^"]*"', f'target datalayout = "{PPC_DATALAYOUT}"', text)
        text = re.sub(r'target triple = "[^"]*"', 'target triple = "powerpc64-unknown-linux-gnu"', text)
        # the frontend's x86 features mean nothing to the PPU backend
        text = re.sub(r' "target-cpu"="[^"]*"', "", text)
        text = re.sub(r' "target-features"="[^"]*"', "", text)
        ll.write_text(text)
    opt_ll = ll.with_suffix(".opt.ll")
    scalar = ["-vectorize-loops=false", "-vectorize-slp=false", "-disable-vector-combine"] if FPU and not hard_float else []
    r = subprocess.run(["opt", "-O2", "-S", str(ll), "-o", str(opt_ll)] + scalar, cwd=ROOT, capture_output=True, text=True)
    if r.returncode:
        return None, "opt: " + (r.stderr or r.stdout)[-600:]
    if FPU and not hard_float and not vu0:
        try:
            opt_ll.write_text(ps2float.convert(opt_ll.read_text(), FLOAT == "exact"))
        except ValueError as e:
            return None, f"ps2float: {e}"
        r = subprocess.run(["opt", "-passes=always-inline,function(instsimplify,simplifycfg),globaldce", "-S", str(opt_ll), "-o", str(opt_ll)],
                           cwd=ROOT, capture_output=True, text=True)
        if r.returncode:
            return None, "opt: " + (r.stderr or r.stdout)[-600:]
    # PPC64 BE object
    features = "+hard-float" if hard_float or FPU else "-hard-float"
    if altivec:
        features += ",+altivec"
    elif FPU and not hard_float:
        features += ",-altivec" # (it rounds to nearest)
    r = subprocess.run(["llc", "-O2", "-filetype=obj", "-relocation-model=static", "--mtriple=powerpc64-unknown-linux-gnu",
                        "-mattr=" + features, str(opt_ll), "-o", str(o)], cwd=ROOT, capture_output=True, text=True)
    if r.returncode:
        return None, "llc: " + (r.stderr or r.stdout)[-600:]
    return o, None

def main(argv):
    OBJ.mkdir(parents=True, exist_ok=True)
    OUT.mkdir(parents=True, exist_ok=True)
    ok = 0
    for a in argv:
        f = ROOT / a
        o, err = compile_one(f)
        if err:
            print("FAILED", f.name, err[:400])
        else:
            print("ok", f.name)
            ok += 1
    return 0 if ok == len(argv) else 1

if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
