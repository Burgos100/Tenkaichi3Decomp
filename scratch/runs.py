from PIL import Image

im = Image.open("/tmp/frame_037labels.png").convert("RGB")
px = im.load()
for band in (1, 9):
    print("band", band)
    for y in (band * 32 + 16,):
        runs = []
        last = None
        start = 0
        for x in range(512):
            c = px[x, y]
            k = "W" if min(c) > 180 else ("K" if max(c) < 20 else ("P" if abs(c[0] - 94) < 25 and abs(c[1] - 35) < 25 else "?"))
            if k != last:
                if last is not None:
                    runs.append((last, start, x - 1))
                last = k
                start = x
        runs.append((last, start, 511))
        print(y, runs[:20])
