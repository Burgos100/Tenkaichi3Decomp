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

target = 0x87212940ae
for start, size, drva in mem:
    if start <= target < start+size:
        print("range %#x..%#x size %#x file %#x offset %#x" % (start, start+size, size, drva, target-start))
        b = data[drva:drva+size]
        for i in range(0, size, 16):
            chunk = b[i:i+16]
            print("%08x: %s  %s" % (start+i, " ".join("%02x" % x for x in chunk), "".join(chr(x) if 32 <= x < 127 else "." for x in chunk)))
        break
