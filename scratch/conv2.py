from PIL import Image

src = "/mnt/c/Users/Renzo/Downloads/rpcs3/dev_hdd0/game/BT3P00001/USRDIR"
for name in ("frame_018labels", "frame_019sheet"):
    im = Image.open(f"{src}/{name}.bmp")
    im.save(f"/tmp/{name}.png")
    print(name, im.size)
