from PIL import Image

im = Image.open("/tmp/frame_018labels.png")
im.crop((0, 0, 64, 384)).resize((256, 1536)).save("/tmp/labels_left.png")
