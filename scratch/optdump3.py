import struct

afs = r"/mnt/c/Users/Renzo/Downloads/rpcs3/dev_hdd0/game/BT3P00001/USRDIR/bt3-usa/DATA/PZS3US1.AFS"

with open(afs, "rb") as f:
    h = f.read(8)
    f.seek(8 + 453 * 8)
    off, sz = struct.unpack("<II", f.read(8))
    f.seek(off)
    raw = f.read(sz)

m = raw[0x40:]
packed = struct.unpack_from("<I", m, 4)[0]
size = struct.unpack_from("<I", m, 0)[0]
end = 8 + packed
p = 8
out = bytearray()
while p < end:
    left = list(range(256)); right = [0]*256; ch = 0
    while ch < 256:
        count = m[p]; p += 1
        if count > 127:
            ch += count - 127; count = 0
        if ch == 256: break
        for i in range(count+1):
            left[ch] = m[p]; p += 1
            if ch != left[ch]:
                right[ch] = m[p]; p += 1
            ch += 1
    block = m[p]*256 + m[p+1]; p += 2
    for k in range(block):
        st = [m[p+k]]
        while st:
            v = st.pop()
            if left[v] == v: out.append(v)
            else: st.append(right[v]); st.append(left[v])
    p += block
pack = bytes(out)
assert len(pack) == size

n = struct.unpack_from("<I", pack, 0)[0]
offs = struct.unpack_from("<%dI" % (n+1), pack, 0)
sec = 16
o = offs[sec] & ~3
cnt, entofs = struct.unpack_from("<II", pack, o)
print("section", sec, "count", cnt, "entofs", entofs)
for e in (0, 2):
    q = o + entofs*4 + e*0x40
    pixOfs, clutOfs, pixSize, clutSize = struct.unpack_from("<4I", pack, q)
    pix = o + pixOfs*4
    print("\nentry", e, "pixSectionOffset", hex(pix), "pixSize", hex(pixSize), "clutSectionOffset", hex(o+clutOfs*4), "clutSize", hex(clutSize))
    d = pack[pix:pix+0x120]
    for i in range(0, 0x120, 16):
        c = d[i:i+16]
        print("%04x: %s  %s" % (i, " ".join("%02x" % b for b in c), "".join(chr(b) if 32 <= b < 127 else "." for b in c)))
    print("last 0x40 bytes of pixSize:")
    d2 = pack[pix+pixSize-0x40:pix+pixSize]
    for i in range(0, 0x40, 16):
        c = d2[i:i+16]
        print("%04x: %s" % (i, " ".join("%02x" % b for b in c)))
