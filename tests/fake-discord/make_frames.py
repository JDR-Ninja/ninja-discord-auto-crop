"""Fake Discord call-window generator for live OBS tests.

Writes one PNG per scenario plus ground-truth tile rectangles (truth.json), so a
test harness can show the image as an OBS Image source in place of a real Discord
window capture and compare the plugin's crops against the known tile positions.

Stdlib only (plus ffmpeg on PATH for PPM -> PNG). Usage:
    python -I make_frames.py <output-dir>

Visual model, matching tests/discord-frame-test.cpp and docs/TECHNICAL.md §5:
  * pure-black letterbox around the window content (optional),
  * a title bar and a bottom control bar,
  * a call area that is a slightly lighter black than the letterbox,
  * 16:9 tiles with ~8 px gaps, rounded corners, a green speaker ring on one,
  * webcam tiles with structure on both axes + grain, camera-off tiles with an avatar.
"""

import json
import math
import os
import subprocess
import sys

LETTERBOX = (0, 0, 0)
CALL_AREA = (14, 14, 16)
TITLE_BAR = (30, 31, 34)
CONTROL_BAR = (24, 25, 28)
SPEAKER_RING = (35, 165, 90)
GAP = 8
RADIUS = 8


class Image:
    def __init__(self, w, h, color):
        self.w, self.h = w, h
        self.rows = [bytearray(bytes(color) * w) for _ in range(h)]

    def fill(self, x0, y0, x1, y1, color):
        x0, y0 = max(0, x0), max(0, y0)
        x1, y1 = min(self.w, x1), min(self.h, y1)
        if x1 <= x0:
            return
        chunk = bytes(color) * (x1 - x0)
        for y in range(y0, y1):
            self.rows[y][x0 * 3 : x1 * 3] = chunk

    def set(self, x, y, color):
        if 0 <= x < self.w and 0 <= y < self.h:
            self.rows[y][x * 3 : x * 3 + 3] = bytes(color)

    def save_png(self, path):
        ppm = path[:-4] + ".ppm"
        with open(ppm, "wb") as f:
            f.write(b"P6 %d %d 255\n" % (self.w, self.h))
            for row in self.rows:
                f.write(row)
        subprocess.run(["ffmpeg", "-loglevel", "error", "-y", "-i", ppm, path], check=True)
        os.remove(ppm)


def grain(x, y):
    h = (x * 374761393 + y * 668265263) & 0xFFFFFFFF
    h = ((h ^ (h >> 13)) * 1274126177) & 0xFFFFFFFF
    return ((h >> 24) % 11) - 5


def inside_rounded(u, v, w, h, r):
    """True when local pixel (u, v) is inside a w x h rect with corner radius r."""
    cx = r if u < r else (w - 1 - r if u > w - 1 - r else u)
    cy = r if v < r else (h - 1 - r if v > h - 1 - r else v)
    return (u - cx) ** 2 + (v - cy) ** 2 <= r * r


def draw_webcam(img, x0, y0, w, h, seed):
    tint = [(1.00, 0.92, 0.85), (0.85, 0.95, 1.00), (1.00, 1.00, 0.90), (0.90, 1.00, 0.92)][seed % 4]
    for v in range(h):
        row = img.rows[y0 + v]
        fv = v / h
        for u in range(w):
            if not inside_rounded(u, v, w, h, RADIUS):
                continue
            fu = u / w
            if fu < 0.55:
                value = 18 + int(20 * fv * fv) + (26 if 0.70 < fv < 0.74 else 0)
            else:
                value = 105 + int(60 * (fu - 0.55) / 0.45) - int(25 * fv)
            dx, dy = (fu - 0.35) * 1.6, fv - 0.58
            if dx * dx + dy * dy < 0.05:
                value = 92 + int(25 * dy)
            value = max(0, min(255, value + grain(x0 + u, y0 + v)))
            i = (x0 + u) * 3
            row[i : i + 3] = bytes((int(value * tint[0]), int(value * tint[1]), int(value * tint[2])))


def draw_camera_off(img, x0, y0, w, h, seed):
    bg = [(88, 101, 242), (60, 69, 165), (128, 84, 160), (70, 120, 100)][seed % 4]
    bg = tuple(int(c * 0.45) for c in bg)
    avatar = (220, 200, 180)
    r_av = min(w, h) * float(os.environ.get("FAKE_AVATAR_RATIO", "0.18"))
    cx, cy = w / 2, h / 2
    for v in range(h):
        row = img.rows[y0 + v]
        for u in range(w):
            if not inside_rounded(u, v, w, h, RADIUS):
                continue
            c = avatar if (u - cx) ** 2 + (v - cy) ** 2 <= r_av * r_av else bg
            i = (x0 + u) * 3
            row[i : i + 3] = bytes(c)


def draw_ring(img, x0, y0, w, h, thickness=2):
    for v in range(h):
        for u in range(w):
            if inside_rounded(u, v, w, h, RADIUS) and not inside_rounded(
                u - thickness, v - thickness, w - 2 * thickness, h - 2 * thickness, max(1, RADIUS - thickness)
            ):
                img.set(x0 + u, y0 + v, SPEAKER_RING)


def grid_layout(n, area_w, area_h):
    """Discord-like grid: pick the column count that gives the largest 16:9 tile."""
    best = None
    for cols in range(1, n + 1):
        rows = math.ceil(n / cols)
        tw = min((area_w - (cols - 1) * GAP) / cols, ((area_h - (rows - 1) * GAP) / rows) * 16 / 9)
        if best is None or tw > best[0]:
            best = (tw, cols, rows)
    tw, cols, rows = best
    tw = int(tw)
    th = int(tw * 9 / 16)
    rects = []
    grid_h = rows * th + (rows - 1) * GAP
    top = (area_h - grid_h) // 2
    for r in range(rows):
        in_row = min(cols, n - r * cols)
        row_w = in_row * tw + (in_row - 1) * GAP
        left = (area_w - row_w) // 2
        for c in range(in_row):
            rects.append((left + c * (tw + GAP), top + r * (th + GAP), tw, th))
    return rects


def make_scenario(name, win_w, win_h, participants, letterbox=0, speaker=0):
    """participants: list of 'cam' / 'off'. letterbox: black border (px) around the window."""
    W, H = win_w + 2 * letterbox, win_h + 2 * letterbox
    img = Image(W, H, LETTERBOX)
    ox, oy = letterbox, letterbox
    title_h, control_h, pad = 48, 88, 16
    img.fill(ox, oy, ox + win_w, oy + win_h, CALL_AREA)
    img.fill(ox, oy, ox + win_w, oy + title_h, TITLE_BAR)
    img.fill(ox, oy + win_h - control_h, ox + win_w, oy + win_h, CONTROL_BAR)
    for i, bx in enumerate(range(win_w // 2 - 150, win_w // 2 + 150, 75)):
        img.fill(ox + bx, oy + win_h - 64, ox + bx + 48, oy + win_h - 24, (78, 80, 88) if i != 3 else (218, 55, 60))

    area_x, area_y = ox + pad, oy + title_h + pad
    area_w, area_h = win_w - 2 * pad, win_h - title_h - control_h - 2 * pad
    tiles = []
    for idx, (x, y, w, h) in enumerate(grid_layout(len(participants), area_w, area_h)):
        x, y = area_x + x, area_y + y
        (draw_webcam if participants[idx] == "cam" else draw_camera_off)(img, x, y, w, h, idx)
        if idx == speaker:
            draw_ring(img, x, y, w, h)
        tiles.append({"index": idx + 1, "kind": participants[idx], "x": x, "y": y, "w": w, "h": h})
    return img, {"name": name, "width": W, "height": H, "tiles": tiles}


SCENARIOS = [
    # name,            window,      participants,                          letterbox
    ("s1_1920_4cam", 1920, 1080, ["cam", "cam", "cam", "off"], 0),
    ("s2_1280_4cam", 1280, 720, ["cam", "cam", "cam", "off"], 0),   # same call, window resized smaller
    ("s3_1920_3cam", 1920, 1080, ["cam", "cam", "off"], 0),          # someone left: 2 + 1 centred
    ("s4_1920_6cam", 1920, 1080, ["cam", "cam", "off", "cam", "off", "cam"], 0),  # 3 x 2
    ("s5_1600_1000_4cam", 1600, 1000, ["cam", "cam", "cam", "off"], 0),  # non-16:9 window
    ("s6_1920_4cam_lb", 1840, 1000, ["cam", "cam", "cam", "off"], 40),  # window inside black letterbox
]


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "."
    os.makedirs(out, exist_ok=True)
    truth = []
    for name, w, h, people, lb in SCENARIOS:
        img, meta = make_scenario(name, w, h, people, letterbox=lb)
        img.save_png(os.path.join(out, name + ".png"))
        truth.append(meta)
        print(name, meta["width"], "x", meta["height"], len(meta["tiles"]), "tiles")
    with open(os.path.join(out, "truth.json"), "w") as f:
        json.dump(truth, f, indent=2)


if __name__ == "__main__":
    main()
