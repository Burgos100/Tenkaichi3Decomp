from PIL import Image, ImageDraw
import pathlib

d = pathlib.Path("/tmp/frames")
files = sorted(d.glob("frame_*s.png"))
thumb_w, thumb_h = 320, 180
cols = 4
rows = (len(files) + cols - 1) // cols
sheet = Image.new("RGB", (cols * thumb_w, rows * (thumb_h + 16)), (30, 30, 30))
draw = ImageDraw.Draw(sheet)
for i, p in enumerate(files):
    im = Image.open(p).convert("RGB")
    im.thumbnail((thumb_w, thumb_h))
    x = (i % cols) * thumb_w
    y = (i // cols) * (thumb_h + 16)
    sheet.paste(im, (x + (thumb_w - im.width) // 2, y))
    draw.text((x + 4, y + thumb_h + 1), p.stem, fill=(255, 255, 255))
sheet.save("/tmp/contact.png")
print(len(files), sheet.size)
