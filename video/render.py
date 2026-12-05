"""Render the VitalGuard demo video from a real on-target capture.

Inputs (video/build/): vg_snaps.txt + vg_events.txt (from vgdemo.sh on QNX),
say_<scene>.wav + durations.json (tts.ps1), selftest.txt (vg_selftest.sh).
Output: video/build/vitalguard_demo.mp4
"""
import json, os, re, subprocess, sys, wave
from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
B = os.path.join(HERE, "build")
W, H, FPS = 1920, 1080, 30
FONTS = "C:/Windows/Fonts/"
mono = lambda s: ImageFont.truetype(FONTS + "consola.ttf", s)
monob = lambda s: ImageFont.truetype(FONTS + "consolab.ttf", s)
sans = lambda s: ImageFont.truetype(FONTS + "segoeui.ttf", s)
sansb = lambda s: ImageFont.truetype(FONTS + "segoeuib.ttf", s)

BG = (14, 17, 22); PANEL = (22, 27, 34); EDGE = (48, 54, 61)
FG = (230, 237, 243); DIM = (139, 148, 158); GREEN = (63, 185, 80)
RED = (248, 81, 73); AMBER = (210, 153, 34); BLUE = (88, 166, 255); CYAN = (57, 197, 207)
PROMPT = "# "

scenes = json.load(open(os.path.join(HERE, "scenes.json")))
durs = json.load(open(os.path.join(B, "durations.json")))

# ---------- parse capture ----------
frames = {}
cur = None
for l in open(os.path.join(B, "vg_snaps.txt"), encoding="utf-8", errors="replace"):
    l = l.rstrip("\n")
    if l.startswith("@F "):
        p = l.split(); cur = int(p[1]); frames[cur] = {"_t": int(p[2])}
    elif cur is not None and ": " in l:
        k, v = l.split(": ", 1); frames[cur][k] = v.strip()
NF = max(frames)
PERIOD = (frames[NF]["_t"] - frames[1]["_t"]) / (NF - 1)

events = []   # (kind, idx, text)
for l in open(os.path.join(B, "vg_events.txt"), encoding="utf-8", errors="replace"):
    l = l.rstrip("\n")
    if l.startswith("@O "):
        events.append(("O", None, l[3:]))
    else:
        p = l.split(" ", 3)
        events.append((p[0][1], int(p[1]), p[3] if len(p) > 3 else ""))
scene_start = {e[2]: e[1] for e in events if e[0] == "S"}
order = [s["id"] for s in scenes if s["kind"] == "live"] + ["done"]

# pressure history per frame index
def num(s, default=0.0):
    m = re.search(r"-?\d+(\.\d+)?", s or "")
    return float(m.group(0)) if m else default

# ---------- timeline ----------
LAG = 0.5   # dashboard runs LAG s behind so typed commands appear first
timeline = []   # (scene, t0, dur)
t = 0.0
for s in scenes:
    sid = s["id"]
    if s["kind"] == "live":
        nxt = order[order.index(sid) + 1]
        cap = (scene_start[nxt] - scene_start[sid]) * PERIOD
        d = max(cap, durs[sid] + 0.4)
    else:
        d = durs[sid] + (1.2 if s["kind"] != "end" else 2.5)
    timeline.append((s, t, d)); t += d
TOTAL = t
print(f"period {PERIOD*1000:.0f} ms, {NF} frames, video {TOTAL:.1f}s")

# console: list of (video_time_cmd, cmd, [outputs]) per live scene
console_items = []
cur_scene = None
for kind, idx, text in events:
    if kind == "S":
        cur_scene = text
    elif kind == "C":
        console_items.append([cur_scene, idx, text, []])
    elif kind == "O" and console_items:
        console_items[-1][3].append(text)
scene_t0 = {s["id"]: t0 for s, t0, d in timeline}
for it in console_items:
    sid, idx = it[0], it[1]
    it.append(scene_t0[sid] + (idx - scene_start[sid]) * PERIOD)   # it[4] = video time

# ---------- drawing helpers ----------
def rrect(d, box, fill, outline=EDGE, r=14, width=2):
    d.rounded_rectangle(box, r, fill=fill, outline=outline, width=width)

def text(d, xy, s, f, fill=FG, anchor="la"):
    d.text(xy, s, font=f, fill=fill, anchor=anchor)

def wrap(s, f, maxw, d):
    words, lines, line = s.split(), [], ""
    for w_ in words:
        cand = (line + " " + w_).strip()
        if d.textlength(cand, font=f) <= maxw: line = cand
        else: lines.append(line); line = w_
    if line: lines.append(line)
    return lines

def caption_for(sid, local_t):
    """Subtitle: split narration into sentence chunks timed by length."""
    s = next(x for x in scenes if x["id"] == sid)
    parts = [p.strip() for p in re.split(r"(?<=[.!?])\s+", s["say"]) if p.strip()]
    tot = sum(len(p) for p in parts); acc = 0.0; D = durs[sid]
    for p in parts:
        acc += len(p) / tot * D
        if local_t <= acc: return p
    return parts[-1]

F_CAP = sans(34); F_SMALL = sans(24); F_LBL = mono(26); F_VAL = monob(30)
F_BIG = sansb(64); F_CON = mono(26); F_HDR = sansb(28)

def draw_caption(d, s):
    if not s: return
    lines = wrap(s, F_CAP, 1500, d)
    h = 50 * len(lines) + 24
    y0 = H - 18 - h
    d.rounded_rectangle((W/2 - 800, y0, W/2 + 800, H - 18), 12, fill=(0, 0, 0))
    for i, ln in enumerate(lines):
        text(d, (W/2, y0 + 14 + i*50), ln, F_CAP, FG, "ma")

# ---------- cards ----------
def card_title(local_t):
    im = Image.new("RGB", (W, H), BG); d = ImageDraw.Draw(im)
    text(d, (W/2, 330), "VitalGuard", sansb(120), FG, "ma")
    text(d, (W/2, 490), "A fault-tolerant infusion pump controller on QNX 8.0", sans(48), DIM, "ma")
    text(d, (W/2, 600), "Sagar Rana", sansb(40), BLUE, "ma")
    text(d, (W/2, 660), "QNX Global Hackathon  ·  Robotics & Medical", sans(30), DIM, "ma")
    draw_caption(d, caption_for("title", local_t)); return im

def box(d, x, y, w, h, title, sub, col):
    rrect(d, (x, y, x+w, y+h), PANEL, col, 16, 3)
    text(d, (x + w/2, y + 26), title, sansb(36), FG, "ma")
    for i, ln in enumerate(sub):
        text(d, (x + w/2, y + 82 + i*36), ln, sans(26), DIM, "ma")

def arrow(d, a, b, label, col=DIM, lab_off=(10, -30)):
    d.line([a, b], fill=col, width=4)
    import math
    ang = math.atan2(b[1]-a[1], b[0]-a[0])
    for s_ in (-0.45, 0.45):
        d.line([b, (b[0] - 22*math.cos(ang+s_), b[1] - 22*math.sin(ang+s_))], fill=col, width=4)
    mx, my = (a[0]+b[0])/2 + lab_off[0], (a[1]+b[1])/2 + lab_off[1]
    text(d, (mx, my), label, sans(24), col)

def card_arch(local_t):
    im = Image.new("RGB", (W, H), BG); d = ImageDraw.Draw(im)
    text(d, (W/2, 50), "Four isolated processes on the QNX Neutrino 8.0 microkernel", sansb(42), FG, "ma")
    box(d, 710, 160, 500, 150, "vg_sup", ["safety supervisor · priority 62", "spawns, watches, restarts"], RED)
    box(d, 130, 480, 520, 160, "vg_ctrl", ["1 kHz control loop · priority 60", "dosing + all safety checks"], GREEN)
    box(d, 1270, 480, 520, 160, "vg_plant", ["motor, sensors, clamp", "own 20 ms interlock"], AMBER)
    box(d, 700, 690, 520, 150, "vg_pumpd", ["resource manager", "/dev/vitalguard/status, ctl"], BLUE)
    arrow(d, (760, 310), (480, 480), "heartbeat watchdog (pulses)", RED, (-330, -20))
    arrow(d, (1160, 310), (1440, 480), "safe-stop on any fault", RED, (20, -20))
    arrow(d, (650, 560), (1270, 560), "MsgSend: actuate + sample (priority inherited)", DIM, (-260, -40))
    arrow(d, (820, 690), (520, 640), "commands (mailbox)", BLUE, (-300, 0))
    text(d, (W/2, 108), "Running on QNX 8.0.0 in QEMU (x86_64), built with qcc from SDP 8.0", sans(26), DIM, "ma")
    draw_caption(d, caption_for("arch", local_t)); return im

selftest = open(os.path.join(B, os.environ.get("SELFTEST", "selftest.txt")), encoding="utf-8", errors="replace").read().splitlines() \
    if os.path.exists(os.path.join(B, os.environ.get("SELFTEST", "selftest.txt"))) else []

def card_end(local_t):
    im = Image.new("RGB", (W, H), BG); d = ImageDraw.Draw(im)
    text(d, (W/2, 70), "On-target self-test (QNX 8.0.0, QEMU)", sansb(44), FG, "ma")
    rrect(d, (260, 150, W - 260, 690), PANEL)
    tail = [l for l in selftest if l.strip() and "cannot execute" not in l][-12:]
    for i, ln in enumerate(tail):
        col = GREEN if "PASS" in ln or "passed" in ln.lower() else (RED if "FAIL" in ln else FG)
        text(d, (290, 175 + i*41), ln[:88], F_CON, col)
    text(d, (W/2, 730), "github.com/sagarrana217/vitalguard", sansb(44), BLUE, "ma")
    text(d, (W/2, 795), "MIT license  ·  Sagar Rana", sans(30), DIM, "ma")
    draw_caption(d, caption_for("end", local_t)); return im

# ---------- live dashboard ----------
STATE_COL = {"RUNNING": GREEN, "IDLE": DIM, "PAUSED": AMBER, "ALARM": RED, "KVO": CYAN}

def kv(d, x, y, k, v, col=FG):
    text(d, (x, y), k, F_LBL, DIM); text(d, (x + 330, y - 2), v, F_VAL, col)

def dash(local_t, sid, vt):
    i0 = scene_start[sid]
    fi = int(round(i0 + max(0.0, local_t - LAG) / PERIOD))
    fi = max(1, min(NF, fi)); f = frames[fi]
    im = Image.new("RGB", (W, H), BG); d = ImageDraw.Draw(im)
    # header
    text(d, (40, 22), "VitalGuard", sansb(34), FG)
    text(d, (250, 30), "live on QNX Neutrino 8.0.0 · QEMU x86_64 · ssh root@vitalguard", sans(26), DIM)
    # left panel: pump
    rrect(d, (30, 80, 1010, 690), PANEL)
    st = f.get("state", "?"); col = STATE_COL.get(st, FG)
    d.rounded_rectangle((60, 105, 420, 185), 12, fill=col)
    text(d, (240, 145), st, sansb(52), (10, 10, 10) if st != "IDLE" else FG, "mm")
    al = f.get("alarms", "none")
    text(d, (450, 110), "alarms", F_LBL, DIM)
    text(d, (450, 140), al, F_VAL, RED if al != "none" else GREEN)
    y = 215
    kv(d, 60, y, "drug", f.get("drug", "-")); y += 46
    kv(d, 60, y, "rate", f.get("rate_ml_h", "0") + " mL/h"); y += 46
    kv(d, 60, y, "delivered", f.get("delivered_ml", "0") + " mL"); y += 46
    mech = f.get("mechanism", "normal").strip()
    kv(d, 60, y, "mechanism", mech, RED if "SAFE" in mech else (AMBER if "[" in mech else GREEN)); y += 46
    pr = num(f.get("pressure_mmhg"))
    kv(d, 60, y, "line pressure", f"{pr:6.1f} mmHg", RED if pr > 20 else FG); y += 56
    # pressure trend
    gx0, gy0, gx1, gy1 = 60, y, 980, 670
    d.rectangle((gx0, gy0, gx1, gy1), outline=EDGE, width=2)
    text(d, (gx0 + 10, gy0 + 6), "pressure trend (last 25 s)", sans(22), DIM)
    hist = [num(frames[j].get("pressure_mmhg")) for j in range(max(1, fi - 120), fi + 1)]
    top = max(40.0, max(hist) * 1.15)
    pts = [(gx0 + (k / 120) * (gx1 - gx0), gy1 - 8 - (v / top) * (gy1 - gy0 - 40)) for k, v in enumerate(hist)]
    if len(pts) > 1: d.line(pts, fill=CYAN, width=3)
    # right panel: real-time + supervisor
    rrect(d, (1040, 80, 1890, 690), PANEL)
    text(d, (1070, 100), "real-time loop", F_HDR, FG)
    jit = f.get("jitter_us", "")
    m = re.match(r"avg ([\d.]+) p99<=(\d+) max ([\d.]+)", jit)
    y = 150
    def kv2(k, v, c=FG):
        nonlocal y
        text(d, (1070, y), k, F_LBL, DIM); text(d, (1360, y - 2), v, F_VAL, c); y += 44
    kv2("rate", f.get("loop_hz", "?") + " Hz @ prio " + f.get("rt_priority", "?"))
    if m:
        kv2("jitter avg", f"{float(m.group(1)):.1f} us", GREEN)
        kv2("jitter p99", f"<= {m.group(2)} us")
    kv2("late cycles", f"{f.get('overruns', '?')} / {f.get('cycles', '?')}")
    y += 14; text(d, (1070, y), "safety supervisor", F_HDR, FG); y += 50
    kv2("watchdog", f.get("watchdog_ms", "?") + " ms")
    kv2("restarts", f.get("restarts", ""))
    lf = f.get("last_fault")
    if lf:
        kv2("last fault", lf, AMBER)
        if f.get("fault_detect_to_safe_us") and "UI" not in lf:
            kv2("detect->safe", f.get("fault_detect_to_safe_us") + " us", GREEN)
        if f.get("fault_detect_to_ctrl_online_us"):
            kv2("back online", f"{num(f.get('fault_detect_to_ctrl_online_us'))/1000:.1f} ms", GREEN)
    else:
        kv2("last fault", "none", GREEN)
    if sid == "hog":
        hog_t0 = next(it[4] for it in console_items if it[2].startswith("vg_hog"))
        if hog_t0 + 0.5 <= vt <= hog_t0 + 8.5:
            d.rounded_rectangle((1070, 600, 1860, 665), 10, fill=(90, 30, 30))
            text(d, (1090, 615), "load: busy loop on every CPU at FIFO 40", F_LBL, FG)
    # console
    rrect(d, (30, 700, 1890, 935), (8, 10, 14))
    lines = []
    for it in console_items:
        tc = it[4]
        if tc > vt: break
        typed = it[2]
        n = int(len(typed) * min(1.0, (vt - tc) / 0.45))
        lines.append((PROMPT + typed[:n] + ("_" if n < len(typed) else ""), FG))
        if vt >= tc + 0.5:
            for o in it[3]: lines.append((o, (255, 166, 87) if o.startswith("REJECTED") else (140, 220, 140)))
    if not lines or vt > (console_items[-1][4] if console_items else 0) + 0.5:
        pass
    lines = lines[-5:]
    for i, (s, c) in enumerate(lines):
        text(d, (55, 715 + i * 42), s[:118], F_CON, c)
    draw_caption(d, caption_for(sid, local_t))
    return im

# ---------- render video ----------
def frame_at(vt):
    for s, t0, dd in timeline:
        if t0 <= vt < t0 + dd:
            lt = vt - t0
            if s["kind"] == "card": return card_title(lt)
            if s["kind"] == "arch": return card_arch(lt)
            if s["kind"] == "end": return card_end(lt)
            return dash(lt, s["id"], vt)
    return card_end(TOTAL - timeline[-1][1])

if os.environ.get("STILLS"):
    for ts in os.environ["STILLS"].split(","):
        frame_at(float(ts)).save(os.path.join(B, f"still_{ts}.png"))
    for s, t0, dd in timeline: print(f"  {s['id']:8s} {t0:6.1f}s  +{dd:.1f}s")
    sys.exit(0)

# audio track
aw =os.path.join(B, "narration.wav")
with wave.open(os.path.join(B, "say_title.wav")) as w0:
    params = w0.getparams()
rate = params.framerate; sw = params.sampwidth
buf = bytearray(int((TOTAL + 0.5) * rate) * sw)
for s, t0, dd in timeline:
    with wave.open(os.path.join(B, f"say_{s['id']}.wav")) as wi:
        data = wi.readframes(wi.getnframes())
    off = int((t0 + 0.3) * rate) * sw
    buf[off:off + len(data)] = data
with wave.open(aw, "wb") as wo:
    wo.setparams(params); wo.writeframes(bytes(buf))

out = os.path.join(B, "vitalguard_demo.mp4")
cmd = ["ffmpeg", "-y", "-loglevel", "error", "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{W}x{H}",
       "-r", str(FPS), "-i", "-", "-i", aw, "-c:v", "libx264", "-preset", "medium", "-crf", "20",
       "-pix_fmt", "yuv420p", "-c:a", "aac", "-b:a", "128k", "-shortest", "-movflags", "+faststart", out]
p = subprocess.Popen(cmd, stdin=subprocess.PIPE)
nfr = int(TOTAL * FPS)
last_key, last_bytes = None, None
for n in range(nfr):
    vt = n / FPS
    im = frame_at(vt)
    p.stdin.write(im.tobytes())
    if n % 300 == 0: print(f"  {vt:6.1f}s / {TOTAL:.1f}s", flush=True)
p.stdin.close(); p.wait()
print("wrote", out)
if len(sys.argv) > 1:   # still frames for review
    for ts in sys.argv[1:]:
        frame_at(float(ts)).save(os.path.join(B, f"still_{ts}.png"))
