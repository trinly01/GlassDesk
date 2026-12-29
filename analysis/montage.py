import sys, glob
from PIL import Image
files = sorted(glob.glob("frames/*.bmp"))
n = len(files)
if n == 0:
    print("no frames"); sys.exit()
# montage: every Nth frame in a grid
cols = 5
step = max(1, n // 20)
sel = files[::step][:20]
imgs = []
for f in sel:
    img = Image.open(f)
    img.thumbnail((380, 214))
    imgs.append((f.split("/")[-1], img.copy()))
w, h = imgs[0][1].size
rows = (len(imgs) + cols - 1) // cols
sheet = Image.new("RGB", (cols * w, rows * (h + 14)), (20, 20, 20))
from PIL import ImageDraw
d = ImageDraw.Draw(sheet)
for i, (name, img) in enumerate(imgs):
    x = (i % cols) * w
    y = (i // cols) * (h + 14)
    sheet.paste(img, (x, y))
    d.text((x + 4, y + h + 1), name, fill=(255, 255, 0))
sheet.save("montage.png")
print("montage:", len(imgs), "frames of", n)
