import struct

afs = r"/mnt/c/Users/Renzo/Downloads/rpcs3/dev_hdd0/game/BT3P00001/USRDIR/bt3-usa/DATA/PZS3US1.AFS"

def afs_entry(idx):
    with open(afs, "rb") as f:
        h = f.read(8)
        assert h[:4] == b"AFS\0", h
        f.seek(8 + idx * 8)
        off, sz = struct.unpack("<II", f.read(8))
        f.seek(off)
        return f.read(sz)

def bpe_unpack(member, size):
    packed = struct.unpack_from("<I", member, 4)[0]
    end = 8 + packed
    p = 8
    out = bytearray()
    while p < end:
        left = list(range(256))
        right = [0] * 256
        ch = 0
        while ch < 256:
            count = member[p]; p += 1
            if count > 127:
                ch += count - 127
                count = 0
            if ch == 256:
                break
            for i in range(count + 1):
                left[ch] = member[p]; p += 1
                if ch != left[ch]:
                    right[ch] = member[p]; p += 1
                ch += 1
        block = member[p] * 256 + member[p + 1]; p += 2
        for k in range(block):
            stack = [member[p + k]]
            while stack:
                v = stack.pop()
                if left[v] == v:
                    out.append(v)
                else:
                    stack.append(right[v])
                    stack.append(left[v])
        p += block
    assert p == end, (p, end)
    assert len(out) == size, (len(out), size)
    return bytes(out)

raw = afs_entry(453)
print("raw entry size", len(raw), hex(len(raw)))
mcount, moff, msize = struct.unpack_from("<III", raw, 0)
print("member count", mcount, "offset", hex(moff), "size", hex(msize))
usize, psize = struct.unpack_from("<II", raw, moff)
print("bpe size", usize, "packed", psize)
pack = bpe_unpack(raw[moff:], usize)
print("decoded pack", len(pack), hex(len(pack)))
print("first words:", [hex(x) for x in struct.unpack_from("<8I", pack, 0)])
n = struct.unpack_from("<I", pack, 0)[0]
print("count word", n)
offs = struct.unpack_from("<%dI" % (n + 1), pack, 0)
print("offset words:", [hex(x) for x in offs[:10]], "...", [hex(x) for x in offs[-5:]])
for sec in (14, 16, 27, 8):
    o = offs[sec]
    o &= ~3
    print("\n== section %d at %#x ==" % (sec, o))
    secdata = pack[o:o + 0x120]
    for i in range(0, 0x80, 16):
        c = secdata[i:i+16]
        print("%04x: %s  %s" % (i, " ".join("%02x" % b for b in c),
                                "".join(chr(b) if 32 <= b < 127 else "." for b in c)))
    cnt, entofs = struct.unpack_from("<II", pack, o)
    print("count=%d entOfs=%#x (%d) -> entries at %#x" % (cnt, entofs, entofs, o + entofs * 4))
    if cnt < 0x1000 and entofs < 0x100000 and o + entofs * 4 + cnt * 0x40 <= len(pack):
        for e in range(min(cnt, 8)):
            q = o + entofs * 4 + e * 0x40
            pixOfs, clutOfs, pixSize, clutSize, tbpStep, cbpStep, pixBlt, clutBlt, tbpOfs, cbpOfs = struct.unpack_from("<10I", pack, q)
            tex0 = struct.unpack_from("<Q", pack, q + 0x30)[0]
            print(" e%d pixOfs=%#x clutOfs=%#x pixSize=%#x(%d) clutSize=%#x(%d) tbpStep=%#x cbpStep=%#x tbpOfs=%#x cbpOfs=%#x tex0=%#x" % (
                e, pixOfs, clutOfs, pixSize, pixSize, clutSize, clutSize, tbpStep, cbpStep, tbpOfs, cbpOfs, tex0))
            need = 0x60 + ((pixSize - 0x60) if pixSize >= 0x60 else 0)
            print("     packet end (section-relative) = %#x, section offset = %#x" % (pixOfs * 4 + pixSize, o + pixOfs * 4 + pixSize))
