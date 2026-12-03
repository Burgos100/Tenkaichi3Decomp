from PIL import Image
from collections import Counter

im = Image.open("/tmp/frame_018labels.png").convert("RGB")
px = im.load()
for band in (1, 9):
    print("band", band)
    c = Counter(px[x, band * 32 + y] for y in range(32) for x in range(512))
    print(c.most_common(8))
    # ascii of left 64 px, luminance
    for y in range(32):
        row = ""
        for x in range(64):
            r, g, b = px[x, band * 32 + y]
            lum = (r + g + b) // 3
            row += " .:-=+*#%@"[min(9, lum * 10 // 256)]
        print(row)
