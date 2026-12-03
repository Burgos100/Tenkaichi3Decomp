import struct, sys

path = sys.argv[1]
target = int(sys.argv[2], 0)
out = sys.argv[3]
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
for start, size, drva in mem:
    if start <= target < start+size:
        open(out, "wb").write(data[drva:drva+size])
        print("start=%#x size=%#x" % (start, size))
        break
else:
    print("not found")
