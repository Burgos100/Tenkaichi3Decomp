import struct, sys

path = sys.argv[1] if len(sys.argv) > 1 else r"/mnt/c/Users/Renzo/AppData/Local/CrashDumps/rpcs3.exe.10084.dmp"
data = open(path, "rb").read()
sig, ver, nstreams, dirrva, checksum, tds, flags = struct.unpack_from("<IIIIIIQ", data, 0)
streams = {}
for i in range(nstreams):
    t, sz, rva = struct.unpack_from("<III", data, dirrva + i * 12)
    streams.setdefault(t, []).append((sz, rva))

mem = []
sz, rva = streams[5][0]
n = struct.unpack_from("<I", data, rva)[0]
q = rva + 4
for i in range(n):
    start, size, drva = struct.unpack_from("<QII", data, q)
    mem.append((start, size, drva))
    q += 16

addr = 0x87212940ae
print("ranges containing target:", [m for m in mem if m[0] <= addr < m[0]+m[1]])
print("ranges within 2GB of target:")
for m in sorted(mem):
    if abs(m[0]-addr) < 0x80000000:
        print("  %#012x-%#012x size %#x" % (m[0], m[0]+m[1], m[1]))

print("largest ranges:")
for m in sorted(mem, key=lambda x: -x[1])[:20]:
    print("  %#012x-%#012x size %#x" % (m[0], m[0]+m[1], m[1]))

# Search the whole dump for the target value and for 0xaaaaaaaaaaaaaaaa words in writable-looking regions
needle = struct.pack("<Q", addr)
pos = []
i = data.find(needle)
while i != -1 and len(pos) < 40:
    pos.append(i)
    i = data.find(needle, i+1)
print("occurrences of target qword:", [hex(p) for p in pos])
for p in pos[:10]:
    print("  at file %#x: nearby:" % p)
    for k in range(max(0,p-32), min(len(data), p+32), 8):
        print("    %#x %#018x" % (k, struct.unpack_from("<Q", data, k)[0]))
aa = struct.pack("<Q", 0xAAAAAAAAAAAAAAAA)
cnt = 0
mapcnt = {}
for start, size, drva in mem:
    seg = data[drva:drva+size]
    c = seg.count(aa)
    if c:
        mapcnt[(start, size)] = c
        cnt += c
print("0xAA qword count total in captured memory:", cnt)
for (start,size), c in sorted(mapcnt.items(), key=lambda x: -x[1])[:15]:
    print("  %#012x size %#x count %d" % (start, size, c))
