from PIL import Image

im = Image.open("/tmp/frame_018labels.png").convert("RGB")
W, H = 32, 32
out = Image.new("RGB", (W * 8, 9 * H * 8), (0, 0, 0))
for i in range(9):
    band = i + 1
    crop = im.crop((0, band * 32, W, band * 32 + 32))
    crop = crop.resize((W * 8, H * 8), Image.NEAREST)
    out.paste(crop, (0, i * H * 8))
out.save("/tmp/fragments.png")
print(out.size)
