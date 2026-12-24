"""Holds super debug reports against their photos.

  python scripts/debug_report.py <photo folder> [--since "2026-01-31 18.00"] [--out <folder>]

For every report in "<photo folder>/Super debug": what the photo was taken with (and what
changed since the photo before it), how the frames and stages went, and what the saved picture
measures against its own first frame. With --out, a side-by-side of first frame and photo is
written for each. Needs numpy and opencv-python.
"""
import argparse
import os
import re
import statistics as st

import cv2
import numpy as np

LINE = re.compile(r"^(\S+) +(\d+) #(\d+) \+(\d+) \| (.*)$")
FRAME = re.compile(
    r"^frame (\d+) \((\d+) seen\): shown at ([-+\d.]+) ms, ([\d.]+) ms after the last, picked up "
    r"([-\d.]+) ms late, handled in ([\d.]+) ms; mean ([\d.]+) max ([\d.]+); pass (\d+), game time "
    r"([\d.]+) s, camera frame (\d+), upscales (\d+); joined (\d+) skipped (\d+), shift ([-\d.]+) ([-\d.]+)")
CAMERA = re.compile(r"^camera frame (\d+): pos (\S+) (\S+) (\S+) fwd (\S+) (\S+) (\S+)")


def read_image(path):
    data = np.fromfile(path, np.uint8)  # any file name, unlike cv2.imread on Windows
    return cv2.imdecode(data, cv2.IMREAD_COLOR)


def linear(img):
    v = img.astype(np.float32) / 255
    return np.where(v <= 0.04045, v / 12.92, ((v + 0.055) / 1.055) ** 2.4)


def measures(img):
    lin = linear(img)
    grey = cv2.cvtColor(img, cv2.COLOR_BGR2GRAY).astype(np.float32)
    return {
        "mean": [float(x) for x in lin.reshape(-1, 3).mean(0)[::-1]],
        "white%": float((img.max(2) >= 254).mean() * 100),
        "black%": float((img.max(2) <= 1).mean() * 100),
        "detail": float(cv2.Laplacian(grey, cv2.CV_32F).std()),
    }


def compare(photo, first):
    """Brightness, colour and shift of the photo against its first frame, at that frame's size."""
    h, w = first.shape[:2]
    small = cv2.resize(photo, (w, h), interpolation=cv2.INTER_AREA)
    a, b = linear(small), linear(first)
    ratio = (a.reshape(-1, 3).mean(0) + 1e-6) / (b.reshape(-1, 3).mean(0) + 1e-6)
    ga, gb = (cv2.cvtColor(x, cv2.COLOR_BGR2GRAY).astype(np.float32) for x in (small, first))
    shift, sure = cv2.phaseCorrelate(gb, ga, cv2.createHanningWindow((w, h), cv2.CV_32F))
    ha, hb = (g - cv2.GaussianBlur(g, (0, 0), 2) for g in (ga, gb))
    return {
        "brightness rgb": [round(float(x), 4) for x in ratio[::-1]],
        "shift px": [round(float(x), 3) for x in shift],
        "shift sure": round(float(sure), 3),
        "fine detail kept": round(float(ha.std() / (hb.std() + 1e-6)), 3),
        "mean difference": round(float(np.abs(ga - gb).mean()), 2),
    }


def parse(path):
    shot = {"settings": {}, "states": {}, "frames": [], "cams": [], "stages": [], "warn": [],
            "state words": [], "grade": {}, "lines": 0, "ms": 0, "said": []}
    with open(path, encoding="utf-8", errors="replace") as f:
        for raw in f:
            m = LINE.match(raw.rstrip("\n"))
            if not m:
                continue
            shot["lines"] += 1
            shot["ms"] = int(m[4])
            text = m[5]
            if text.startswith("setting "):
                k, _, v = text[8:].partition(" = ")
                shot["settings"][k] = v
            elif text.startswith("state "):
                k, _, v = text[6:].partition(": ")
                shot["states"][k] = re.sub(r"  \([\d.]+ s ago\)$", "", v)
            elif f := FRAME.match(text):
                shot["frames"].append([float(x) for x in f.groups()])
            elif c := CAMERA.match(text):
                shot["cams"].append([int(m[4])] + [float(x) for x in c.groups()])
            elif text.startswith("stage: "):
                shot["stages"].append(text[7:])
            elif text.startswith("photo state +"):
                k, _, v = text.partition(":")
                base = int(k.split("+")[1], 16)
                shot["state words"] += [(base + 4 * i, x) for i, x in enumerate(v.split())]
            elif text.startswith("grade of "):
                k, _, v = text[9:].partition(":")
                shot["grade"][k] = v.split()
            elif text.startswith(("WARNING", "ERROR")):
                shot["warn"].append(text)
            elif text.startswith(("photo", "upscaler", "shutter", "look", "exposure:", "file ")):
                shot["said"].append(text)
    return shot


def changed(a, b):
    return [f"{k}: {a.get(k, '-')} -> {b.get(k, '-')}" for k in sorted(set(a) | set(b)) if a.get(k) != b.get(k)]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("folder")
    ap.add_argument("--since", default="")
    ap.add_argument("--out")
    args = ap.parse_args()
    debug = os.path.join(args.folder, "Super debug")
    names = sorted(n[:-4] for n in os.listdir(debug) if n.endswith(".txt"))
    names = [n for n in names if not args.since or n.split(" ", 1)[-1].replace("photo ", "") >= args.since]
    before = None
    for name in names:
        s = parse(os.path.join(debug, name + ".txt"))
        print(f"\n=== {name}  ({s['lines']} lines, {s['ms']} ms)")
        if before:
            for what in ("settings", "states"):
                for line in changed(before[what], s[what]):
                    if not line.startswith(("camera:", "player:", "exposure:", "memory:")):
                        print("  changed", line)
            old = dict(before["state words"])
            words = [f"+{at:X} {old.get(at)}->{v}" for at, v in s["state words"] if old.get(at) != v]
            print("  photo state words changed:", ", ".join(words[:40]) or "none")
        else:
            for k, v in s["states"].items():
                print(f"  {k}: {v}")
        for k in ("exposure", "memory", "focus", "lens"):
            print(f"  {k}: {s['states'].get(k, 'unknown')}")
        for x in s["warn"] + s["said"] + s["stages"]:
            print("  " + x.split("\n")[0])
        fr = s["frames"]
        if fr:
            col = list(zip(*fr))
            print(f"  frames {len(fr)}: gap median {st.median(col[3]):.1f} max {max(col[3]):.1f} ms, late max "
                  f"{max(col[4]):.1f} ms, handled median {st.median(col[5]):.1f} max {max(col[5]):.1f} ms")
            spread = (max(col[6]) - min(col[6])) / (st.mean(col[6]) + 1e-9) * 100
            print(f"  brightness over the frames: first {col[6][0]:.5f} last {col[6][-1]:.5f} spread {spread:.2f}%")
            steps = [b - a for a, b in zip(col[8], col[8][1:])]
            if col[8][-1] > 0 and steps:
                print(f"  world passes per frame: min {min(steps):.0f} max {max(steps):.0f}, no pass {steps.count(0)}x")
        if s["cams"]:
            gaps = [b[0] - a[0] for a, b in zip(s["cams"], s["cams"][1:])]
            print(f"  camera frames {len(s['cams'])}, longest without one {max(gaps, default=0)} ms")
        before = s
        path = next((p for e in ("png", "jpg") if os.path.exists(p := os.path.join(args.folder, f"{name}.{e}"))), None)
        if not path:
            print("  no PNG or JPG for this one")
            continue
        img = read_image(path)
        print(f"  {os.path.basename(path)} {img.shape[1]}x{img.shape[0]}:", measures(img))
        side = os.path.join(debug, name + " first frame.png")
        if os.path.exists(side):
            first = read_image(side)
            print("  against its first frame:", compare(img, first))
            if args.out:
                os.makedirs(args.out, exist_ok=True)
                h, w = first.shape[:2]
                both = np.hstack([first, cv2.resize(img, (w, h), interpolation=cv2.INTER_AREA)])
                cv2.imencode(".png", both)[1].tofile(os.path.join(args.out, name + " both.png"))


if __name__ == "__main__":
    main()
