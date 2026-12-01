#!/usr/bin/env python3
"""Stand-in for the renderer: plays a recording (*.bdrec) or synthetic frames to server.py at 8 Hz over the same TCP
protocol and measures the round trip (frame sent -> answer received). For testing the service without the game.

    python replay_client.py --rec out/rec/20261201_090739.bdrec      # a recorded drive, real time
    python replay_client.py --synthetic 200                           # grey noise frames, 25 s
"""
import argparse
import socket
import struct
import sys
import threading
import time
import os

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from server import FRAME_FMT, FRAME_SIZE, MAGIC_FRAME, OUT_FMT, OUT_SIZE, iter_bdrec  # noqa: E402


def frames(args):
    if args.rec:
        for hd, pix in iter_bdrec(args.rec):
            yield hd, pix
    else:
        import random
        for i in range(args.synthetic):
            hd = dict(seq=i + 1, flags=1 | (2 if i == 0 else 0), t=(i + 1) / 8.0, w=128, h=128, x=100.0 + 0.5 * i / 8, y=100.0,
                      z=2.0, heading=0.0, speed=4.0, mpb=4.4, damage=0)
            yield hd, bytes(random.getrandbits(8) for _ in range(128 * 128 * 3))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=47820)
    ap.add_argument("--rec", default="")
    ap.add_argument("--synthetic", type=int, default=0)
    ap.add_argument("--rate", type=float, default=8.0, help="frames per wall second (8: real time)")
    args = ap.parse_args()
    s = socket.create_connection((args.host, args.port))
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    sent = {}
    rtt = []
    answers = [0]

    def reader():
        buf = b""
        while True:
            try:
                b = s.recv(65536)
            except OSError:
                return
            if not b:
                return
            buf += b
            while len(buf) >= OUT_SIZE:
                v = struct.unpack(OUT_FMT, buf[:OUT_SIZE])
                buf = buf[OUT_SIZE:]
                seq = v[2]
                if seq in sent:
                    rtt.append((time.perf_counter() - sent[seq]) * 1000)
                answers[0] += 1
                if answers[0] % 40 == 1:
                    print(f"answer seq {seq} t {v[4]:.2f} q {v[5]:.3f} smoothed {v[6]:.3f} alert {v[7]} speed {v[8]:.1f} m/s "
                          f"best mode {v[18]} server {v[-3]:.1f} ms", flush=True)
    th = threading.Thread(target=reader, daemon=True)
    th.start()
    t0 = time.perf_counter()
    n = 0
    for hd, pix in frames(args):
        msg = struct.pack(FRAME_FMT, MAGIC_FRAME, FRAME_SIZE, hd["seq"], hd["flags"], hd["t"], hd["w"], hd["h"], hd["x"], hd["y"],
                          hd["z"], hd["heading"], hd["speed"], hd["mpb"], hd["damage"], 0, 0) + pix
        due = t0 + n / args.rate
        while time.perf_counter() < due:
            time.sleep(0.001)
        sent[hd["seq"]] = time.perf_counter()
        s.sendall(msg)
        n += 1
    time.sleep(1.0)
    s.close()
    if rtt:
        r = sorted(rtt)
        print(f"{n} frames, {answers[0]} answers; round trip median {r[len(r) // 2]:.1f} ms, p95 {r[int(len(r) * .95)]:.1f} ms, "
              f"max {r[-1]:.1f} ms")
    else:
        print(f"{n} frames, no answers")


if __name__ == "__main__":
    main()
