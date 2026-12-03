import struct

p = "/mnt/c/Users/Renzo/Downloads/rpcs3/dev_hdd0/game/BT3P00001/USRDIR/frame_018labels.bmp"
with open(p, "rb") as f:
    data = f.read()
print("size", len(data))
print("magic", data[:2])
(file_size, res1, res2, off) = struct.unpack_from("<IHHI", data, 2)
(hsize, w, h, planes, bpp, comp, imgsize) = struct.unpack_from("<IiiHHII", data, 14)
print(file_size, off, hsize, w, h, planes, bpp, comp, imgsize)
print("alpha bytes nonzero at x=20,y=40:", data[off + (40 * w + 20) * 4 + 3])
print("rgba at 20,40", list(data[off + (40 * w + 20) * 4: off + (40 * w + 20) * 4 + 4]))
# bbox of alpha per band
for band in range(12):
    a = 0
    minx, maxx = 999, -1
    for y in range(band * 32, band * 32 + 32):
        for x in range(w):
            v = data[off + (y * w + x) * 4 + 3]
            if v:
                a += 1
                minx = min(minx, x)
                maxx = max(maxx, x)
    print("band", band, "alpha>0", a, "x", minx, maxx)
