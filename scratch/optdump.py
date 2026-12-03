import struct, sys

afs = r"/mnt/c/Users/Renzo/Downloads/rpcs3/dev_hdd0/game/BT3P00001/USRDIR/bt3-usa/DATA/PZS3US1.AFS"
with open(afs, "rb") as f:
    h = f.read(8)
    assert h[:4] == b"AFS\0", h
    count = struct.unpack("<I", h[4:8])[0]
    print("AFS entries:", count)
    f.seek(8 + 453 * 8)
    off, sz = struct.unpack("<II", f.read(8))
    print("entry 453 off=%#x size=%#x (%d)" % (off, sz, sz))
    f.seek(off)
    data = f.read(sz)

print("first 0x100:")
for i in range(0, 0x100, 16):
    chunk = data[i:i+16]
    print("%04x: %s  %s" % (i, " ".join("%02x" % b for b in chunk), "".join(chr(b) if 32 <= b < 127 else "." for b in chunk)))
print("first words:")
for i in range(0, 0x80, 4):
    print("%#06x %#010x %d" % (i, struct.unpack_from("<I", data, i)[0], struct.unpack_from("<I", data, i)[0]))

# try sphere-style table at 0
n = struct.unpack_from("<I", data, 0)[0]
print("word0 as count:", n)
if 0 < n < 100:
    offs = struct.unpack_from("<%dI" % n, data, 4)
    print("offsets:", [hex(x) for x in offs[:10]], "... max", hex(max(offs)))
    if max(offs) < sz:
        print("table fits raw file")
        for sec in (14, 16, 27):
            o = offs[sec-1]
            print("section %d at %#x: %s" % (sec, o, data[o:o+32].hex()))
