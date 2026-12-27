"""Draws docs/algorithm.png from the JSON written by dump.c."""
import json, math, sys
from PIL import Image, ImageDraw, ImageFont

S = 2                                   # draw at 2x, then shrink (smooth edges)
W, LEFT, RIGHT = 1600, 110, 50
BLUE, ORANGE = "#257de0", "#f47230"     # camera, recorder
INK, INK2, GRID, BG = "#191919", "#666666", "#e6e6e6", "#ffffff"

d = json.load(open(sys.argv[1]))
span, off = d["span"], d["offset"]
cam, rec = d["camera"], d["recorder"]
FRAME = 128 / 8000                      # seconds per time step
BINHZ = 8000 / 1024                     # Hz per frequency bin

img = Image.new("RGB", (W * S, 2900 * S), BG)
g = ImageDraw.Draw(img)

def font(size, bold=False):
    name = "DejaVuSans-Bold.ttf" if bold else "DejaVuSans.ttf"
    return ImageFont.truetype("/usr/share/fonts/truetype/dejavu/" + name, size * S)

def text(x, y, s, size=17, color=INK2, bold=False, anchor="la"):
    g.text((x * S, y * S), s, font=font(size, bold), fill=color, anchor=anchor)

def line(pts, color, width=1.0):
    g.line([(x * S, y * S) for x, y in pts], fill=color, width=max(1, round(width * S)), joint="curve")

def dot(x, y, r, fill=None, outline=None, width=2.0):
    g.ellipse([(x - r) * S, (y - r) * S, (x + r) * S, (y + r) * S],
              fill=fill, outline=outline, width=round(width * S))

def box(x0, y0, x1, y1, fill=None, outline=None):
    g.rectangle([x0 * S, y0 * S, x1 * S, y1 * S], fill=fill, outline=outline, width=S)

PW = W - LEFT - RIGHT
y = 30
text(LEFT, y, "How staralign finds where a video belongs in a long recording", 30, INK, True)
text(LEFT, y + 46, f"Real values from one synthetic test clip (a.mp4) against a "
     f"{d['reclen']/60:.0f}-minute recording. Panels 1-4 and 6 show {span:.0f} seconds.")
dot(LEFT + 8, y + 88, 7, fill=BLUE);    text(LEFT + 24, y + 78, "camera (sound in the video)", 17, INK)
dot(LEFT + 338, y + 88, 7, fill=ORANGE); text(LEFT + 354, y + 78, "recorder (the good audio)", 17, INK)
y += 130

def step(n, title, note):
    global y
    text(LEFT, y, f"{n}. {title}", 23, INK, True)
    text(LEFT, y + 34, note)
    y += 70

def xt(t, total=span):
    return LEFT + PW * t / total

def time_axis(base, total=span, ticks=6):
    line([(LEFT, base), (LEFT + PW, base)], GRID)
    for i in range(ticks + 1):
        text(xt(total * i / ticks, total), base + 6, f"{total*i/ticks:g} s", 14, anchor="ma")

# 1 ---- waveforms
step(1, "The sound", "The same moment heard by both. The camera's copy is quieter, muffled and has noise.")
for data, color, name in ((cam, BLUE, "camera"), (rec, ORANGE, "recorder")):
    w = data["wave"]
    peak = max(map(abs, w)) or 1
    mid = y + 45
    for px in range(PW):
        seg = w[px * len(w) // PW:(px + 1) * len(w) // PW] or [0]
        line([(LEFT + px, mid - 42 * max(seg) / peak), (LEFT + px, mid - 42 * min(seg) / peak + 0.6)], color)
    text(LEFT - 12, mid, name, 15, anchor="rm")
    y += 96
time_axis(y)
y += 55

def freq_axis(top, h):
    for hz in (0, 1000, 2000, 3000, 4000):
        yy = top + h - h * hz / 4000
        text(LEFT - 12, yy, f"{hz//1000} kHz", 14, anchor="rm")

# 2 ---- spectrogram
step(2, "Spectrogram", "The camera sound, cut into 128 ms slices, one every 16 ms; an FFT shows which pitches are loud in each (darker = louder).")
spec = cam["spec"]
hi = max(max(c) for c in spec)
lo = hi - 13
ramp = [(255, 255, 255), (37, 125, 224), (8, 35, 70)]
def shade(v):
    a = min(1, max(0, (v - lo) / (hi - lo))) * 2
    i = min(1, int(a))
    return tuple(int(p + (q - p) * (a - i)) for p, q in zip(ramp[i], ramp[i + 1]))
pic = Image.new("RGB", (len(spec), 512))
px = pic.load()
for t, col in enumerate(spec):
    for k, v in enumerate(col):
        px[t, 511 - k] = shade(v)
H = 260
img.paste(pic.resize((PW * S, H * S), Image.BILINEAR), (LEFT * S, y * S))
freq_axis(y, H)
y += H
time_axis(y)
y += 55

def fy(top, h, k):
    return top + h - h * k * BINHZ / 4000

# 3 ---- stars
step(3, "Stars", "Keep only the points louder than everything around them. All the rest of the sound is thrown away.")
H = 150
for data, color, name in ((cam, BLUE, "camera"), (rec, ORANGE, "recorder")):
    box(LEFT, y, LEFT + PW, y + H, outline=GRID)
    for t, k in data["peaks"]:
        dot(xt(t), fy(y, H, k), 3.6, fill=color)
    text(LEFT - 12, y + H / 2, name, 15, anchor="rm")
    y += H + 14
time_axis(y)
y += 55

# 4 ---- constellations
step(4, "Constellations", "Join each star to the next few. A pair (pitch 1, pitch 2, time between) is a fingerprint that can be looked up.")
H, zoom = 270, 1.2
box(LEFT, y, LEFT + PW, y + H, outline=GRID)
pk = [(t, k) for t, k in cam["peaks"] if t < zoom]
def targets(i):
    out = []
    for t, k in pk[i + 1:]:
        dt = round((t - pk[i][0]) / FRAME)
        if dt > 63 or len(out) == 6:
            break
        if dt and abs(k - pk[i][1]) <= 64:
            out.append((t, k))
    return out
pos = lambda p: (xt(p[0], zoom), fy(y, H, p[1]))
for i in range(len(pk)):
    for q in targets(i):
        line([pos(pk[i]), pos(q)], "#dcdcdc")
# highlight the first early, low-pitched star that has a full set of partners
best = next((i for i in range(len(pk)) if pk[i][0] > 0.12 and len(targets(i)) >= 4), 0)
for q in targets(best):
    line([pos(pk[best]), pos(q)], BLUE, 2.2)
for p in pk:
    dot(*pos(p), 4.5, fill=BLUE)
dot(*pos(pk[best]), 9, outline=INK)
freq_axis(y, H)
q = targets(best)[-1]
(t1, k1), (t2, k2) = pk[best], q
label = (f"one fingerprint:  {k1*BINHZ:.0f} Hz  +  {k2*BINHZ:.0f} Hz,  {(t2-t1)*1000:.0f} ms apart")
tw = g.textlength(label, font=font(17, True)) / S
box(LEFT + PW - tw - 34, y + 10, LEFT + PW - 10, y + 46, fill=BG, outline=GRID)
text(LEFT + PW - 22, y + 19, label, 17, INK, True, "ra")
dot(*pos(q), 9, outline=INK)
y += H
time_axis(y, zoom)
y += 55

# 5 ---- voting
step(5, "Vote", "Every fingerprint found in both files votes: \"then the video starts HERE\". Chance matches scatter, true ones pile up.")
H, total = 230, d["reclen"]
cols = [0] * (PW + 1)
for t, n in d["votehist"]:
    if 0 <= t <= total:
        i = int(PW * t / total)
        cols[i] = max(cols[i], n)
top = max(cols)
for i, n in enumerate(cols):
    if n:
        line([(LEFT + i, y + H), (LEFT + i, y + H - max(1.5, (H - 20) * n / top))], INK, 1.4 if n == top else 1)
sx = LEFT + PW * off / total
text(sx + 14, y + 16, f"starts at {off:.2f} s", 20, INK, True)
text(sx + 14, y + 46, f"{d['votes']} votes (within 1 step), next best place: {d['next']}", 16)
text(LEFT - 12, y + H / 2, "votes", 15, anchor="rm")
y += H
line([(LEFT, y), (LEFT + PW, y)], GRID)
for s in range(0, int(total) + 1, 60):
    text(LEFT + PW * s / total, y + 6, f"{s//60}:00", 14, anchor="ma")
text(LEFT + PW / 2, y + 30, "position in the recording", 14, anchor="ma")
y += 75

# 6 ---- overlay
step(6, "Line them up", "Slide the recorder by that amount and lay one sky on the other. A blue dot inside an orange ring is a shared star.")
H = 260
box(LEFT, y, LEFT + PW, y + H, outline=GRID)
for t, k in rec["peaks"]:
    dot(xt(t), fy(y, H, k), 7.5, outline=ORANGE)
shared = 0
for t, k in cam["peaks"]:
    dot(xt(t), fy(y, H, k), 3.6, fill=BLUE)
    shared += any(abs(t - u) <= 2 * FRAME + 1e-3 and abs(k - j) <= 1 for u, j in rec["peaks"])
freq_axis(y, H)
y += H
time_axis(y)
text(LEFT + PW, y + 30, f"{shared} of {len(cam['peaks'])} camera stars have a partner here", 16, INK, True, "ra")
y += 75

# 7 ---- fine tune
step(7, "Fine-tune", "Stars are only accurate to 16 ms. Comparing the raw waveforms around that spot pins it down far more closely.")
H = 210
xs = d["xcorr"]
top = max(v for _, v in xs)
pts = [(LEFT + PW * (ms + 50) / 100, y + H - (H - 30) * v / top) for ms, v in xs]
line(pts, INK, 1.6)
i = max(range(len(xs)), key=lambda i: xs[i][1])
dot(*pts[i], 6, fill=INK)
right = pts[i][0] < LEFT + PW * 0.65
text(pts[i][0] + (16 if right else -16), pts[i][1] - 6,
     f"best fit {xs[i][0]:+.2f} ms  ->  {d['coarse'] + xs[i][0]/1000:.4f} s", 18, INK, True,
     "la" if right else "ra")
text(LEFT - 12, y + H / 2, "likeness", 15, anchor="rm")
y += H
line([(LEFT, y), (LEFT + PW, y)], GRID)
for ms in range(-50, 51, 25):
    text(LEFT + PW * (ms + 50) / 100, y + 6, f"{ms:+d} ms", 14, anchor="ma")
y += 55
text(LEFT, y, f"Then each 5-second window of the video checks the answer ({d['agree']} of {d['active']} agreed), "
     "and ffmpeg copies the picture and attaches the recorder sound.", 17, INK)
y += 55

img.crop((0, 0, W * S, y * S)).resize((W, y), Image.LANCZOS).save(sys.argv[2])
print(W, y)
