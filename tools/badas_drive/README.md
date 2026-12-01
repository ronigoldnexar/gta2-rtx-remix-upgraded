# BADAS service for Auto Drive

`server.py` runs Nexar's **BADAS-3 edge** model (Hugging Face `empiricearth/badas-3.0-edge`) for the
renderer's Auto Drive: collision risk (the emergency brake) and the future ego trajectory (drawn on the
road). The renderer (`gta2dx9.dll`, `dll/src/badas_link.cpp`) sends a 128x128 dashcam frame 8 times a
game second to `127.0.0.1:47820`; the service answers each with the risk, the alert, six 6.4 s
trajectories and their probabilities, the speed estimate and the long past path. Design, protocol,
evaluation and the operating point: `docs/auto-drive.md`, section "BADAS".

Nothing is downloaded or sent anywhere but Hugging Face (the model, once) and localhost.

## Install: Linux (Wine or the Linux port)

```
python3 -m venv ~/badas-venv && . ~/badas-venv/bin/activate
pip install torch --index-url https://download.pytorch.org/whl/cu124   # or cu126/cu128 for your driver; CPU: plain `pip install torch`
pip install -r tools/badas_drive/requirements.txt
huggingface-cli login            # only while the model repository is private
python tools/badas_drive/server.py --model empiricearth/badas-3.0-edge
```

## Install: Windows (native Python + CUDA torch, e.g. the RTX 5090 machine)

```
py -3.12 -m venv %USERPROFILE%\badas-venv
%USERPROFILE%\badas-venv\Scripts\activate
pip install torch --index-url https://download.pytorch.org/whl/cu128    :: RTX 50-series needs CUDA 12.8+ wheels
pip install -r tools\badas_drive\requirements.txt
python tools\badas_drive\server.py --model empiricearth/badas-3.0-edge
```

Allow Python through the firewall only if Windows asks; the service listens on 127.0.0.1 only.

## Run

1. Start the service (it prints `listening on 127.0.0.1:47820`; the first run downloads ~170 MB).
2. Start the game. Auto Drive turns the link on by itself; `[auto_drive] badas=1` in `gta2dx9.ini`
   runs it without Auto Drive (to watch or record). The log shows `badas: connected` and every 10 s
   `badas: latest: ... risk ...` and the capture / round-trip times.
3. The renderer and the service can start in any order; the renderer retries once a second.
4. Several games can use one service: each connection is a stream of its own on the one model (ticks are serialised:
   two games on an L4 host take about 107 ms an answer). `--single` refuses a second game instead (its log says so;
   give it its own `--port` and `[auto_drive] badas_port`).

Options: `--device cuda:1|cpu`, `--fpr 0.05|0.10|0.20` (operating point, default the shipped 5 %),
`--offset B` (your own logit offset), `--speed-source sensor|head` (trajectory speed from the game,
default, or the model's own estimate), `--phases 1` (4 Hz, half the compute: a CPU fallback),
`--record DIR` (keep every frame received, for `eval_clips.py`), `--port`.

## Tools

- `replay_client.py`: plays a recording or noise frames to the service over the same protocol and
  measures the round trip (testing without the game).
- `flipdetect.py`: finds frames of a screen recording that do not belong between their neighbours (a flipped or
  foreign frame), e.g. `python flipdetect.py out/<run>/game.mp4 flips/`.
- `eval_clips.py`: replays recordings through the service's own path and scores risk (impacts from the
  car's damage counter) and trajectory (against the car's actual path). `docs/auto-drive.md` has the
  numbers.
- Without the model at all: `GTA2DX9_BADAS_MOCK=1` makes the renderer invent plausible outputs.

## Latency (measured)

The L4 test host (L4, Xeon, Wine): 54 ms model step (CPU-bound: kernel launches), 60-64 ms per answer in the
service, 66 ms round trip in the renderer's log. A faster desktop CPU and GPU (the 5090 machine) should
be well under that; anything under 125 ms keeps up with the 8 Hz stream.
