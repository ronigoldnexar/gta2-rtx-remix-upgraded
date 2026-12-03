# Auto Drive with BADAS-3 edge: a self-driving player car, a collision-risk safety layer and a Reality-View-style visualisation

> Draft. Open when `empiricearth/badas-3.0-edge` is public on Hugging Face (planned ~3 Dec 2026). Before opening:
> fill in the model's licence from its card, attach the demo video and stills, and re-run the checklist at the end.

## What this adds

**Auto Drive.** At the wheel, press **J** (or press J on the open city map, M, at the cursor). The player's car
drives itself to the waypoint or mission target over the level's road graph:
- it keeps to the right-hand lane and the one-way arrows;
- it stops at the game's own traffic lights and gives way at junctions;
- it keeps a gap to traffic and stops for people.

Auto Drive presses only the keys a player would (Up, Down, Left, Right, Space), so the game's own physics
drive the car. Any arrow key hands the car back. In the test drives 57 of 63 legs (20.9 km) arrived in the
three districts. The last build drove 17 of 18. Details are in `docs/auto-drive.md`, "Core".

**BADAS-3 edge as the safety layer.** Nexar's BADAS-3 edge model (29.1M parameters, 128 px at 8 fps,
collision risk plus a six-mode 6.4 s ego trajectory) watches the road from a dashcam on the car. It does not
drive. It does three things:
1. **Brake.** A full brake only when the model's alert is set **and** the car's own perception sees a car
   or obstacle in the lane within the stopping distance, above 2 m/s (`badas_brake_risk`, `badas_brake_min_mps`).
2. **Caution.** Otherwise, while the smoothed risk is at least 0.5, Auto Drive eases off: the speed target
   is capped at 50 % (`badas_caution_risk`, `badas_caution_cap_pct`). The model's false alerts in free road
   cost speed, never a stop.
3. **Show.** The model's best predicted trajectory is drawn on the road as the path band, and its risk
   colours the band and the HUD.

**The visualisation (AD-VIZ).** It follows the composition of a modern in-car "reality view", in the BADAS
palette. It uses no product's logos, names or fonts.
- **Camera.** Auto Drive's camera sits ~8.5 m behind and ~5.5 m up, pitched ~19 degrees, with the car in
  the lower middle third.
- **Band.** A wide, flat mint band lies on the road from just behind the car. It is the model's best mode,
  blended into the route. It turns amber, then red, with the risk, and on an alert shortens to the stopping
  point.
- **Around the band:**
  - faint lines for the other five modes;
  - a thin violet past path;
  - a red ring on the vehicle or person driving the risk;
  - a **BRAKING** pill when Auto Drive brakes for BADAS.
- **HUD:**
  - speed, a MAX box and the next turn;
  - the clock;
  - a trip card: arrival time, minutes and km left, End Trip with J;
  - a BADAS panel: risk gauge, predicted intent, a 10 s risk sparkline with the alert threshold, and
    "BADAS - collision anticipation".
- **Renderers.** It renders in the plain D3D9 renderer and under RTX Remix. Under Remix it uses opaque,
  textured Remix API meshes with low emission; see `docs/auto-drive.md`, "Two renderers".

**Nothing changes while Auto Drive is off.** The feature ships off (`[auto_drive] enabled=0`), and the
classic top-down view is unchanged (vreg `spawn_classic`: 0 changed tiles).

## Architecture

```
gta2.exe + gta2dx9.dll (render thread)                       tools/badas_drive/server.py  (Python, CUDA or CPU)
 ├─ auto_drive.cpp   route, speed plan, keys  ◄── risk ──┐
 ├─ ad_viz.cpp       band, HUD, camera        ◄── traj ──┤      model: empiricearth/badas-3.0-edge
 └─ badas_link.cpp                                       │      (downloaded from Hugging Face by id, cached)
      dashcam pass every 1/8 game s: 128x128 RGB ──► TCP 127.0.0.1:47820 ──► StreamingSession, 2 phase streams
      BadasLatest() ◄──────────────── answers: risk, alert, 6 x 64 trajectory, probs, speed, past path
```

- The link is local only (127.0.0.1). Nothing leaves the machine except the one-time model download from
  Hugging Face.
- The render thread never waits on the socket. A client thread sends the newest frame and takes the answers.
- **When the service is missing,** Auto Drive drives on its rules and the HUD shows **BADAS OFFLINE**. The
  service may be down, still warming up (2 s after a cut), unable to download the model, or the link may be
  off. The DLL retries the connection once a second.
- **Cost on the render thread:** about 7 ms per captured frame, about 1.9 ms per game frame. The service
  answers in 60-62 ms median on an L4 (54 ms model step), inside the 125 ms period.

## Install (Windows, NVIDIA GPU with CUDA)

1. Update the game as usual (`update.bat` or the release archive). This adds the `[auto_drive]` section to
   `gta2dx9.ini`. Set `enabled=1` there.
2. Install Python 3.12, then:
   ```
   py -3.12 -m venv %USERPROFILE%\badas-venv
   %USERPROFILE%\badas-venv\Scripts\activate
   pip install torch --index-url https://download.pytorch.org/whl/cu128   :: RTX 50-series needs CUDA 12.8+ wheels
   pip install -r tools\badas_drive\requirements.txt
   ```
3. Start the service:
   ```
   python tools\badas_drive\server.py --model empiricearth/badas-3.0-edge
   ```
   - The first run downloads ~170 MB.
   - It prints `listening on 127.0.0.1:47820`.
   - Allow Python through the firewall only if Windows asks; the service listens on localhost only.
4. Start the game. Get in a car, open the map (M), and press J on a street to drive there.

**Without a CUDA GPU:** `--device cpu --phases 1` runs at 4 Hz. The risk is then coarser; everything else
works.

**Linux / Wine:** the same steps with `python3 -m venv`; see `tools/badas_drive/README.md`.

### Settings (`[auto_drive]` in gta2dx9.ini)

| Key | Default | Meaning |
|---|---|---|
| `enabled` | 0 | Auto Drive on/off |
| `key` | J | start/stop at the wheel; on the open map, drive to the cursor |
| `cruise_kmh` / `turn_kmh` | 55 / 25 | cruise speed and the speed through a square corner |
| `traffic_lights`, `give_way` | 1, 1 | obey the game's lights; give way at junctions |
| `badas_brake_risk` | 0.75 | full brake at this smoothed risk or the alert, with an obstacle in the lane |
| `badas_caution_risk` / `badas_caution_cap_pct` | 0.5 / 50 | ease off above this risk, to this share of the speed target |
| `badas_brake_min_mps` | 2 | no BADAS brake below this speed |
| `badas` | 0 | run the link without Auto Drive (watching, recording) |
| `badas_port` | 47820 | the service's port |
| `badas_mock` | 0 | synthetic outputs from the game (no model), for testing |
| `badas_capture`, `badas_cam_*`, `badas_hfov` | auto, windscreen, 1.40 m, 0.03, -3, 90 | the dashcam (matched to real dashcams; see the docs) |
| `metres_per_block` | 4 | one scale for the whole feature |
| `viz`, `viz_ribbon`, `viz_modes`, `viz_long`, `viz_route`, `viz_hazard`, `viz_hud`, `viz_classic` | 1 | the visualisation's parts |
| `viz_camera` / `viz_camera_key` | 2 / K | 2 the Auto Drive view; K cycles cinematic, low chase, orbit, side, front, off |
| `viz_ribbon_pct`, `viz_remix_*` | | band opacity; Remix emission, line width, lift, fill |

Service options:

| Option | Meaning |
|---|---|
| `--fpr 0.05\|0.10\|0.20` | operating point; default is the shipped 5 % |
| `--device` | e.g. `cpu` |
| `--phases 1` | 4 Hz |
| `--port` | the service's port |
| `--record DIR` | keep the frames for evaluation |

## How well it works in GTA2: honest numbers

All numbers are from in-game footage, scored by `tools/badas_drive/eval_clips.py` against the car's own
damage counter. Full tables are in `docs/auto-drive.md`, "Evaluation on in-game footage", and in
`docs/auto-drive/badas_eval_summary.json`.

**Footage.**
- The camera comparison used 8 paired drives (scripted rams and Auto Drive): 56 impacts and 15.9 min of
  normal driving.
- The first evaluation used 20 drives: 99 impacts and 25.5 min of normal driving, with an earlier camera.

**Rank quality.**
- Clip-level AUROC is **0.855 smoothed, 0.867 raw** with the shipped windscreen camera (90 degrees, own car
  hidden).
- The first, nose-mounted camera scored 0.82.

**Operating points** (smoothed risk ≥ 0.75, windscreen 90 degrees):

| offset | recall | alerts / min, all moving driving | alerts / min, Auto Drive's driving |
|---|---|---|---|
| 5 % (shipped) | 0.30 (alert ~1.7 s before impact) | 1.19 | **0.21** |
| 10 % | 0.46 | 1.95 | |
| 20 % | 0.73 | 6.5 | |

With 56 impacts, a recall is good to about ±0.12.

**The domain gap.**
- On real dashcam benchmarks the same model scores 0.85-0.99 deployed-stream AUROC. In GTA2 it scores 0.86.
- Its 5 % recall here (0.30) is close to its Kaggle recall (0.31) and far below its DoTA recall (0.81).
- So the low-poly synthetic look costs some separation, but the model clearly works on it.

**Trajectory.**
- Under Auto Drive the selected mode beats a constant-velocity line by 13 % at 3 s (ADE 5.5 m) and 11 % at
  6.4 s.
- GTA2's cars brake and corner far harder than real ones, so the errors are large next to real driving
  (minADE6 1-1.3 m on the model card). The band is therefore blended into the planned route.

**Why the brake needs both signals.** At the 5 % point the model alone would brake for about 1 in 3 crashes
and would raise about one false alert a minute. So BADAS confirms and cautions; the core's own obstacle check
decides the stop. In the policy test runs this gave 27 of 27 legs arrived, with every BADAS decision logged
with its reason. Those runs used the link's synthetic risk; the real model is evaluated in the tables above.

## Limitations

- **Domain gap.** These are in-game numbers, not a safety claim. BADAS is a second opinion here, not the
  brake.
- **Remix.** Under RTX Remix the dashcam cannot run a second world pass: that would put every car into the
  path-traced scene twice, and a second camera would trip the Remix camera-cut guard. So under Remix BADAS
  reads the main view in first person only (`badas_capture=auto`), and BADAS under Remix is **untested**. The
  visualisation itself is verified under Remix.
- **Speed head.** The model's own speed reads low on GTA2's stop-go driving. The trajectory uses the game's
  speed instead (`--speed-source sensor`).
- **Capture cost.** The dashcam costs ~1.9 ms per game frame on an L4 host under Wine. The target was under
  1 ms. Native Windows D3D9 is unmeasured.
- **Auto Drive's own open items** (see the docs):
  - narrow three-point turns can touch the kerb;
  - a lane blocked for good is recognised only after 25 s;
  - one cruise speed, since GTA2 has no speed limits;
  - no look behind when changing lanes.
- **Visualisation:**
  - the Remix hazard ring is drawn per frame and can smear under Ray Reconstruction;
  - the classic view shows only a status chip;
  - the camera can sit behind facade geometry the map data does not know about.

## Credits and licences

- **Powered by BADAS-3 edge by Nexar.** Model `empiricearth/badas-3.0-edge` on Hugging Face. Licence: as
  stated on the model card when it is public (**TODO: fill in, currently "other / undecided"**). The weights
  and the `badas3` library are not part of this repository: the service downloads them by id at first run,
  and `badas3` ships inside the model repository.
- The HUD font is Barlow Condensed (SIL OFL 1.1, already in the repo). No other third-party assets are added.

## Checklist before opening

- [ ] The model is public and `server.py --model empiricearth/badas-3.0-edge` downloads it with no `HF_TOKEN`.
- [ ] The licence is copied from the model card into this description and `docs/auto-drive.md`.
- [ ] `git ls-files` contains no weights, no `.tar.gz` and no token (check below), and no internal host
  paths in docs or JSON.
- [ ] A fresh Windows install with the steps above reaches `badas: connected` and draws the band.
- [ ] vreg: `spawn_classic` shows 0 changed tiles; the street views match the release baseline.
- [ ] The demo video and stills are attached (`out/ad_pr/`).

```
git ls-files | grep -iE 'safetensors|\.pt$|\.bin$|\.onnx|\.tar|\.tgz|bdrec'      # expect nothing
git grep -nE 'hf_[A-Za-z0-9]{20,}|HF_TOKEN='                                      # expect only the env lookup in server.py
```
