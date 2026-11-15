#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 the io-qemu authors
"""Render an emulator frame folder (frames-index.tsv plus lcdc-panel PNGs) to an H.264 demo video.
Usage: render.py FRAMES_DIR OUT.mp4 [--fps 30] [--from-ms A] [--to-ms B] [--scale 2]
                 [--press-log LOG] [--label TEXT]
Read-only on FRAMES_DIR. Needs Pillow and ffmpeg."""
import argparse, os, subprocess, sys, tempfile, shutil, bisect
from PIL import Image, ImageDraw, ImageFont

W, H, GAP, BAR = 540, 280, 8, 14   # panel size, gap, overlay bar height (all multiplied by --scale)
EVENT_MS = 700

def read_index(d):
    """Per panel: sorted list of (virtual_ms, frame). Unterminated last line is ignored."""
    txt = open(os.path.join(d, "frames-index.tsv")).read()
    lines = txt.split("\n")[1:-1]
    per = ([], [])
    for r in lines:
        f = r.split("\t")
        if len(f) < 3: continue
        n, ms, cs = int(f[0]), int(f[1]), int(f[2])
        for p in (0, 1):
            if cs & (1 << p): per[p].append((ms, n))
    for p in per: p.sort()
    return per

def read_events(path, long_ms_default=1800):
    """[(ms, label)] from a press log v2 (virtual ns in column 1)."""
    rows, long_ms = [], long_ms_default
    for ln in open(path):
        ln = ln.rstrip("\n")
        if ln.startswith("# ours-input-log"):
            for tok in ln.split():
                if tok.startswith("long_ms="): long_ms = int(tok[8:])
            continue
        if not ln or ln.startswith("#"): continue
        f = ln.split("#")[0].split("\t")
        if len(f) < 4: continue
        rows.append((int(f[0]), f[2], f[3]))
    ev = []
    for i, (ns, kind, a) in enumerate(rows):
        ms = ns / 1e6
        if kind == "knob":
            ev.append((ms, "knob %+d" % (1 if int(a) > 0 else -1)))
        elif kind == "crown" and a == "d":
            up = next((r[0] for r in rows[i+1:] if r[1] == "crown" and r[2] == "u"), None)
            long_ = up is not None and (up - ns) / 1e6 >= long_ms * 0.9
            ev.append((ms, "crown long" if long_ else "crown press"))
    return ev

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("frames_dir"); ap.add_argument("out")
    ap.add_argument("--fps", type=float, default=30)
    ap.add_argument("--from-ms", type=float, default=0)
    ap.add_argument("--to-ms", type=float, default=None)
    ap.add_argument("--scale", type=int, default=2)
    ap.add_argument("--press-log"); ap.add_argument("--label", default="")
    a = ap.parse_args()
    per = read_index(a.frames_dir)
    last = max([p[-1][0] for p in per if p] or [0])
    to_ms = a.to_ms if a.to_ms is not None else last
    events = read_events(a.press_log) if a.press_log else []
    s = a.scale
    pw, ph = W * s, H * s
    gap = GAP * s
    ow = (2 * pw + gap + 1) // 2 * 2
    oh = (ph + BAR * s + 1) // 2 * 2
    try: font = ImageFont.load_default(size=max(14, 9 * s))
    except TypeError: font = ImageFont.load_default()
    times = [p[0] for p in per[0]], [p[0] for p in per[1]]
    cache_img = {}
    def panel(p, t):
        i = bisect.bisect_right(times[p], t) - 1
        if i < 0: return None
        n = per[p][i][1]
        if n not in cache_img[p]:
            im = Image.open(os.path.join(a.frames_dir, "lcdc-panel-%03d-p%d.png" % (n, p))).convert("L")
            if s != 1: im = im.resize((pw, ph), Image.NEAREST)
            cache_img[p] = {n: im}   # keep only the newest
        return n, cache_img[p][n]
    cache_img = [{}, {}]
    comp_cache = {}
    tmp = tempfile.mkdtemp(prefix="emu-render-")
    try:
        tmp_out = os.path.join(tmp, "o.mp4")
        cmd = ["ffmpeg", "-v", "error", "-y", "-fflags", "+bitexact", "-f", "rawvideo", "-pix_fmt", "rgb24",
               "-s", "%dx%d" % (ow, oh), "-r", repr(a.fps), "-i", "-", "-c:v", "libx264", "-pix_fmt", "yuv420p",
               "-crf", "18", "-preset", "medium", "-threads", "1", "-flags:v", "+bitexact", "-fflags", "+bitexact",
               "-map_metadata", "-1", "-movflags", "+faststart", tmp_out]
        ff = subprocess.Popen(cmd, stdin=subprocess.PIPE)
        nfr = int((to_ms - a.from_ms) / 1000.0 * a.fps) + 1
        for k in range(nfr):
            t = a.from_ms + k * 1000.0 / a.fps
            l, r = panel(0, t), panel(1, t)
            ev = [lab for ms, lab in events if ms <= t < ms + EVENT_MS]
            txt = "%.1f s" % (t / 1000.0)
            if a.label: txt = a.label + "  " + txt
            if ev: txt += "   " + " ".join(ev)
            key = (l[0] if l else 0, r[0] if r else 0, txt)
            if key not in comp_cache:
                comp_cache.clear()  # only the latest composite is reused
                im = Image.new("RGB", (ow, oh), (0, 0, 0))
                if l: im.paste(l[1].convert("RGB"), (0, BAR * s))
                if r: im.paste(r[1].convert("RGB"), (pw + gap, BAR * s))
                d = ImageDraw.Draw(im)
                d.text((4, 3), txt, fill=(255, 255, 0) if ev else (230, 230, 230), font=font)
                comp_cache[key] = im.tobytes()
            ff.stdin.write(comp_cache[key])
        ff.stdin.close()
        if ff.wait() != 0: sys.exit("ffmpeg failed")
        shutil.copyfile(tmp_out, a.out)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

if __name__ == "__main__":
    main()
