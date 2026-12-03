from PIL import Image

p = "/tmp/frame_037labels.png"
im = Image.open(p).convert("RGB")
px = im.load()
for band in range(12):
    minx = 512
    maxx = -1
    n = 0
    for y in range(band * 32, band * 32 + 32):
        for x in range(512):
            r, g, b = px[x, y]
            if r > 180 and g > 180 and b > 180:
                n += 1
                minx = min(minx, x)
                maxx = max(maxx, x)
    print(band, n, minx, maxx)
