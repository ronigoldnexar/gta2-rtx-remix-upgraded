#!/usr/bin/env python3
"""Evaluate BADAS-3 edge on GTA2 dashcam recordings (server.py --record: *.bdrec) - docs/auto-drive.md, "BADAS".

Every recording is replayed through the live service's own path (StreamGuard + BadasRunner: the same restarts,
timing and alert), so the numbers are what the game gets. Ground truth comes from the recording: the car's pose in
every frame (future path, speed) and its damage counter (a rise of at least --damage-min while it moved at
--impact-speed or more is an impact).

    python eval_clips.py out/rec1 out/rec2 ... --model /path/to/badas3edge --out eval_out

Writes eval_out/summary.json, eval_out/risk_<recording>.png, roc.png, ade.png, speed.png.
"""
from __future__ import annotations

import argparse
import glob
import json
import math
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from server import BadasRunner, StreamGuard, iter_bdrec  # noqa: E402

WIN = 4.0          # clip length, seconds (positive: the 4 s that end at the impact)


def load(path, variant=None):
    hs, pix = [], []
    for hd, p in iter_bdrec(path, variant):
        hs.append(hd)
        pix.append(p)
    return hs, pix


def replay(runner, hs, pix, cache):
    if os.path.isfile(cache):
        z = np.load(cache)
        if len(z["seq"]) == len(hs):
            return {k: z[k] for k in z.files}
    guard = StreamGuard()
    n = len(hs)
    R = dict(seq=np.array([h["seq"] for h in hs]), t=np.array([h["t"] for h in hs]), seg=np.zeros(n, int),
             valid=np.zeros(n, bool), logit=np.full(n, np.nan), speed_head=np.full(n, np.nan),
             traj=np.full((n, 6, 64, 2), np.nan, np.float32), prob=np.full((n, 6), np.nan, np.float32),
             best=np.full(n, -1))
    seg = -1
    for i, (h, p) in enumerate(zip(hs, pix)):
        if guard.cut(h):
            runner.reset()
            seg += 1
        R["seg"][i] = seg
        o = runner.push(p, h["t"], h["speed"] * h["mpb"])
        if o is None:
            continue
        R["valid"][i] = True
        R["logit"][i] = o["risk_logit"]
        R["speed_head"][i] = o["speed_mps"]
        R["traj"][i] = o["traj"]
        R["prob"][i] = o["mode_prob"]
        R["best"][i] = o["best_mode"]
    np.savez_compressed(cache, **R)
    return R


def auroc(pos, neg):
    pos, neg = np.asarray(pos, float), np.asarray(neg, float)
    if len(pos) == 0 or len(neg) == 0:
        return float("nan")
    allv = np.concatenate([pos, neg])
    order = allv.argsort(kind="mergesort")
    ranks = np.empty(len(allv))
    ranks[order] = np.arange(1, len(allv) + 1)
    # ties: average ranks
    for v in np.unique(allv):
        m = allv == v
        if m.sum() > 1:
            ranks[m] = ranks[m].mean()
    return float((ranks[:len(pos)].sum() - len(pos) * (len(pos) + 1) / 2) / (len(pos) * len(neg)))


def roc_points(pos, neg):
    th = np.unique(np.concatenate([pos, neg]))[::-1]
    tpr = [(np.asarray(pos) >= t).mean() for t in th]
    fpr = [(np.asarray(neg) >= t).mean() for t in th]
    return np.array([0] + fpr + [1]), np.array([0] + tpr + [1])


def smoothed(logits, offset, smoothing, threshold=0.75):
    from badas3.alert import smoothed_alerts
    return smoothed_alerts(list(logits), offset=offset, smoothing=smoothing, rate_hz=8.0, threshold=threshold)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("recs", nargs="+", help="recording directories or .bdrec files")
    ap.add_argument("--model", required=True)
    ap.add_argument("--device", default="auto")
    ap.add_argument("--out", default="badas_eval")
    ap.add_argument("--damage-min", type=int, default=100)
    ap.add_argument("--impact-speed", type=float, default=1.0, help="blocks/s over the 0.5 s before (1.0 = 4.4 m/s)")
    ap.add_argument("--speed-source", default="sensor", choices=["sensor", "head"])
    ap.add_argument("--variant", type=int, default=None, help="only this evaluation camera (GTA2DX9_BADAS_EVAL_CAMS index)")
    args = ap.parse_args()
    os.makedirs(args.out, exist_ok=True)
    files = []
    for r in args.recs:
        files += sorted(glob.glob(os.path.join(r, "**", "*.bdrec"), recursive=True)) if os.path.isdir(r) else [r]
    runner = BadasRunner(args.model, args.device, speed_source=args.speed_source)
    bundle = json.load(open(os.path.join(runner.dir, "bundle.json")))
    offsets = {k: float(v) for k, v in bundle["offsets_by_fpr"].items()}
    smoothing = runner.smoothing
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    pos_q, neg_q, pos_raw, neg_raw = [], [], [], []
    events_all, neg_windows = [], []
    op = {k: dict(tp=0, fn=0, tta=[], fa_windows=0, alerts_normal=0) for k in offsets}
    normal_seconds = 0.0
    ade = dict(best3=[], min3=[], best64=[], min64=[], cv3=[], cv64=[], fde_best64=[], fde_min64=[])
    spd_game, spd_head = [], []
    per_rec = []
    for f in files:
        hs, pix = load(f, args.variant)
        if len(hs) < 40:
            continue
        name = os.path.splitext(os.path.basename(f))[0]
        tag = os.path.basename(os.path.dirname(os.path.dirname(f))) or os.path.basename(os.path.dirname(f))
        cache = os.path.join(args.out, f"{tag}_{name}{'' if args.variant is None else f'_v{args.variant}'}.npz")
        R = replay(runner, hs, pix, cache)
        t = R["t"]
        n = len(t)
        mpb = np.array([h["mpb"] for h in hs])
        x = np.array([h["x"] for h in hs]); y = np.array([h["y"] for h in hs]); hd = np.array([h["heading"] for h in hs])
        spd = np.array([h["speed"] for h in hs])
        dmg = np.array([h["damage"] for h in hs])
        seg = R["seg"]
        valid = R["valid"]
        # impacts
        imp = []
        for i in range(1, n):
            if seg[i] != seg[i - 1]:
                continue
            if dmg[i] - dmg[i - 1] >= args.damage_min and dmg[i - 1] < 15000:
                j0 = np.searchsorted(t, t[i] - 0.5)
                v0 = spd[j0:i].mean() if i > j0 else spd[i - 1]
                if imp and t[i] - t[imp[-1][0]] < 2.0:
                    continue
                imp.append((i, float(v0), int(dmg[i] - dmg[i - 1])))
        # calibrated risk per operating point, per segment
        q_ship = np.full(n, np.nan)
        sm = {k: np.full(n, np.nan) for k in offsets}
        for s in np.unique(seg):
            idx = np.where((seg == s) & valid)[0]
            if len(idx) == 0:
                continue
            lg = R["logit"][idx]
            q_ship[idx] = 1 / (1 + np.exp(-(lg + offsets["0.05"])))
            for k, b in offsets.items():
                sm[k][idx] = smoothed(lg, b, smoothing)[0]
        # clips
        rec_ev = []
        for (i, v0, dd) in imp:
            ok = v0 >= args.impact_speed
            w = np.where((t >= t[i] - WIN) & (t <= t[i]) & (seg == seg[i]) & valid)[0]
            covered = len(w) and (t[i] - t[w[0]]) >= 2.0
            rec_ev.append(dict(t=float(t[i]), v=round(v0 * float(mpb[i]), 1), dmg=dd, used=bool(ok and covered)))
            if not (ok and covered):
                continue
            pos_q.append(np.nanmax(sm["0.05"][w])); pos_raw.append(np.nanmax(q_ship[w]))
            for k in offsets:
                a = w[sm[k][w] >= 0.75]
                if len(a):
                    op[k]["tp"] += 1
                    op[k]["tta"].append(float(t[i] - t[a[0]]))
                else:
                    op[k]["fn"] += 1
        events_all += rec_ev
        imp_t = np.array([t[i] for (i, _, _) in imp]) if imp else np.zeros(0)
        # negatives: 4 s windows (2 s step) while moving, far from any impact (before: 6 s, after: 3 s)
        for s in np.unique(seg):
            idx = np.where((seg == s) & valid)[0]
            if len(idx) < 16:
                continue
            ts = t[idx[0]]
            while ts + WIN <= t[idx[-1]]:
                w = idx[(t[idx] >= ts) & (t[idx] < ts + WIN)]
                ts += 2.0
                if len(w) < 24:
                    continue
                if spd[w].mean() * mpb[w].mean() < 1.0:
                    continue
                if len(imp_t) and np.any((imp_t > t[w[0]] - 3.0) & (imp_t < t[w[-1]] + 6.0)):
                    continue
                neg_q.append(np.nanmax(sm["0.05"][w])); neg_raw.append(np.nanmax(q_ship[w]))
                neg_windows.append(1)
                for k in offsets:
                    if np.any(sm[k][w] >= 0.75):
                        op[k]["fa_windows"] += 1
        # alerts per minute of normal driving (moving, no impact within -3..+6 s)
        far = valid & (spd * mpb > 1.0)
        for ti in imp_t:
            far &= ~((t > ti - 6.0) & (t < ti + 3.0))
        normal_seconds += far.sum() / 8.0
        for k in offsets:
            a = (sm[k] >= 0.75) & far
            op[k]["alerts_normal"] += int(np.sum(a[1:] & ~a[:-1]) + (1 if len(a) and a[0] else 0))
        # trajectory vs the car's own future path (no impact in the horizon, same segment)
        for i in np.where(valid)[0]:
            if i % 2:
                continue
            h = hd[i]
            fx, fy = math.cos(h), math.sin(h)
            lx, ly = fy, -fx
            for H, key in ((30, "3"), (64, "64")):
                tend = t[i] + H * 0.1
                j = np.searchsorted(t, tend)
                if j >= n or seg[j] != seg[i] or (len(imp_t) and np.any((imp_t > t[i]) & (imp_t <= tend + 0.5))):
                    continue
                tt = t[i] + 0.1 * np.arange(1, H + 1)
                gx = np.interp(tt, t[i:j + 1], x[i:j + 1]) - x[i]
                gy = np.interp(tt, t[i:j + 1], y[i:j + 1]) - y[i]
                g = np.stack([(gx * fx + gy * fy), (gx * lx + gy * ly)], -1) * mpb[i]
                if np.abs(g).max() > 200:
                    continue
                # only futures the model is asked about: the car keeps going forward (the scripted drivers reverse out
                # of stalls and after every ram) and is moving at the start
                if spd[i] * mpb[i] < 2.0 or np.any(np.diff(np.concatenate([[0.0], g[:, 0]])) < -0.05):
                    continue
                tr = R["traj"][i][:, :H]
                d = np.linalg.norm(tr - g[None], axis=-1)          # (6, H)
                b = int(R["best"][i])
                ade["best" + key].append(float(d[b].mean()))
                ade["min" + key].append(float(d.mean(1).min()))
                v = spd[i] * mpb[i]
                cv = np.stack([v * 0.1 * np.arange(1, H + 1), np.zeros(H)], -1)
                ade["cv" + key].append(float(np.linalg.norm(cv - g, axis=-1).mean()))
                if key == "64":
                    ade["fde_best64"].append(float(d[b, -1]))
                    ade["fde_min64"].append(float(d[:, -1].min()))
        m = valid & np.isfinite(R["speed_head"])
        spd_game += list(spd[m] * mpb[m]); spd_head += list(R["speed_head"][m])
        per_rec.append(dict(rec=f, frames=n, segments=int(len(np.unique(seg))), impacts=rec_ev,
                            mean_speed_mps=round(float(np.mean(spd * mpb)), 2)))
        # the plot
        fig, ax = plt.subplots(2, 1, figsize=(14, 5.5), sharex=True, gridspec_kw=dict(height_ratios=[3, 1]))
        ax[0].plot(t, q_ship, color="#bbbbbb", lw=0.8, label="q (5 % offset)")
        for k, c in (("0.05", "#d62728"), ("0.10", "#ff7f0e"), ("0.20", "#1f77b4")):
            ax[0].plot(t, sm[k], color=c, lw=1.2 if k == "0.05" else 0.8, label=f"smoothed, {float(k) * 100:.0f} % FA offset")
        ax[0].axhline(0.75, color="k", ls=":", lw=0.8)
        for e in rec_ev:
            ax[0].axvline(e["t"], color="k" if e["used"] else "#999999", lw=1.0, ls="-" if e["used"] else "--")
        ax[0].set_ylim(-0.02, 1.02); ax[0].set_ylabel("risk"); ax[0].legend(loc="upper left", fontsize=7, ncol=4)
        ax[0].set_title(f"{tag}/{name}: impacts (black: scored, grey: slow or not warm)")
        ax[1].plot(t, spd * mpb, color="#2ca02c", lw=0.8, label="game speed m/s")
        ax[1].plot(t, R["speed_head"], color="#9467bd", lw=0.8, label="BADAS speed head m/s")
        ax[1].legend(loc="upper left", fontsize=7); ax[1].set_xlabel("game seconds")
        fig.tight_layout(); fig.savefig(os.path.join(args.out, f"risk_{tag}_{name}.png"), dpi=90); plt.close(fig)

    # summary
    res = dict(recordings=len(per_rec), frames=int(sum(r["frames"] for r in per_rec)),
               impacts_scored=len(pos_q), impacts_all=len(events_all), negative_windows=len(neg_q),
               normal_driving_minutes=round(normal_seconds / 60, 1),
               auroc_smoothed=auroc(pos_q, neg_q), auroc_raw_q=auroc(pos_raw, neg_raw),
               operating_points={})
    for k, o in op.items():
        P = o["tp"] + o["fn"]
        res["operating_points"][k] = dict(offset=offsets[k], recall=round(o["tp"] / P, 3) if P else None,
                                          mtta_s=round(float(np.mean(o["tta"])), 2) if o["tta"] else None,
                                          fa_rate_windows=round(o["fa_windows"] / max(1, len(neg_q)), 3),
                                          alerts_per_min_normal=round(o["alerts_normal"] / max(1e-6, normal_seconds / 60), 2))
    for k, v in ade.items():
        res[f"ade_{k}"] = round(float(np.mean(v)), 2) if v else None
        res[f"ade_{k}_n"] = len(v)
    if spd_game:
        g, hh = np.array(spd_game), np.array(spd_head)
        mv = g > 2.0
        res["speed_head_over_game_median"] = round(float(np.median(hh[mv] / g[mv])), 3) if mv.any() else None
        res["speed_head_mae_mps"] = round(float(np.mean(np.abs(hh - g))), 2)
    res["per_recording"] = per_rec
    json.dump(res, open(os.path.join(args.out, "summary.json"), "w"), indent=1)
    # ROC + speed + ADE plots
    if pos_q and neg_q:
        fig, ax = plt.subplots(figsize=(4.5, 4.5))
        for sc, nm in ((pos_q, "smoothed"), (pos_raw, "raw q")):
            fp, tp = roc_points(np.array(sc), np.array(neg_q if nm == "smoothed" else neg_raw))
            ax.plot(fp, tp, label=f"{nm} AUROC {auroc(sc, neg_q if nm == 'smoothed' else neg_raw):.3f}")
        ax.plot([0, 1], [0, 1], "k:", lw=0.8); ax.set_xlabel("false-positive rate (4 s windows)"); ax.set_ylabel("recall (impacts)")
        ax.legend(fontsize=8); ax.set_title("GTA2 in-game clips"); fig.tight_layout(); fig.savefig(os.path.join(args.out, "roc.png"), dpi=100)
        plt.close(fig)
    if spd_game:
        fig, ax = plt.subplots(figsize=(4.5, 4.5))
        ax.scatter(spd_game, spd_head, s=2, alpha=0.3); mx = max(max(spd_game), 1)
        ax.plot([0, mx], [0, mx], "k:"); ax.set_xlabel("game speed, m/s (4.4 m a block)"); ax.set_ylabel("BADAS speed head, m/s")
        fig.tight_layout(); fig.savefig(os.path.join(args.out, "speed.png"), dpi=100); plt.close(fig)
    print(json.dumps({k: v for k, v in res.items() if k != "per_recording"}, indent=1))


if __name__ == "__main__":
    main()
