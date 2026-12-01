#!/usr/bin/env python3
"""Find frames of a recording that do not belong between their neighbours: a frame t that differs from both t-1 and
t+1 far more than those two differ from each other (a one-frame intrusion), and whether it is the picture turned
180 degrees or mirrored. Usage: flipdetect.py game.mp4 [out_dir]"""
import subprocess, sys, os
import numpy as np
path = sys.argv[1]; out = sys.argv[2] if len(sys.argv) > 2 else None
W, H = 160, 90
p = subprocess.run(["ffmpeg", "-v", "error", "-i", path, "-vf", f"scale={W}:{H}", "-f", "rawvideo", "-pix_fmt", "gray", "-"],
                   capture_output=True)
a = np.frombuffer(p.stdout, np.uint8)
n = len(a) // (W * H)
f = a[:n * W * H].reshape(n, H, W).astype(np.float32)
# the HUD covers the corners and the bottom: compare the middle band only
band = f[:, 8:70, 20:140]
hits = []
for t in range(1, n - 1):
    dp = np.abs(band[t] - band[t - 1]).mean(); dn = np.abs(band[t] - band[t + 1]).mean(); dpn = np.abs(band[t + 1] - band[t - 1]).mean()
    if min(dp, dn) > 3.0 * dpn + 4.0:
        rot = np.abs(band[t][::-1, ::-1] - band[t - 1]).mean(); vf = np.abs(band[t][::-1, :] - band[t - 1]).mean()
        hits.append((t, dp, dn, dpn, rot, vf))
print(f"{path}: {n} frames, {len(hits)} one-frame intrusions")
for t, dp, dn, dpn, rot, vf in hits[:40]:
    kind = "ROTATED 180" if rot < 0.6 * dp else ("FLIPPED V" if vf < 0.6 * dp else "different")
    print(f"  frame {t} ({t / 15.0:.2f} s at 15 fps): diff prev {dp:.1f} next {dn:.1f} (prev-next {dpn:.1f}) rot180 {rot:.1f} vflip {vf:.1f} -> {kind}")
    if out:
        os.makedirs(out, exist_ok=True)
        from PIL import Image
        Image.fromarray(np.concatenate([f[t - 1], f[t], f[t + 1]], 1).astype(np.uint8)).resize((W * 3 * 3, H * 3)).save(f"{out}/intrusion_{t:05d}.png")
