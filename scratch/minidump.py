import struct, sys

path = sys.argv[1] if len(sys.argv) > 1 else r"/mnt/c/Users/Renzo/AppData/Local/CrashDumps/rpcs3.exe.10084.dmp"
data = open(path, "rb").read()
print("dump bytes:", len(data))
sig, ver, nstreams, dirrva, checksum, tds, flags = struct.unpack_from("<IIIIIIQ", data, 0)
print("sig=%#x ver=%#x streams=%d dir=%#x flags=%#x" % (sig, ver, nstreams, dirrva, flags))
streams = {}
for i in range(nstreams):
    t, sz, rva = struct.unpack_from("<III", data, dirrva + i * 12)
    streams.setdefault(t, []).append((sz, rva))
print("streams:", {hex(k): v for k, v in streams.items()})

def md_string(rva):
    n = struct.unpack_from("<I", data, rva)[0]
    return data[rva+4:rva+4+n].decode("utf-16-le", "replace")

modules = []
if 4 in streams:
    sz, rva = streams[4][0]
    n = struct.unpack_from("<I", data, rva)[0]
    q = rva + 4
    for i in range(n):
        base, size, checksum, tds2, namerva = struct.unpack_from("<QIIII", data, q)
        modules.append((base, size, md_string(namerva)))
        q += 108
    print("modules:", len(modules))

def find_module(addr):
    for base, size, name in modules:
        if base <= addr < base + size:
            return name, addr - base
    return None, None

exc = None
if 6 in streams:
    sz, rva = streams[6][0]
    tid, align = struct.unpack_from("<II", data, rva)
    code, eflags, erec, eaddr, nparams, _ = struct.unpack_from("<IIQQII", data, rva + 8)
    params = struct.unpack_from("<15Q", data, rva + 8 + 32)
    ctxsize, ctxrva = struct.unpack_from("<II", data, rva + 8 + 32 + 120)
    print("exception: tid=%#x code=%#x flags=%#x addr=%#x nparams=%d" % (tid, code, eflags, eaddr, nparams))
    print("params:", [hex(x) for x in params[:nparams]])
    print("context size=%d rva=%#x" % (ctxsize, ctxrva))
    ctx = data[ctxrva:ctxrva+ctxsize]
    regs = {}
    for name, off in [("rax",0x88),("rcx",0x90),("rdx",0x98),("rbx",0xA0),("rsp",0xA8),("rbp",0xB0),
                      ("rsi",0xB8),("rdi",0xC0),("r8",0xC8),("r9",0xD0),("r10",0xD8),("r11",0xE0),
                      ("r12",0xE8),("r13",0xF0),("r14",0xF8),("r15",0x100),("rip",0x108)]:
        regs[name] = struct.unpack_from("<Q", ctx, off)[0]
    print("regs:", " ".join("%s=%#x" % (k, v) for k, v in regs.items()))
    mod, off = find_module(regs["rip"])
    print("rip module:", mod, "offset", hex(off) if off is not None else None)
    exc = (tid, regs)

# threads
threads = {}
if 3 in streams:
    sz, rva = streams[3][0]
    n = struct.unpack_from("<I", data, rva)[0]
    q = rva + 4
    for i in range(n):
        tid, susp, priclass, pri, teb, ststart, stsize, strva, ctxsize, ctxrva = struct.unpack_from("<IIIIQQIIII", data, q)
        threads[tid] = (ststart, stsize, strva, ctxsize, ctxrva)
        q += 48
    print("threads:", len(threads))

# memory ranges
mem = []
for t in (5, 9):
    if t not in streams:
        continue
    sz, rva = streams[t][0]
    if t == 5:
        n = struct.unpack_from("<I", data, rva)[0]
        q = rva + 4
        for i in range(n):
            start, size, drva = struct.unpack_from("<QII", data, q)
            mem.append((start, size, drva))
            q += 16
    else:
        n, baserva = struct.unpack_from("<QQ", data, rva)
        q = rva + 16
        cur = baserva
        for i in range(n):
            start, size = struct.unpack_from("<QQ", data, q)
            mem.append((start, size, cur))
            cur += size
            q += 16
print("memory ranges:", len(mem), "total", hex(sum(x[1] for x in mem)))

def read_mem(addr, size):
    for start, msize, rva in mem:
        if start <= addr and addr + size <= start + msize:
            off = addr - start
            return data[rva+off:rva+off+size]
    return None

if exc:
    tid, regs = exc
    st = threads.get(tid)
    print("exception thread record:", st)
    if st:
        start, size, strva, ctxsize, ctxrva = st
        print("stack range %#x..%#x" % (start, start+size))
        stack = data[strva:strva+size]
        rsp = regs["rsp"]
        off = rsp - start
        print("rsp offset in stack:", hex(off))
        # scan the stack for module addresses and JIT-looking addresses
        seen = []
        for o in range(off & ~7, min(len(stack), off + 0x2000), 8):
            v = struct.unpack_from("<Q", stack, o)[0]
            mod, moff = find_module(v)
            if mod:
                seen.append((o, v, mod, moff))
        for o, v, mod, moff in seen[:80]:
            print("  +%04x %#018x %s+%#x" % (o, v, mod, moff))
