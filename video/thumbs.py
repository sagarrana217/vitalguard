"""Make the YouTube thumbnail, the Devpost thumbnail and a features card.

Uses real dashboard frames from build/still_*.png (rendered from the live QNX capture).
Outputs to video/build/: yt_thumbnail.jpg (1280x720), devpost_thumb.jpg (1500x1000),
features_card.jpg (1500x1000).
"""
import math, os
from PIL import Image, ImageDraw, ImageFilter, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
B = os.path.join(HERE, "build")
FD = "C:/Windows/Fonts/"
def F(name, size): return ImageFont.truetype(FD + name, size)
SANS, SANSB, BLACK, MONOB = "segoeui.ttf", "segoeuib.ttf", "seguibl.ttf", "consolab.ttf"
if not os.path.exists(FD + BLACK): BLACK = SANSB

NAVY0, NAVY1 = (7, 12, 24), (16, 30, 56)
WHITE = (255, 255, 255); INK = (15, 23, 42); DIM = (71, 85, 105); CYAN = (13, 148, 136)
RED = (220, 38, 38); GREEN = (22, 163, 74); AMBER = (217, 119, 6); BLUE = (37, 99, 235)
CARD = (248, 250, 252); LINE = (226, 232, 240)
S = 2  # supersample factor


def background(w, h):
    im = Image.new("RGB", (w, h), WHITE)
    grid = Image.new("RGBA", (w, h), (0, 0, 0, 0)); g = ImageDraw.Draw(grid)
    step = 48 * S
    for x in range(0, w, step): g.line([(x, 0), (x, h)], fill=(148, 163, 184, 28), width=S)
    for y in range(0, h, step): g.line([(0, y), (w, y)], fill=(148, 163, 184, 28), width=S)
    im.paste(grid, (0, 0), grid)
    return im


def ecg(d, x0, x1, y, amp, col, width):
    """Heartbeat trace that flatlines (pump stopped safely) at the end."""
    pts, x = [], x0
    beat = [(0, 0), (10, 0), (16, -0.12), (22, 0), (30, 0), (34, 0.18), (38, -1.0), (43, 0.45), (48, 0), (60, -0.2), (70, 0), (90, 0)]
    period = 90 * S * 2.2
    stop = x0 + period * math.floor((x1 - x0) * 0.72 / period)
    while x < stop:
        for bx, by in beat:
            px = x + bx / 90 * period
            if px > stop: break
            pts.append((px, y + by * amp))
        x += period
    pts.append((pts[-1][0], y)); pts.append((x1, y))
    d.line(pts, fill=col, width=width, joint="curve")


def glow_text(im, xy, text, font, fill, glow, radius=18, anchor="la"):
    # white theme: no glow, plain crisp text
    ImageDraw.Draw(im).text(xy, text, font=font, fill=fill, anchor=anchor)


def shield(d, cx, cy, r, col):
    pts = [(cx, cy - r), (cx + r * 0.85, cy - r * 0.6), (cx + r * 0.8, cy + r * 0.15),
           (cx, cy + r), (cx - r * 0.8, cy + r * 0.15), (cx - r * 0.85, cy - r * 0.6)]
    d.polygon(pts, fill=(240, 253, 250), outline=col, width=6 * S // 2)
    w = r * 0.55   # heartbeat inside the shield
    d.line([(cx - w, cy), (cx - w * 0.35, cy), (cx - w * 0.15, cy - r * 0.35), (cx + w * 0.1, cy + r * 0.3),
            (cx + w * 0.3, cy), (cx + w, cy)], fill=col, width=5 * S // 2, joint="curve")


def chip(d, x, y, text, font, col, pad=18):
    tw = d.textlength(text, font=font) + 10 * S
    h = font.size + pad * 1.2
    d.rounded_rectangle((x, y, x + tw + pad * 2, y + h), radius=h / 2, fill=CARD, outline=col, width=2 * S)
    d.ellipse((x + pad * 0.6, y + h / 2 - 5 * S, x + pad * 0.6 + 10 * S, y + h / 2 + 5 * S), fill=col)
    d.text((x + pad + 16 * S, y + h / 2), text, font=font, fill=INK, anchor="lm")
    return x + tw + pad * 2 + 14 * S


def screenshot(path, box, size, angle=0):
    shot = Image.open(path).convert("RGB").crop(box)
    shot = shot.resize(size, Image.LANCZOS)
    m = Image.new("L", size, 0)
    ImageDraw.Draw(m).rounded_rectangle((0, 0, size[0] - 1, size[1] - 1), 18 * S, fill=255)
    rgba = shot.convert("RGBA"); rgba.putalpha(m)
    border = Image.new("RGBA", size, (0, 0, 0, 0))
    ImageDraw.Draw(border).rounded_rectangle((0, 0, size[0] - 1, size[1] - 1), 18 * S, outline=(90, 120, 160, 255), width=3 * S)
    rgba.alpha_composite(border)
    if angle: rgba = rgba.rotate(angle, resample=Image.BICUBIC, expand=True)
    shadow = Image.new("RGBA", (rgba.size[0] + 80 * S, rgba.size[1] + 80 * S), (0, 0, 0, 0))
    shadow.paste((15, 23, 42, 90), (40 * S, 52 * S), rgba.split()[3])
    shadow = shadow.filter(ImageFilter.GaussianBlur(22 * S))
    return rgba, shadow


def place(im, rgba, shadow, x, y):
    im.paste(shadow, (x - 40 * S, y - 40 * S), shadow)
    im.paste(rgba, (x, y), rgba)


def finish(im, w, h, name, q=92):
    out = im.resize((w, h), Image.LANCZOS)
    p = os.path.join(B, name); out.save(p, quality=q, optimize=True)
    print(name, out.size, os.path.getsize(p) // 1024, "KB")


# ---------------- YouTube thumbnail 1280x720 ----------------
def youtube():
    W, H = 1280 * S, 720 * S
    im = background(W, H); d = ImageDraw.Draw(im)
    ecg(d, 0, W, int(H * 0.955), 22 * S, (45, 212, 191, 255), 3 * S)
    # dashboard screenshot on the right (crash moment, ALARM + supervisor)
    shot, sh = screenshot(os.path.join(B, "still_64.png"), (30, 80, 1890, 690), (int(560 * S), int(184 * S)), angle=0)
    place(im, shot, sh, int(690 * S), int(420 * S))
    d = ImageDraw.Draw(im)
    shield(d, 92 * S, 104 * S, 52 * S, CYAN)
    glow_text(im, (160 * S, 52 * S), "VitalGuard", F(BLACK, 108 * S), INK, (191, 219, 254), 24 * S)
    d = ImageDraw.Draw(im)
    d.text((166 * S, 182 * S), "Fault-tolerant infusion pump on QNX 8.0", font=F(SANSB, 38 * S), fill=DIM)
    # headline
    glow_text(im, (52 * S, 262 * S), "CRASH", F(BLACK, 120 * S), RED, (254, 202, 202), 26 * S)
    d = ImageDraw.Draw(im)
    cw = d.textlength("CRASH", font=F(BLACK, 120 * S))
    d.text((52 * S + cw + 26 * S, 300 * S), "→", font=F(SANSB, 92 * S), fill=INK)
    glow_text(im, (52 * S + cw + 130 * S, 262 * S), "SAFE", F(BLACK, 120 * S), GREEN, (187, 247, 208), 26 * S)
    d = ImageDraw.Draw(im)
    d.text((58 * S, 410 * S), "in 10 µs", font=F(BLACK, 76 * S), fill=INK)
    d.text((60 * S, 510 * S), "dose count exact · back in 48 ms", font=F(SANSB, 30 * S), fill=DIM)
    # QNX badge
    bf = F(SANSB, 26 * S); t = "QNX NEUTRINO 8.0 · LIVE DEMO"
    tw = d.textlength(t, font=bf)
    d.rounded_rectangle((W - tw - 90 * S, 34 * S, W - 40 * S, 86 * S), 26 * S, fill=(200, 30, 45))
    d.text((W - 65 * S - tw / 2 - 0, 60 * S), t, font=bf, fill=WHITE, anchor="mm")
    # chips
    cf = F(SANSB, 24 * S); x = 52 * S; y = 618 * S
    for t, c in [("1 kHz real-time loop", CYAN), ("20 ms watchdog", AMBER), ("59/59 on-target tests", GREEN)]:
        x = chip(d, x, y, t, cf, c)
    finish(im, 1280, 720, "yt_thumbnail.jpg")


# ---------------- Devpost thumbnail 1500x1000 (3:2) ----------------
def devpost():
    W, H = 1500 * S, 1000 * S
    im = background(W, H); d = ImageDraw.Draw(im)
    ecg(d, 0, W, int(H * 0.93), 40 * S, CYAN, 4 * S)
    shield(d, 120 * S, 130 * S, 62 * S, CYAN)
    glow_text(im, (205 * S, 66 * S), "VitalGuard", F(BLACK, 124 * S), INK, (191, 219, 254), 26 * S)
    d = ImageDraw.Draw(im)
    d.text((212 * S, 212 * S), "Keeps the patient safe when the software fails", font=F(SANSB, 40 * S), fill=DIM)
    shot, sh = screenshot(os.path.join(B, "still_64.png"), (30, 80, 1890, 935), (int(1000 * S), int(458 * S)))
    place(im, shot, sh, int(70 * S), int(320 * S))
    d = ImageDraw.Draw(im)
    # stat column on the right
    stats = [("10 µs", "crash → pump safe", GREEN), ("20 ms", "hang watchdog", AMBER),
             ("1 kHz", "real-time loop", CYAN), ("59/59", "tests on QNX 8.0", BLUE)]
    y = 318 * S
    for big, small, c in stats:
        d.rounded_rectangle((1110 * S, y, 1440 * S, y + 102 * S), 16 * S, fill=CARD, outline=c, width=2 * S)
        d.text((1135 * S, y + 10 * S), big, font=F(BLACK, 50 * S), fill=c)
        d.text((1137 * S, y + 68 * S), small, font=F(SANSB, 22 * S), fill=INK)
        y += 116 * S
    bf = F(SANSB, 26 * S); t = "QNX NEUTRINO 8.0"
    tw = d.textlength(t, font=bf)
    d.rounded_rectangle((W - tw - 100 * S, 40 * S, W - 46 * S, 92 * S), 26 * S, fill=(200, 30, 45))
    d.text((W - 73 * S - tw / 2, 66 * S), t, font=bf, fill=WHITE, anchor="mm")
    finish(im, 1500, 1000, "devpost_thumb.jpg")


# ---------------- Features card 1500x1000 ----------------
def features():
    W, H = 1500 * S, 1000 * S
    im = background(W, H); d = ImageDraw.Draw(im)
    glow_text(im, (W / 2, 52 * S), "What VitalGuard does", F(BLACK, 72 * S), INK, (191, 219, 254), 22 * S, anchor="ma")
    d = ImageDraw.Draw(im)
    d.text((W / 2, 150 * S), "Measured live on QNX Neutrino 8.0 (QEMU x86_64)", font=F(SANS, 30 * S), fill=DIM, anchor="ma")
    cards = [
        ("Crash recovery", "Null-pointer crash in the controller: pump latched safe in 10 µs, controller back in 48 ms with the exact dose count.", RED),
        ("Hang watchdog", "Infinite loop at real-time priority? The priority-62 supervisor's 20 ms heartbeat watchdog catches it.", AMBER),
        ("Isolated UI", "Kill the UI resource manager and the infusion keeps running. The supervisor restarts it.", BLUE),
        ("Occlusion detection", "Flow-scaled pressure-slope check catches a blocked line in ~2 s, then backs off so there's no bolus.", CYAN),
        ("Hard real-time loop", "1 kHz SCHED_FIFO control loop on timer pulses. ~32 µs average jitter, even with every CPU flooded.", GREEN),
        ("Pump as a file", "/dev/vitalguard/status and /ctl: drive it with cat, echo or devctl(). Drug library with hard/soft limits.", (147, 51, 234)),
    ]
    cw, ch, gx, gy = 440 * S, 300 * S, 40 * S, 40 * S
    x0 = (W - (3 * cw + 2 * gx)) / 2; y0 = 235 * S
    tf, bf = F(SANSB, 36 * S), F(SANS, 28 * S)
    for i, (title, body, c) in enumerate(cards):
        x = x0 + (i % 3) * (cw + gx); y = y0 + (i // 3) * (ch + gy)
        d.rounded_rectangle((x, y, x + cw, y + ch), 22 * S, fill=CARD, outline=LINE, width=2 * S)
        d.rounded_rectangle((x, y, x + cw, y + 10 * S), 5 * S, fill=c)
        d.ellipse((x + 28 * S, y + 42 * S, x + 52 * S, y + 66 * S), fill=c)
        d.text((x + 66 * S, y + 54 * S), title, font=tf, fill=INK, anchor="lm")
        words, line, ly = body.split(), "", y + 100 * S
        for w_ in words:
            cand = (line + " " + w_).strip()
            if d.textlength(cand, font=bf) > cw - 56 * S:
                d.text((x + 28 * S, ly), line, font=bf, fill=(51, 65, 85)); ly += 40 * S; line = w_
            else: line = cand
        d.text((x + 28 * S, ly), line, font=bf, fill=(51, 65, 85))
    d.text((W / 2, H - 60 * S), "Built with qcc (SDP 8.0) · message passing · pulses · resource manager · slog2   |   github.com/sagarrana217/vitalguard",
           font=F(SANS, 24 * S), fill=DIM, anchor="ma")
    finish(im, 1500, 1000, "features_card.jpg")


youtube(); devpost(); features()
