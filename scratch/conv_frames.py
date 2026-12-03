from PIL import Image
import pathlib
import sys

src = pathlib.Path("/mnt/c/Users/Renzo/Downloads/rpcs3/dev_hdd0/game/BT3P00001/USRDIR")
out = pathlib.Path("/tmp/frames")
out.mkdir(exist_ok=True)
for p in sorted(src.glob("frame_*.bmp")):
    im = Image.open(p)
    name = p.stem + ".png"
    im.save(out / name)
    print(name, im.size)
