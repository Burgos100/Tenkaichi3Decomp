import struct, sys

path = sys.argv[1] if len(sys.argv) > 1 else r"/mnt/c/Users/Renzo/AppData/Local/CrashDumps/rpcs3.exe.10084.dmp"
data = open(path, "rb").read()
hdr = struct.unpack_from("<IIIIIIQ", data, 0)
sig, ver, nstreams, dirrva, checksum, tds, flags = hdr
streams = {}
for i in range(nstreams):
    t, sz, rva = struct.unpack_from("<III", data, dirrva + i * 12)
    streams.setdefault(t, []).append((sz, rva))
print("dump", len(data), "streams", {hex(k): v for k, v in streams.items()})

def md_string(rva):
    n = struct.unpack_from("<I", data, rva)[0]
    return data[rva+4:rva+4+n].decode("utf-16-le", "replace")

modules = []
sz, rva = streams[4][0]
n = struct.unpack_from("<I", data, rva)[0]
q = rva + 4
for i in range(n):
    base, size, checksum2, tds2, namerva = struct.unpack_from("<QIIII", data, q)
    modules.append((base, size, md_string(namerva)))
    q += 108

def find_module(addr):
    for base, size, name in modules:
        if base <= addr < base + size:
            return name, addr - base
    return None, None

# thread list
threads = {}
sz, rva = streams[3][0]
n = struct.unpack_from("<I", data, rva)[0]
q = rva + 4
for i in range(n):
    tid, susp, priclass, pri, teb, ststart, stsize, strva, ctxsize, ctxrva = struct.unpack_from("<IIIIQQIIII", data, q)
    threads[tid] = (ststart, stsize, strva, ctxsize, ctxrva)
    q += 48

# thread names
names = {}
if 0x18 in streams:
    sz, rva = streams[0x18][0]
    n = struct.unpack_from("<I", data, rva)[0]
    print("thread names:", n)
    q = rva + 4
    for i in range(n):
        tid = struct.unpack_from("<I", data, q)[0]
        nrva = struct.unpack_from("<Q", data, q + 8)[0]
        names[tid] = md_string(nrva)
        q += 16

# memory
mem = []
sz, rva = streams[5][0]
n = struct.unpack_from("<I", data, rva)[0]
q = rva + 4
for i in range(n):
    start, size, drva = struct.unpack_from("<QII", data, q)
    mem.append((start, size, drva))
    q += 16

def read_mem(addr, size):
    for start, msize, rva in mem:
        if start <= addr and addr + size <= start + msize:
            off = addr - start
            return data[rva+off:rva+off+size]
    return None

# exception
sz, rva = streams[6][0]
tid, align = struct.unpack_from("<II", data, rva)
code, eflags, erec, eaddr, nparams, _ = struct.unpack_from("<IIQQII", data, rva + 8)
params = struct.unpack_from("<15Q", data, rva + 8 + 32)
ctxsize, ctxrva = struct.unpack_from("<II", data, rva + 8 + 32 + 120)
ctx = data[ctxrva:ctxrva+ctxsize]
regs = {}
for name, off in [("rax",0x88),("rcx",0x90),("rdx",0x98),("rbx",0xA0),("rsp",0xA8),("rbp",0xB0),
                  ("rsi",0xB8),("rdi",0xC0),("r8",0xC8),("r9",0xD0),("r10",0xD8),("r11",0xE0),
                  ("r12",0xE8),("r13",0xF0),("r14",0xF8),("r15",0x100),("rip",0x108)]:
    regs[name] = struct.unpack_from("<Q", ctx, off)[0]
print("EXC tid=%#x name=%r code=%#x addr=%#x params=%s" % (tid, names.get(tid), code, eaddr, [hex(x) for x in params[:nparams]]))
print("regs:", " ".join("%s=%#x" % (k, v) for k, v in regs.items()))
for a in (eaddr, regs["rip"], regs["rsp"]):
    mod, off = find_module(a)
    print("addr %#x -> %s + %s" % (a, mod, hex(off) if off is not None else "?"))

# find stack memory range containing rsp
rsp = regs["rsp"]
stackrange = None
for start, msize, drva in mem:
    if start <= rsp < start + msize:
        stackrange = (start, msize, drva)
        break
print("rsp range:", stackrange and (hex(stackrange[0]), hex(stackrange[1]), hex(stackrange[2])))
if stackrange:
    start, msize, drva = stackrange
    stack = data[drva:drva+msize]
    off = rsp - start
    print("rsp offset", hex(off), "of", hex(msize))
    seen = []
    for o in range(off & ~7, min(len(stack), off + 0x4000), 8):
        v = struct.unpack_from("<Q", stack, o)[0]
        mod, moff = find_module(v)
        if mod:
            seen.append((o, v, mod, moff))
    for o, v, mod, moff in seen[:160]:
        print("  +%05x %#018x %s+%#x" % (o, v, mod, moff))

# which threads' stacks contain interesting addrs
print("thread stack ranges containing rsp:", [(hex(t), names.get(t), hex(s[0]), hex(s[1])) for t, s in threads.items() if s[0] <= rsp < s[0]+s[1]])
