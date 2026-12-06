"""Compares a drive_obs.mjs run against truth.json.

    python -I analyze_run.py <frames-dir> <run-dir>

For every scenario step it prints, per participant source: its final size, the truth tile it
matches best, and the mean absolute pixel difference between the participant screenshot and the
truth tile region of the input frame (inset by the plugin's 3 px border inset). It also lists the
truth tiles that no participant shows, and how the reported sizes changed over the step.
"""

import json
import os
import struct
import subprocess
import sys

INSET = 3


def png_size(path):
    with open(path, "rb") as f:
        head = f.read(24)
    return struct.unpack(">II", head[16:24])


def load_rgb(path):
    w, h = png_size(path)
    raw = subprocess.run(
        ["ffmpeg", "-loglevel", "error", "-i", path, "-f", "rawvideo", "-pix_fmt", "rgba", "-"],
        check=True, capture_output=True).stdout
    return w, h, raw


def region_diff(src, x0, y0, shot, step=7):
    """Mean |diff| over a sparse grid; transparent screenshot pixels count as max error."""
    sw, sh, sraw = src
    pw, ph, praw = shot
    total, n = 0, 0
    for y in range(0, ph, step):
        for x in range(0, pw, step):
            sx, sy = x0 + x, y0 + y
            if not (0 <= sx < sw and 0 <= sy < sh):
                total += 255; n += 1; continue
            i, j = (sy * sw + sx) * 4, (y * pw + x) * 4
            if praw[j + 3] == 0:
                total += 255; n += 1; continue
            total += sum(abs(sraw[i + k] - praw[j + k]) for k in range(3)) / 3
            n += 1
    return total / max(n, 1)


def summarize(timeline):
    """Per step: how many size changes each participant went through and when the last one happened."""
    print("\n=== size stability summary ===")
    steps = sorted({(s["step"], s["scenario"]) for s in timeline})
    for step, scen in steps:
        samples = [s for s in timeline if s["step"] == step]
        changes, last = 0, 0.0
        for name in samples[0]["sizes"]:
            prev = samples[0]["sizes"][name]
            for s in samples[1:]:
                if s["sizes"][name] != prev:
                    changes += 1
                    last = max(last, s["t"])
                    prev = s["sizes"][name]
        print(f"  step {step} {scen:20s} size changes={changes:2d}  last change at {last:4.1f}s")


def main():
    frames, run = sys.argv[1], sys.argv[2]
    truth = {t["name"]: t for t in json.load(open(os.path.join(frames, "truth.json")))}
    timeline = json.load(open(os.path.join(run, "timeline.json")))["timeline"]
    steps = sorted({(s["step"], s["scenario"]) for s in timeline})
    for step, scen in steps:
        t = truth[scen]
        d = os.path.join(run, f"step{step}_{scen}")
        src = load_rgb(os.path.join(frames, scen + ".png"))
        print(f"\n=== step {step}: {scen} ({t['width']}x{t['height']}, {len(t['tiles'])} tiles) ===")
        shown = set()
        for f in sorted(os.listdir(d)):
            if not f.startswith("Discord_Participant"):
                continue
            if "Fixed" in f:
                pw, ph = png_size(os.path.join(d, f))
                print(f"  {f[:-4]:24s} {pw}x{ph}  (fixed output, expected 1280x720: {'OK' if (pw, ph) == (1280, 720) else 'WRONG'})")
                continue
            shot = load_rgb(os.path.join(d, f))
            pw, ph, praw = shot
            opaque = sum(1 for k in range(3, len(praw), 4 * 97) if praw[k] > 0)
            if opaque == 0:
                print(f"  {f[:-4]:24s} {pw}x{ph}  (transparent: unassigned)")
                continue
            best = None
            for tile in t["tiles"]:
                diff = region_diff(src, tile["x"] + INSET, tile["y"] + INSET, shot)
                if best is None or diff < best[0]:
                    best = (diff, tile)
            diff, tile = best
            exp = (tile["w"] - 2 * INSET, tile["h"] - 2 * INSET)
            ok = diff < 6 and abs(pw - exp[0]) <= 4 and abs(ph - exp[1]) <= 4
            if ok:
                shown.add(tile["index"])
            print(f"  {f[:-4]:24s} {pw}x{ph}  best=tile{tile['index']} expected {exp[0]}x{exp[1]}  "
                  f"diff={diff:5.1f}  {'OK' if ok else 'WRONG'}")
        missing = [x["index"] for x in t["tiles"] if x["index"] not in shown]
        if missing:
            print(f"  tiles not shown correctly by any participant: {missing}")
        # size timeline for this step: first time each participant reached its final size
        samples = [s for s in timeline if s["step"] == step]
        final = samples[-1]["sizes"]
        for name, size in final.items():
            settle = next((s["t"] for s in samples if all(
                x["sizes"].get(name) == size for x in samples if x["t"] >= s["t"])), None)
            distinct = []
            for s in samples:
                v = s["sizes"].get(name)
                if not distinct or distinct[-1] != v:
                    distinct.append(v)
            if len(distinct) > 1:
                print(f"  {name}: sizes over step {' -> '.join('x'.join(map(str, v)) if v else '?' for v in distinct)}"
                      f"  (settled at {settle:.1f}s)")
    summarize(timeline)


if __name__ == "__main__":
    main()
