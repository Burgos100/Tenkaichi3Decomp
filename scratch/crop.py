from PIL import Image
im = Image.open('/tmp/frames/frame_054s.png')
im.crop((420, 100, 1100, 340)).resize((1020, 360)).save('/tmp/crop_rows.png')
im.crop((0, 550, 1280, 720)).save('/tmp/crop_bottom.png')
