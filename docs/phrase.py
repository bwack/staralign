"""Draws one spoken phrase: sound, spectrogram, stars. Input from dump.c."""
import json, sys
from PIL import Image, ImageDraw, ImageFont

S, W, LEFT, RIGHT = 2, 1800, 90, 40
BLUE, INK, INK2, GRID, BG = "#257de0", "#191919", "#666666", "#e6e6e6", "#ffffff"
d = json.load(open(sys.argv[1]))
span, data = d["span"], d["phrase"]
FRAME, BINHZ = 128 / 8000, 8000 / 1024
PW, H = W - LEFT - RIGHT, 1330
img = Image.new("RGB", (W * S, H * S), BG)
g = ImageDraw.Draw(img)

def text(x, y, s, size=16, color=INK2, bold=False, anchor="la"):
    name = "DejaVuSans-Bold.ttf" if bold else "DejaVuSans.ttf"
    f = ImageFont.truetype("/usr/share/fonts/truetype/dejavu/" + name, size * S)
    g.text((x * S, y * S), s, font=f, fill=color, anchor=anchor)

def line(pts, color, width=1.0):
    g.line([(x * S, y * S) for x, y in pts], fill=color, width=max(1, round(width * S)))

def xt(t):
    return LEFT + PW * t / span

def axis(y):
    line([(LEFT, y), (LEFT + PW, y)], GRID)
    for s in range(int(span) + 1):
        text(xt(s), y + 5, f"{s} s", 13, anchor="ma")

def fy(top, h, k):
    return top + h - h * k * BINHZ / 4000

def freq(top, h):
    for k in range(5):
        text(LEFT - 10, top + h - h * k / 4, f"{k} kHz", 13, anchor="rm")

text(LEFT, 25, "One spoken phrase", 28, INK, True)
text(LEFT, 66, f"{span - 0.3:.1f} seconds of the synthetic test voice, up to its first pause.")

y = 120
text(LEFT, y, "The sound", 20, INK, True)
w = data["wave"]
peak, mid = max(map(abs, w)), y + 120
for px in range(PW):
    seg = w[px * len(w) // PW:(px + 1) * len(w) // PW] or [0]
    line([(LEFT + px, mid - 75 * max(seg) / peak), (LEFT + px, mid - 75 * min(seg) / peak + 0.6)], BLUE)
axis(y + 205)

y = 370
text(LEFT, y, "Spectrogram (darker = louder)", 20, INK, True)
spec = data["spec"]
hi = max(max(c) for c in spec)
ramp = [(255, 255, 255), (37, 125, 224), (8, 35, 70)]
def shade(v):
    a = min(1, max(0, (v - hi + 13) / 13)) * 2
    i = min(1, int(a))
    return tuple(int(p + (q - p) * (a - i)) for p, q in zip(ramp[i], ramp[i + 1]))
pic = Image.new("RGB", (len(spec), 512))
px = pic.load()
for t, col in enumerate(spec):
    for k, v in enumerate(col):
        px[t, 511 - k] = shade(v)
top, h = y + 40, 340
img.paste(pic.resize((round(PW * S * len(spec) * FRAME / span), h * S), Image.BILINEAR),
          (LEFT * S, top * S))
freq(top, h)
axis(top + h)

y = 800
text(LEFT, y, "Stars and constellations (what staralign actually keeps)", 20, INK, True)
top, h = y + 40, 440
pk = data["peaks"]
pos = lambda p: (xt(p[0]), fy(top, h, p[1]))
for i, (t, k) in enumerate(pk):
    made = 0
    for u, j in pk[i + 1:]:
        dt = round((u - t) / FRAME)
        if dt > 63 or made == 6:
            break
        if dt and abs(j - k) <= 64:
            line([pos((t, k)), pos((u, j))], "#c9dcf5", 0.6)
            made += 1
for p in pk:
    x, yy = pos(p)
    g.ellipse([(x - 3) * S, (yy - 3) * S, (x + 3) * S, (yy + 3) * S], fill=BLUE)
freq(top, h)
axis(top + h)
text(LEFT + PW, y + 4, f"{len(pk)} stars", 16, INK, True, "ra")

img.resize((W, H), Image.LANCZOS).save(sys.argv[2])
