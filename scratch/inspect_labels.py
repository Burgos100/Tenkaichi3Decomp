from PIL import Image

p = "/tmp/frame_018labels.png"
im = Image.open(p)
print(im.mode, im.size)
rgba = im.convert("RGBA")
px = rgba.load()
for band in range(12):
    y0 = band * 32
    minx = 512
    maxx = -1
    miny = 32
    maxy = -1
    n = 0
    for y in range(y0, y0 + 32):
        for x in range(512):
            r, g, b, a = px[x, y]
            # count "bright" pixels (text fill likely white-ish)
            if r > 180 and g > 180 and b > 180:
                n += 1
                minx = min(minx, x)
                maxx = max(maxx, x)
                miny = min(miny, y - y0)
                maxy = max(maxy, y - y0)
    print(band, "bright", n, "bbox", (minx, miny, maxx, maxy))
