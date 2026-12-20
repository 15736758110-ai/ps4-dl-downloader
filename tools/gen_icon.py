from PIL import Image, ImageDraw, ImageFont

W = H = 512
BG   = (13, 27, 46)
BLUE = (58, 134, 255)
WHITE= (232, 241, 251)
GRAY = (147, 169, 194)
GOLD = (255, 209, 71)

BOLD = "/usr/share/fonts/opentype/noto/NotoSansCJK-Bold.ttc"
REG  = "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc"

def load(path, size, idx=2):
    try:
        return ImageFont.truetype(path, size, index=idx)
    except Exception:
        return ImageFont.truetype(path, size, index=0)

img = Image.new("RGB", (W, H), BG)
d = ImageDraw.Draw(img)

# 外框
m = 22
d.rectangle([m, m, W - m, H - m], outline=BLUE, width=9)

# 闪电（经典 bolt 多边形，居中偏上；较 v2.11 整体放大一档，顶部 64、底部 316）
cx = W // 2
bolt = [
    (cx + 48,  64),
    (cx - 44, 184),
    (cx - 8,  184),
    (cx - 40, 316),
    (cx + 52, 176),
    (cx + 14, 176),
]
d.polygon(bolt, fill=GOLD)

def center_text(y, text, font, fill):
    bb = d.textbbox((0, 0), text, font=font)
    w = bb[2] - bb[0]
    x = (W - w) // 2
    d.text((x, y), text, font=font, fill=fill)

center_text(348, "PS4 下载器", load(BOLD, 50), WHITE)
center_text(408, "PS4 Downloader", load(REG, 26), GRAY)
center_text(446, "V2.12 正式版", load(REG, 24), GRAY)

img.save("sce_sys/icon0.png")
print("icon saved", img.size)
