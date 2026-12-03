#!/usr/bin/env python3
"""BADAS-3 edge service for GTA2 Auto Drive (docs/auto-drive.md, "BADAS").

The renderer (gta2dx9.dll, dll/src/badas_link.cpp) connects to 127.0.0.1:<port> (default 47820, [auto_drive]
badas_port) and streams 128x128 RGB dashcam frames at 8 Hz of game time with the car's pose. This service runs
BADAS-3 edge on them (two phase streams, KV cache: one output per frame, every 0.125 s), applies the shipped alert
(q = sigmoid(logit + b), RiskSmoother rise 0.85 / fall 0.5 at 8 Hz, alert at >= 0.75) and answers every output with
the risk, the six-mode 6.4 s trajectory with the selector's probabilities, the speed estimate and MotionStream's
past path.

    python server.py --model empiricearth/badas-3.0-edge            # Hugging Face id (downloaded once, cached)
    python server.py --model /path/to/badas3edge --device cuda:0    # a local copy
    python server.py --record out/rec --no-model                    # record frames only (no torch needed)

Frame timing. The stream is restarted (2 s warm-up, no answers) whenever the 8 Hz series breaks: the DLL's cut flag
(a pause, leaving the car, a view without 3D cars, a dropped frame), a gap in the frame numbers, a game-time step
outside 0.06..0.2 s, or a jump of the car of more than 3 blocks (a warp or a respawn). The model sees game time, not
wall time: GTA2 steps once per rendered frame, so a game running slow or fast (GTA2_SPEED) still feeds it 8 fps.

Only the standard library is needed for --no-model; the model needs torch, numpy, opencv-python-headless,
safetensors, transformers, huggingface_hub and the badas3 library (shipped inside the model repository as
code/badas3-edge-*.tar.gz: installed with pip, or found and unpacked by this script when not installed).
"""
from __future__ import annotations

import argparse
import glob
import json
import math
import os
import socket
import struct
import sys
import tarfile
import threading
import time

FRAME_FMT = "<4Id2H3ffffi2I"          # WireFrame, 64 bytes (badas_link.cpp)
FRAME_SIZE = struct.calcsize(FRAME_FMT)
OUT_FMT = "<4Id2fIf2if6fi768fi256ffffI"  # WireOutput, 4196 bytes
OUT_SIZE = struct.calcsize(OUT_FMT)
MAGIC_FRAME, MAGIC_OUT = 0x31464442, 0x314F4442
FLAG_IN_VEHICLE, FLAG_CUT, FLAG_REMIX, FLAG_MAINVIEW = 1, 2, 4, 8
assert FRAME_SIZE == 64 and OUT_SIZE == 4196

DEFAULT_MODEL = "empiricearth/badas-3.0-edge"


# --------------------------------------------------------------------------- wire
def parse_header(buf: bytes) -> dict:
    (magic, hb, seq, flags, t, w, h, x, y, z, heading, speed, mpb, damage, _r0, _r1) = struct.unpack(FRAME_FMT, buf[:FRAME_SIZE])
    return dict(magic=magic, header_bytes=hb, seq=seq, flags=flags, t=t, w=w, h=h, x=x, y=y, z=z, heading=heading,
                speed=speed, mpb=mpb, damage=damage, variant=_r0)


def recv_exact(sock: socket.socket, n: int) -> bytes:
    chunks, got = [], 0
    while got < n:
        b = sock.recv(min(1 << 20, n - got))
        if not b:
            raise ConnectionError("closed")
        chunks.append(b)
        got += len(b)
    return b"".join(chunks)


def read_frame(sock: socket.socket):
    """One frame message -> (header dict, raw bytes of the whole message)."""
    head = recv_exact(sock, FRAME_SIZE)
    hd = parse_header(head)
    if hd["magic"] != MAGIC_FRAME or hd["header_bytes"] < FRAME_SIZE or hd["w"] * hd["h"] > 1024 * 1024:
        raise ValueError(f"bad frame header {hd}")
    extra = recv_exact(sock, hd["header_bytes"] - FRAME_SIZE) if hd["header_bytes"] > FRAME_SIZE else b""
    pix = recv_exact(sock, hd["w"] * hd["h"] * 3)
    return hd, head + extra + pix


def iter_bdrec(path: str, variant=None):
    """A recording (the frame messages as sent, back to back) -> (header, rgb bytes); `variant`: only that evaluation
    camera's frames (GTA2DX9_BADAS_EVAL_CAMS tags each frame with its camera's index)."""
    with open(path, "rb") as f:
        while True:
            head = f.read(FRAME_SIZE)
            if len(head) < FRAME_SIZE:
                return
            hd = parse_header(head)
            if hd["magic"] != MAGIC_FRAME:
                raise ValueError(f"{path}: bad magic at offset {f.tell() - FRAME_SIZE}")
            f.read(hd["header_bytes"] - FRAME_SIZE)
            pix = f.read(hd["w"] * hd["h"] * 3)
            if len(pix) < hd["w"] * hd["h"] * 3:
                return
            if variant is not None and hd["variant"] != variant:
                continue
            yield hd, pix


def pack_output(o: dict) -> bytes:
    traj = [float(v) for v in o["traj_flat"]]
    lp = [float(v) for v in o["long_flat"]]
    return struct.pack(OUT_FMT, MAGIC_OUT, OUT_SIZE, o["seq"], 0, o["t"], o["risk_q"], o["risk_smoothed"], int(o["alert"]),
                       o["speed_mps"], o["n_modes"], o["n_steps"], o["dt"], *o["mode_prob"], o["best_mode"], *traj,
                       o["n_long"], *lp, o["mpb"], o["server_ms"], o["risk_logit"], 0)


# --------------------------------------------------------------------------- continuity
class StreamGuard:
    """Decides when the 8 Hz series broke and the model stream must start again."""

    def __init__(self, jump_blocks: float = 3.0):
        self.jump = jump_blocks
        self.last = None

    def reset(self):
        self.last = None

    def cut(self, hd: dict) -> str:
        last, self.last = self.last, hd
        if last is None:
            return "start"
        if hd["flags"] & FLAG_CUT:
            return "renderer cut"
        if hd["seq"] != last["seq"] + 1:
            return f"frames {last['seq']} -> {hd['seq']}"
        dt = hd["t"] - last["t"]
        if not 0.06 <= dt <= 0.2:
            return f"game time step {dt:.3f} s"
        if math.hypot(hd["x"] - last["x"], hd["y"] - last["y"]) > self.jump:
            return "car jumped"
        return ""


# --------------------------------------------------------------------------- the model
def find_badas3(model_dir: str):
    """Import badas3; when it is not installed, unpack the model repository's code tarball beside it and use that."""
    try:
        import badas3  # noqa: F401
        return
    except ImportError:
        pass
    tars = sorted(glob.glob(os.path.join(model_dir, "code", "badas3*.tar.gz")))
    if not tars:
        raise SystemExit("badas3 is not installed and the model has no code/badas3*.tar.gz: pip install the badas3 library")
    dest = os.path.join(model_dir, ".badas3_src")
    root = os.path.join(dest, "badas3")
    if not os.path.isdir(os.path.join(root, "badas3")):
        os.makedirs(dest, exist_ok=True)
        with tarfile.open(tars[-1]) as tf:
            members = [m for m in tf.getmembers() if not (m.name.startswith("/") or ".." in m.name.split("/"))]
            tf.extractall(dest, members=members)
    sys.path.insert(0, root)
    import badas3  # noqa: F401
    print(f"badas3 from {tars[-1]} (unpacked in {dest}); `pip install {tars[-1]}` installs it for good", flush=True)


def resolve_model(model: str) -> str:
    if os.path.isdir(model):
        return model
    from huggingface_hub import snapshot_download
    print(f"downloading {model} from Hugging Face (cached after the first run)", flush=True)
    try:
        return snapshot_download(repo_id=model, token=os.environ.get("HF_TOKEN") or None)
    except Exception as e:  # offline, not public yet, or a typo: the game drives on without BADAS
        sys.exit(f"cannot get the BADAS model {model!r} from Hugging Face ({type(e).__name__}: {e}). "
                 "Auto Drive keeps driving on its rules and the overlay shows 'BADAS offline'. "
                 "Check the network, the model id (--model or BADAS_MODEL), or pass a local copy with --model <dir>.")


class BadasRunner:
    """BADAS-3 edge over one 8 Hz stream: badas3.streaming.StreamingSession (two phase streams, long ego) plus the
    operating point's alert. push() -> output dict for every frame once the stream is warm (2 s), else None."""

    def __init__(self, model: str, device: str = "auto", fpr: str = "0.05", offset=None, speed_source: str = "sensor",
                 phases: int = 2, precision: str = "bf16"):
        import numpy as np
        import torch
        self.np, self.torch = np, torch
        self.dir = resolve_model(model)
        find_badas3(self.dir)
        from badas3.edge import BADAS3EdgeModel
        from badas3.smoothing import RiskSmoother
        from badas3.streaming import StreamingSession
        if device == "auto":
            device = "cuda" if torch.cuda.is_available() else "cpu"
        self.device = device
        if device == "cpu":
            torch.set_num_threads(max(1, min(8, os.cpu_count() or 1)))
        m = BADAS3EdgeModel.from_pretrained(self.dir, allow_code_mismatch=True).eval()
        if getattr(m, "long_ego", None) is None and os.path.isdir(os.path.join(self.dir, "long_ego")):
            m.attach_long_ego(os.path.join(self.dir, "long_ego"))
        if precision == "bf16" and device.startswith("cuda"):
            m = m.warmup(device)                # trunk bf16, heads fp32 (the evaluation harness's split)
        else:
            m = m.to(device).float().eval()
        self.model = m
        self.cfg = m.config
        bundle = {}
        bp = os.path.join(self.dir, "bundle.json")
        if os.path.isfile(bp):
            bundle = json.load(open(bp))
        offsets = bundle.get("offsets_by_fpr") or {}
        shipped = float((self.cfg.risk.get("logit_offset") or {}).get("stream", -1.8099))
        if offset is not None:
            self.offset, self.op = float(offset), f"offset {float(offset):+.4f}"
        elif fpr in offsets:
            self.offset, self.op = float(offsets[fpr]), f"{float(fpr) * 100:.0f} % validation false alarms"
        else:
            self.offset, self.op = shipped, "shipped"
        self.threshold = float(self.cfg.risk.get("threshold", 0.75))
        self.smoothing = getattr(self.cfg, "risk_smoothing", None)
        self.phases = phases
        self.speed_source = speed_source
        self._RiskSmoother, self._StreamingSession = RiskSmoother, StreamingSession
        self.lock = threading.Lock()   # one model, any number of streams: one tick at a time
        self.smoother = RiskSmoother(self.smoothing, rate_hz=float(self.cfg.fps) / 2 * phases)
        self.session = StreamingSession(m, self.cfg, device=device, is_bgr=False, speed_source=speed_source, phases=phases)
        self.n = 0
        self.dt = float(self.cfg.dt)
        print(f"model {self.dir} on {device} ({precision if device.startswith('cuda') else 'fp32'}), {phases} phase(s), "
              f"speed {speed_source}, alert: offset {self.offset:+.4f} ({self.op}), threshold {self.threshold}", flush=True)

    def reset(self):
        self.session.reset()
        self.smoother.reset()
        self.n = 0

    def new_stream(self) -> "BadasRunner":
        """A stream of its own (session, smoother, tick count) on the same model: one per connected renderer."""
        other = object.__new__(BadasRunner)
        other.__dict__.update(self.__dict__)
        other.smoother = self._RiskSmoother(self.smoothing, rate_hz=float(self.cfg.fps) / 2 * self.phases)
        other.session = self._StreamingSession(self.model, self.cfg, device=self.device, is_bgr=False,
                                               speed_source=self.speed_source, phases=self.phases)
        other.n = 0
        return other

    def push(self, rgb, t: float, speed_mps=None):
        with self.lock:
            return self._push(rgb, t, speed_mps)

    def _push(self, rgb, t: float, speed_mps=None):
        np, torch = self.np, self.torch
        frame = np.frombuffer(rgb, np.uint8).reshape(128, 128, 3) if isinstance(rgb, (bytes, bytearray, memoryview)) else rgb
        st = self.session.push_frame(frame, t, speed_mps=speed_mps if self.speed_source == "sensor" else None)
        if st is None:
            return None
        o = st.output
        logit = float(o.risk_logit[0])
        q = 1.0 / (1.0 + math.exp(-(logit + self.offset)))
        sm = self.smoother.smooth(self.n, q)
        self.n += 1
        traj = o.trajectory_xy[0].float().cpu().numpy()                 # (K, 64, 2) metres, x forward, y left
        logits = o.trajectory_logits[0].float()
        prob = torch.softmax(logits, -1).cpu().numpy()
        K, N = traj.shape[0], traj.shape[1]
        tr = np.zeros((6, 64, 2), np.float32)
        tr[:min(6, K), :min(64, N)] = traj[:6, :64]
        mp = np.zeros(6, np.float32)
        mp[:min(6, K)] = prob[:6]
        lp = np.zeros((128, 2), np.float32)
        nl = 0
        if self.session.long_ego is not None:
            pp = self.session.past_path(None)
            if pp is not None and len(pp):
                nl = min(128, len(pp))
                lp[:nl] = pp[:nl, :2]
        return dict(t=st.time, phase=st.phase, risk_logit=logit, risk_q=q, risk_smoothed=sm, alert=bool(sm >= self.threshold),
                    speed_mps=float(o.speed_head_mps[0]), n_modes=min(6, K), n_steps=min(64, N), dt=self.dt,
                    mode_prob=[float(v) for v in mp], best_mode=int(mp.argmax()), traj=tr, n_long=nl, long_path=lp,
                    traj_flat=tr.reshape(-1), long_flat=lp.reshape(-1))


# --------------------------------------------------------------------------- the service
class Stats:
    def __init__(self):
        self.lock = threading.Lock()
        self.frames = self.outputs = self.cuts = 0
        self.ms = []

    def take(self):
        with self.lock:
            out = (self.frames, self.outputs, self.cuts, self.ms)
            self.frames = self.outputs = self.cuts = 0
            self.ms = []
        return out


def handle(conn, peer, args, runner, stats, all_ms):
    """One renderer: its own stream on the shared model, its own recording."""
    conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    conn.settimeout(None)
    print(f"renderer connected from {peer}", flush=True)
    stream = runner.new_stream() if runner is not None else None
    rec = log = None
    if args.record:
        os.makedirs(args.record, exist_ok=True)
        stamp = time.strftime("%Y%m%d_%H%M%S") + f"_{peer[1]}"
        rec = open(os.path.join(args.record, f"{stamp}.bdrec"), "wb")
        if stream is not None:
            log = open(os.path.join(args.record, f"{stamp}.outputs.jsonl"), "w")
    guard = StreamGuard()
    try:
        while True:
            hd, raw = read_frame(conn)
            t0 = time.perf_counter()
            if rec is not None:
                rec.write(raw)
            with stats.lock:
                stats.frames += 1
            if stream is None:
                continue
            why = guard.cut(hd)
            if why:
                stream.reset()
                with stats.lock:
                    stats.cuts += 1
                if args.verbose:
                    print(f"{peer}: stream restart at frame {hd['seq']} (t {hd['t']:.2f}): {why}", flush=True)
            if hd["w"] != 128 or hd["h"] != 128:
                import numpy as np
                import cv2
                img = np.frombuffer(raw[hd["header_bytes"]:], np.uint8).reshape(hd["h"], hd["w"], 3)
                pix = cv2.resize(img, (128, 128), interpolation=cv2.INTER_AREA)
            else:
                pix = raw[hd["header_bytes"]:]
            out = stream.push(pix, hd["t"], hd["speed"] * hd["mpb"])
            if out is None:
                continue
            out.update(seq=hd["seq"], mpb=hd["mpb"])
            out["server_ms"] = (time.perf_counter() - t0) * 1000.0
            conn.sendall(pack_output(out))
            ms = (time.perf_counter() - t0) * 1000.0
            with stats.lock:
                stats.outputs += 1
                stats.ms.append(ms)
                all_ms.append(ms)
            if log is not None:
                log.write(json.dumps(dict(seq=hd["seq"], t=hd["t"], logit=out["risk_logit"], q=out["risk_q"],
                                          sm=out["risk_smoothed"], alert=out["alert"], speed=out["speed_mps"],
                                          best=out["best_mode"], ms=round(ms, 2))) + "\n")
    except (ConnectionError, OSError, ValueError) as e:
        print(f"renderer {peer} disconnected ({e})", flush=True)
    finally:
        conn.close()
        if rec is not None:
            rec.close()
        if log is not None:
            log.close()
        with stats.lock:
            stats.clients -= 1
            s = sorted(all_ms)
        if s:
            print(f"server time per answer so far ({len(s)}): median {s[len(s) // 2]:.1f} ms, p95 {s[int(len(s) * .95)]:.1f} ms, "
                  f"max {s[-1]:.1f} ms", flush=True)


def serve(args):
    runner = None
    if not args.no_model:
        runner = BadasRunner(args.model, args.device, args.fpr, args.offset, args.speed_source, args.phases, args.precision)
    stats = Stats()
    stats.clients = 0
    all_ms = []
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((args.host, args.port))
    srv.listen(4)
    print(f"listening on {args.host}:{args.port}{' (recording only, no model)' if runner is None else ''}; "
          f"{'one renderer at a time (--single)' if args.single else 'every renderer gets a stream of its own'}", flush=True)

    def reporter():
        while True:
            time.sleep(10)
            f, o, c, ms = stats.take()
            if f:
                ms.sort()
                med = ms[len(ms) // 2] if ms else 0
                p95 = ms[int(len(ms) * 0.95)] if ms else 0
                print(f"{time.strftime('%H:%M:%S')} 10 s: {stats.clients} renderer(s), {f} frames, {o} answers, {c} restarts | "
                      f"server time per answer median {med:.1f} ms p95 {p95:.1f} ms", flush=True)
    threading.Thread(target=reporter, daemon=True).start()

    deadline = time.time() + args.max_seconds if args.max_seconds else None
    srv.settimeout(1.0)
    while deadline is None or time.time() < deadline:
        try:
            conn, peer = srv.accept()
        except socket.timeout:
            continue
        with stats.lock:
            busy = stats.clients
            if not (args.single and busy):
                stats.clients += 1
        if args.single and busy:
            # a second game on this port: refused, said so on both sides (the renderer logs the closed link and retries)
            print(f"refused a second renderer from {peer}: --single and one is connected (start another server with --port, "
                  f"and set [auto_drive] badas_port / GTA2DX9_BADAS_PORT for that game)", flush=True)
            conn.close()
            continue
        threading.Thread(target=handle, args=(conn, peer, args, runner, stats, all_ms), daemon=True).start()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--model", default=os.environ.get("BADAS_MODEL", DEFAULT_MODEL),
                    help=f"local model directory or Hugging Face id (default {DEFAULT_MODEL}; HF_TOKEN for a private repo)")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=47820)
    ap.add_argument("--device", default="auto", help="auto (CUDA when available), cuda, cuda:N or cpu")
    ap.add_argument("--precision", default="bf16", choices=["bf16", "fp32"], help="CUDA: bf16 trunk (default) or fp32")
    ap.add_argument("--fpr", default="0.05", choices=["0.05", "0.10", "0.20"],
                    help="operating point: the offset of bundle.json for this validation false-alarm rate (0.05 shipped)")
    ap.add_argument("--offset", type=float, default=None, help="a logit offset b of your own (overrides --fpr)")
    ap.add_argument("--speed-source", default="sensor", choices=["sensor", "head"],
                    help="trajectory speed: the game's (sensor, default) or the model's own estimate (head)")
    ap.add_argument("--phases", type=int, default=2, choices=[1, 2], help="2: 8 Hz answers (default); 1: 4 Hz, half the compute (CPU)")
    ap.add_argument("--record", default="", help="directory: write every frame received (<time>.bdrec) and the answers")
    ap.add_argument("--no-model", action="store_true", help="record only (standard library only, no answers)")
    ap.add_argument("--max-seconds", type=float, default=0, help="stop after this many seconds (0: run until killed)")
    ap.add_argument("--single", action="store_true",
                    help="one renderer at a time: refuse a second connection (default: every renderer gets its own stream)")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()
    if args.no_model and not args.record:
        ap.error("--no-model needs --record")
    serve(args)


if __name__ == "__main__":
    main()
