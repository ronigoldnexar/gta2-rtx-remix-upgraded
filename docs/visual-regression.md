# Visual regression harness (QA-REGRESSION, 9 Nov 2026)

The same frames on every run, compared with golden frames using a tolerance learned from
repeat runs. The goal is to catch a real regression (untextured figures, a missing sky, a
greyscale picture, a model gone, a camera change, undrawn magenta) without flagging the
street's own life. Run it before you commit anything that changes what the 3D views draw.

## Use

```
# before committing: capture from YOUR private stage (your working-tree build) and diff
tools/vreg/vreg.sh stage ~/gta2-linux/stage_<you>
# a committed revision (built in a /tmp worktree into a private stage), or a commit of one branch
# cherry-picked onto the buildable tip of another
tools/vreg/vreg.sh check <rev>
tools/vreg/vreg.sh check 16fcaf8+aa7d383
# diff an existing capture again (e.g. after reseeding)
tools/vreg/vreg.sh diff out/<run>
# new goldens, after an intended visual change has been reviewed: 3 captures of <rev>
tools/vreg/vreg.sh seed <rev> 3
```

Set `GTA2_GPU` to your GPU. A capture takes one game slot for about 4-6 minutes and is queued
through `gamerun/runq.sh`. It runs on its own CPU set (`10*GPU .. 10*GPU+9`, or `VREG_CPUSET`),
because runq otherwise pins it to `GAME_CPUSET` (0-4). The result is in
`out/<run>/vreg_report/report.md`, with a sheet (golden | run | changed tiles in red) for every
WARN/FAIL shot. The exit status is 1 if any shot FAILs.

**Your stage must have the regression camera.** It is present in any build of this tree from
the commit that added `dll/src/regress_cam.cpp` on. `check` builds older revisions with it
injected (`tools/vreg/inject_hook.py`).

## What is captured (`tools/vreg/shots.json`, `linux/docker/vreg_capture.py`)

Downtown (wil), the lighting clock held at 12:30 with a clear sky (`SETTINGS_SED`
`Paused=1, StartHour=12.5, ClearSky=1`), 1280x720, no video:

- `spawn_classic`, `spawn_third`, `spawn_first`: at the spawn, with no input except Return and V.
  These are the views' own cameras, so the camera code is under test too. The classic shot
  guards "classic stays byte-for-byte the game's".
- `spawn_portrait_front`: a fixed pose 0.75 blocks in front of the player where he starts (he
  faces north there), looking at his chest, for his textures, clothes and model. (A pose behind
  him lands inside the stair railing.)
  A person is about 0.45 blocks tall, so 1 block is about 4 m.
- 9 points (police HQ, city info, bank, the traffic lights at 120,152, Yakuza, the raised w03
  street, m37, restart1, Loonies). Each is reached by developer warp
  (`GTA2DX9_SCENE_NO_CAR=1`), and each has 3 fixed poses:
  - `chase`: 3 blocks south-east, 2.6 up, looking at the point;
  - `street`: 1.6 up (a first-floor window) looking north up the street, so facades and sky;
  - `high`: 7 west and 7 up looking east and down.

  These are scene views: after a warp the player himself is not drawn (see "Findings").

  The fixed poses come from `GTA2DX9_REGRESS_CAM=<file>` (`dll/src/regress_cam.cpp`): while the
  file holds `cam ex ey ez tx ty tz fov` in game coordinates, the street views draw from exactly
  that eye. It does nothing without the environment variable. It only applies after a view
  transition has finished, and never in the classic view.

That gives 31 frames in total. `out/<run>/vreg.jsonl` records where the player landed for each
frame. A shot whose warp landed elsewhere than the golden's is reported SKIP (a game-state
difference, not a rendering one).

## The comparison (`tools/vreg/vreg_diff.py`)

- Frames are reduced to 320x180 with a box filter (sub-pixel jitter and shimmer average out) and
  cut into 16x9 tiles.
- Each tile gets three distances:
  - `pix`, the mean absolute pixel difference (a changed model, texture or shadow);
  - `mean`, the largest per-channel difference of the tile's mean colour (a tint, a lighting or
    fog change);
  - `detail`, the relative change of the tile's fine detail (mean |Laplacian| at 640x360), for
    sharpness and grain.
- A golden set keeps **every sample** of a shot (3 runs of one build). A run's tile distance is
  its smallest distance to any sample, so a car or a person present in one sample is matched by
  another.
- **Noise per tile** comes from leave-one-out: each sample is compared with the others the same
  way, and the largest of those distances is the tile's noise. A tile is changed when its
  distance is above `max(floor, 1.25 x noise + margin)`. The floors are pix 0.045, mean 0.035 and
  detail 0.30; the margins are 0.015, 0.012 and 0.08.
- **Verdict per shot:**
  - FAIL: more than 12 % of tiles changed (18 of 144), or a global check trips: frame missing;
    black; magenta pixels where the golden had none; chroma under half the golden's (colour
    drained); or mean brightness outside the golden range by 0.08.
  - WARN: more than 5 % of tiles changed (8 tiles).
  - PASS: otherwise.
- `seed` runs the same leave-one-out as a self-check and prints how many samples would WARN or
  FAIL against the others. That figure is the false-alarm rate of the tolerance on that build.

Goldens and frames are game art. They stay outside git under `<workspace>/vreg/goldens/<rev>`
(`goldens/current` is the set in force), with `manifest.json` (revision, sample hashes, landing
points) and `noise.json` (per-tile noise).

### What it can and cannot see (measured on 9 Nov, below)

- Sees: models appearing, disappearing or changing size; texture swaps; lighting, fog and sky
  changes; colour drain; undrawn magenta; and HD tiles missing or replaced, when they are within
  a few blocks of the camera.
- A third tile measure, `detail` (the mean |Laplacian| of the 640x360 grey image, compared
  relatively), catches sharpness and grain changes that the reduction averages away. Its floor
  is a 30 % relative change.
- Weak: tile texture far from the camera (at 20+ blocks, HD and the game's own tiles are nearly
  the same at any resolution). Pedestrians and traffic are only seen where they happen to be in
  frame, and the street is quiet at 12:30, so a crowd regression may slip by. The spawn portraits
  look at the player himself. In `spawn_third` the views' own chase camera settles at a slightly
  different orbit each run, so that shot only catches large changes.
- Not covered: motion (animation, camera feel), Remix, other districts, night.

## Calibration and results (9 Nov 2026)

Goldens: `16fcaf8` (camera-modes after MERGE-RECONCILE, the last revision that builds; see below)
with its tracked models over the 8 Nov `repo/stage` art. Captures took 175-190 s of game time
each. Queue waits were 5-25 minutes, because the governor's 8-CPU thresholds pause runs on the
96-CPU host (issue #10).

| Run | Result | Reading |
|---|---|---|
| 2 clean runs, sky clock free | 0 false alarms of 60 leave-one-out, but the street shots had 31-92 noisy tiles (clouds follow the host's uptime) | led to `RegressClock` |
| clean runs a-c, clock held | leave-one-out 0 of 90; noisy tiles 0-3 per shot except `spawn_third` (59, the chase camera's settle) | tolerance mostly at the floors |
| held-out clean runs d, e (against a-c) | each PASS 29, WARN 1, FAIL 0 (`spawn_first`: the SAVES neon border in another phase; `spawn_third`: camera settle) | false alarms stay WARN; d-k then joined the goldens |
| **goldens in force: 11 clean runs a-k** (`goldens/16fcaf8_v4`) | leave-one-out **0 WARN/FAIL of 333** samples | |
| CONTROL: sky off (`[sky] enabled=0`) | FAIL 30 of 31 (the spawn portrait was not in that run); the classic view PASSes (it draws no sky) | gross change, caught everywhere it should be |
| CONTROL: no HD tiles | FAIL 15, WARN 7, PASS 9 | subtle change caught near the camera; far shots pass |
| `16fcaf8`+2d6b038+8ba42ea (QB-13 audio, QB-20 locomotion) | PASS all 30 scene shots | no visual regression |
| ...+aa7d383 (QB-36 booth)+1f5b243 (QB-9 density)+294fdc2 (CROWD)+36b4ce8 (ASSET-PEDS), 3 separate runs | each: FAIL 1, `spawn_first`, 22 tiles: the phone booth smaller and further away; the player's portrait PASSes | **QB-36's intended change**, found and localised; the bisect puts it at aa7d383 |
| ...+b648111 (ASSET-BUILDINGS, photo tiles), `repo/stage` art | the same booth FAIL only | the DLL change alone draws nothing new (no `photo/` folder in the stage) |
| same, workspace `assets/` art (`VREG_ART=assets`: what the next restage ships) | FAIL 4 (`m37_chase` roof tile softer and smudged, `lights23_chase`, `spawn_first`), WARN 3 (`policehq_chase`, `spawn_third`, `spawn_classic`: the plaza paving is smoother **in the classic view**) | the photo tiles change the look, including the classic view: for the ASSET-BUILDINGS owner and a reviewer to accept or not before the restage |

## Reseed of 9 Nov 2026 (QA-RESEED, goldens `48a9b58`)

The goldens of `16fcaf8` predated the day's accepted work. One capture of `48a9b58` against them:
PASS 22, WARN 4, FAIL 5 (not the 30 of 31 first reported; the classic and most scene shots held).
Every pair was looked at (sheets in `out/vreg_48a9b58_1109_142048/vreg_report/`, not in git):

| Shot | Difference | Verdict |
|---|---|---|
| `spawn_classic` | none (0 tiles) | the classic view is byte-for-byte as before |
| `spawn_third` (FAIL, 125) | the chase camera sits behind the player, who is now drawn full figure; the old golden had a far orbit | accepted: f4b5544 (boom as a rate-limited state), 48a9b58 |
| `spawn_first` (FAIL, 73) | smaller phone booth, an orange objective arrow with distance, a passing pedestrian beside the eye in 2 of 5 captures | accepted: aa7d383 (booth), af1dc60 (objective markers); the pedestrian is crowd (294fdc2, 36b4ce8), not a fixed element |
| `spawn_portrait_front` (FAIL, 48) | the player wears a dark shirt and jeans instead of the striped shirt and shorts; the mailbox is a post box | accepted: 36b4ce8, ceb9ff9 (ped outfits), fd2d678 (post box) |
| `lights23_chase` (FAIL, 37), `lights23_street` (WARN) | road paint re-authored (clean lane dashes, readable SLOW text, crosswalks), asphalt tone-matched across tiles | accepted: 89a990c, c69c620 |
| `cityinfo_chase`, `policehq_chase` (WARN) | objective arrow and distance label added; lamp posts moved to the kerb; paving tone | accepted: af1dc60, c2bdb0c, b648111 (street views only since 9edb1cf) |
| `m37_chase` (FAIL, 47), `m37_street` (WARN) | the roof and brick wall are softer, lower contrast, with paler mortar than the plain HD tile | **looks wrong**: defect `pm-photo-tiles-roof-and-brick-softer-than-plain-hd` filed in `defects/open/` (photo tiles of b648111/8861319) |
| all other shots | PASS, 0-7 tiles, with the objective arrow in frame | no change |

The goldens in force are now `goldens/48a9b58`: **5 clean captures** of that build (155 samples), leave-one-out
**0 WARN/FAIL of 155**. A fresh capture of the same build against them is PASS 31 of 31 (WARN 0, FAIL 0, no SKIP). The m37 shots are seeded
as they look today (the soft roof): when the defect is fixed, reseed those two shots on purpose.
`goldens/16fcaf8_v4` is kept beside it. Use `vreg.sh seed <rev> 5` for the next reseed.

Findings:

- **After a developer warp the player's own figure is not drawn in the 3D views.** The
  regression camera frames the point where he stands, and the city sweep's natural third-person
  frames after a warp show the same: other people are drawn, he is not. A small marker stays at
  his feet. This was not looked into further (live_geometry's owner); it limits every warp-based
  tool (sweep, regression), not normal play as far as is known.
- Not testable directly: the tip of `night-skills-2026-11-09` (from `14ae447` to `b648111`) does
not compile. `dll/src/beats.cpp` (in the WIP snapshot `14ae447`) calls `Hud3dGameText`, which
only exists on camera-modes (`4227371`, QB-17/18 hud3d hunks). Each commit was therefore tested
cherry-picked onto `16fcaf8` (`vreg.sh check 16fcaf8+<commit>...`). The only conflicts were in
`package/gta2dx9.ini` text; the stage takes its ini from `repo/stage`.

## Classic after a V cycle (FIX-CLASSIC, pm18, 9 Nov 2026)

The classic view must come back byte-for-byte after classic > third > first > classic. The vreg
`spawn_classic` shot never presses V, so this A/B covers it:

```
cp tools/keys_classic_vcycle.sh ../gamerun/
STAGE=<private stage> GTA2_GPU=<n> GTA2_DIRECT_KEYS=1 FPS=0 INI_SED='s/^scene_key=.*/scene_key=F10/' \
  gamerun/pm_grun.sh <run> 120 keys_classic_vcycle.sh -e GTA2DX9_SCENE_NO_CAR=1 [-e GTA2DX9_LOG_CLASSIC_CAM=1]
python3 tools/classic_ab.py out/<run> 'fc_*_pre.png' 'fc_*_r1post.png' diff.png   # vreg venv: numpy, pillow
```

`classic_ab.py` keeps only the pixels that hold still through all 8 pre frames and all 8 post frames
(traffic and people drop out) and counts how many of them differ between the two windows. The
answer must be 0 apart from the edges of a car that stopped in one window.

Findings:
- The view switch logs `view: tile set street (photo/road)` / `classic (plain HD)` with its frame.
  The photo/road tiles stay bound for the whole 1.4 s move back (sky blend > 0). Near the end of
  that move the camera already looks like classic, so a shot taken then shows crisp
  re-authored markings, and the settled view (plain HD set) looks softer. That is the move's tail,
  not a change to classic.
- The real residue was the classic camera's smoothing filters (follow position, ground height,
  zoom). A float exponential filter stops a few ULPs short of its target, and where it stops
  depends on its history. Before the cycle the camera sat 0.0001 tiles off; after it, the zoom
  was one ULP out. About 118k still pixels then differed by 1-2 levels. The filters now land
  exactly on their target within `kCameraSnap` (1e-3 tiles, about 0.1 px) (world_view.cpp).
  `GTA2DX9_LOG_CLASSIC_CAM=1` logs the inputs as hex floats every 15 frames.
- A long warp leaves the game's own camera panning for 10-20 s; pass `-e PRE_WAIT=22` so the pre shots are settled
  (every pre frame identical apart from traffic).
- The same A/B, 9 Nov, also cleared three classic-side questions: rule-placed props and trees
  (plaza 198.5,188.5: 0 differing still pixels), the player's car colour under the identity record (ste
  scene car: no differing pixel on it), and the game's subtitle with the modern HUD on vs off
  (`tools/keys_classic_subtitle.sh`, bil opening subtitle: every distinct subtitle crop byte-identical).

## Reseed of 9 Nov 2026, second (QA-RESEED-2, goldens `e93b53c`)

The goldens of `48a9b58` flagged intended changes (one check of `e93b53c` against them: PASS 23, WARN 4, FAIL 4,
0 faults). Every WARN/FAIL sheet was looked at (not in git). All changes are explained by commits after `48a9b58`;
`spawn_classic` was identical (0 tiles). Nothing was refused.

| Shot | Difference | Explained by |
|---|---|---|
| `spawn_classic` | none | classic is byte-for-byte unchanged |
| `bank_chase` (FAIL, 70) | the camera now sits against a wall and a roof edge instead of looking across the roof | d33b659 (street-view camera collides with the mesh), 2cc716a (roofs and overhangs closed) |
| `spawn_third` (FAIL, 64) | chase camera closer behind the player; soft contact shadows under him and the booth; the game's orange target arrows gone | 63f51e5, e93b53c (the move into a street view aims at him), aafde55 / 33c34be (contact shadows), 2fd8c7d / 8d78e89 (arrows dropped in street views) |
| `spawn_portrait_front` (FAIL, 22) | contact shadow under his feet; the post box smaller and at figure scale; arrows gone | aafde55, 33c34be, a062ae0 (props at human scale), 2fd8c7d |
| `raised_w03_high` (FAIL, 22) | the band above the horizon shows sea instead of flat pale sky | d2bbf01 (sea apron past the map edge, haze band) |
| `lights23_chase`, `_high`, `_street`, `cityinfo_street` (WARN, 8-13) | shadow tone on the road and a passer-by in frame, arrows and distance labels gone | aafde55, 33c34be (contact shadows), 2fd8c7d, 8d78e89 (arrows) |

Goldens in force: `goldens/e93b53c` (3 captures of that revision, 93 samples; the directory has no `_vN` suffix),
leave-one-out **0 WARN/FAIL of 93**. The check run re-diffed against them: PASS 31 of 31. The m37 shots are still seeded
with the soft roof (defect `pm-photo-tiles-roof-and-brick-softer-than-plain-hd` is open); reseed them when it is fixed.
Shots: `spawn_classic`, `spawn_third`, `spawn_first`, `spawn_portrait_front`, and `chase`/`street`/`high` for policehq,
cityinfo, bank, lights23, yakuza1, raised_w03, m37, restart1, loonie (31). The older `48a9b58` goldens are kept.

## Reseed of 9 Nov 2026, third (QA-RESEED-3, goldens `afb3cb6`)

Captured from the live stage built from `afb3cb6` (3 captures, GPU 4). One check against the `e93b53c` goldens: PASS 23,
WARN 4, FAIL 4, 0 faults; the other two captures gave the same 8 shots (tile counts within 2). Every changed pair was
looked at (sheets not in git). `spawn_classic` was identical (0 tiles). Nothing was refused.

| Shot | Difference | Explained by |
|---|---|---|
| `spawn_classic` | none | classic is byte-for-byte unchanged |
| `spawn_third` (FAIL, 125) | the camera now stands off and looks at the whole hero on level ground, with the staircase, the sign and sky in frame; the old golden had him cut off at the bottom edge | 814fa7e, 270cd8f (FIX-CAMERA-3/4: whole figure, boom solved against the mesh, swings round before it rises) |
| `spawn_first` (FAIL, 20-22) | his fists at the bottom edge; the lamp post beside the booth is gone; a passer-by in the booth's doorway in some captures (crowd, not fixed) | aec5a8c (FIX-FP-2 fists), 3fe51b5 (props), crowd |
| `spawn_portrait_front` (WARN, 8-10) | a tree model top right instead of the dark pyramid; the minimap is rotated | b0d1d3f (FIX-WORLD-5 map trees); the minimap follows the boom swing of 270cd8f (not verified further) |
| `restart1_chase` (FAIL, 29), `restart1_street` (FAIL, 19) | the pyramid trees are rounded leafy tree models; the street view's sky has white cloud puffs in place of grey-brown smudges | b0d1d3f, 211bd69 (volumetric canopies), 50e3a57 (white clouds) |
| `lights23_chase/_street/_high` (WARN, 9-14) | crosswalk and asphalt tone, cloud tone at the top of the street shot, a passer-by | 211bd69 (road paint classes), 50e3a57 |

The night-light commits (d57f211, c836ec7) do not show: the clock is held at 12:30. Goldens in force: `goldens/afb3cb6`
(3 captures, 93 samples, leave-one-out 0 WARN/FAIL of 93); a re-diff of capture 1 against them: PASS 31 of 31. The m37 shots
still carry the soft roof (defect `pm-photo-tiles-roof-and-brick-softer-than-plain-hd`). `goldens/e93b53c` is kept.

## Reseed of 14 Nov 2026 (LIGHTING-V1, goldens `4b7bd2ff`)

LIGHTING-V1 (7ebf9571, staged with the effects-ini restage fix as `4b7bd2ff`) changes every street-view shot on purpose:
`[visuals] enabled=1` ships (the play stage already ran it) and with it `[sky] follow_clock=auto` follows the clock in
the plain renderer, so the held 12:30 now has a noon sun with sun shadows where the old goldens had the fixed 24 deg
afternoon sun without the passes. One capture of the lighting stage against the `e93b53c`-era goldens: PASS 1, FAIL 30,
0 faults; `spawn_classic` identical (0 tiles); every FAIL looked at is the look change (`spawn_third` sheet: the
passes' shading and the noon sun). Reviewed and approved by the coordinator (gates A-C) before the reseed.

Goldens in force: `goldens/4b7bd2ff` (5 captures of the staged `4b7bd2ff`, 155 samples), leave-one-out
**0 WARN/FAIL of 155**. Branches that still carry the old look (or build on a camera-modes before 7ebf9571) will FAIL
the street-view shots against these: rebase first.

## Reseed of 1 Dec 2026 (goldens `849f8a79`)

The 14 Nov goldens (`4b7bd2ff`) no longer caught 3D regressions. camera-modes `849f8a79` on its own failed 28 of
31 shots against them, so every check was red. Since 14 Nov the following have landed:
- the lighting play look (dde1b9b3);
- kit texture density;
- stair railings;
- the respect meters in the game's sprites;
- the car and person hold-until-ready (HITCH);
- the camera boom and near-lens fade fixes;
- the first-person arms fixes.

New set: `goldens/849f8a79`. It is **5 clean captures** of a stage built from `849f8a79`
(`build_stage.sh`, GPUs 2/3/5/6/7), 155 samples. Leave-one-out self-check: **0 WARN/FAIL of 155**.
`goldens/current` now points at it; `4b7bd2ff` is kept beside it.

Every shot was reviewed side by side, old | new | |diff| (sheets: `out/vreg_reseed_849f8a79/cmp_*.jpg`). Most
differences are the intended changes above:
- finer brick and facade texture (kit density): bank, lights23, loonie, yakuza1, m37;
- new railings on stairs and ledges: policehq, raised_w03, restart1_high;
- shop signage and roof flags on facades;
- the HUD's respect meters in the game's sprites, and the objective chevron (every street shot);
- a phone box faded at the lens in `spawn_third`, whose camera framing also moved with the boom changes.

`spawn_classic` differs only in the walking people's animation frames.

**Changes that look like regressions, not intended fixes. These are baked into the new goldens, so each one
should be confirmed or fixed:**
1. **Green-yellow band on the horizon** (`raised_w03_chase`, `raised_w03_street`). Where 14 Nov had a pale sky
   haze, a saturated green-yellow strip now sits along the far horizon. Likely the dde1b9b3 lighting look's
   fog/sky colour at distance.
2. **People and cars missing right after a warp** (`cityinfo_chase`, `cityinfo_street`: the pedestrians on the
   pavement; `restart1_high`: the taxi on the road). They were drawn on 14 Nov and are absent in all 5 new
   captures. Consistent with the hold-until-ready (QA5090-HITCH4) keeping figures and cars back for longer than
   the shot's settle time. A visible pop-in after a warp or respawn.
3. **First-person fists out of frame** (`spawn_first`). On 14 Nov the fists were raised in view; now only the
   knuckles show at the bottom edge. Check the FIX-FP-ARMS lift (4c) against the default (day, unarmed) pose.
4. **A tall flat teal wall** (`yakuza1_chase`) fills the right third of the frame, where 14 Nov looked past
   the building to the street. It may be a kit facade placed at the wrong height or on the wrong side of the
   block.
5. **A grey box on a roof** (`cityinfo_high`): the info building's teal roof has a flat grey block on it.
   It may be a kit rooftop piece with no texture.
6. **A street prop missing** (`m37_street`): the blue mailbox at the foot of the wall is not drawn (props
   hold-until-ready, or the prop set).
7. **The mini-map at m37 draws something else** (`m37_*`). The warp landed on the same spot both times (8.5,
   70.95, level 4, from `vreg.jsonl`), but the disc now shows a dark block where 14 Nov showed the road. This is
   at the map's west edge. It is in the HUD only, not the 3D view.

### Follow-up of 1 Dec: items 1, 6 and 7

A/B captures of only the `raised_w03` and `m37` points (`VREG_SHOTS=out/vreg3_shots.json`): before = the `849f8a79`
stage (`out/vreg3_before`), after = `1fea8ce4` (`out/vreg3_after`, side-by-side crops `cmp_haze_chase.png`,
`cmp_haze_street.png`, `cmp_mailbox.png`, before on top).

1. **Green-yellow horizon band: a bug, fixed (VREG-HAZE, e06638b6).** Not a sunset look: the clock is held at
   12:30. Not dde1b9b3 either. The DISTRICTS grade multiplies the fog and horizon colours per district
   (`wil.dstyle`: `downtown_corporate` fog 0.9 0.97 1.1, `downtown_core` 1.08). The noon haze's blue is 0.93, and
   0.93 x 1.1 = 1.02 -> 261, which `D3DCOLOR_XRGB` masks to 5: `D3DRS_FOGCOLOR` became yellow-green and the far city
   faded into it (a far pixel (146,197,3) before, (147,199,241) after). The fog colour and the ambient are now packed
   saturated, and the graded fog and horizon clamped to 1. After: the pale haze of the 14 Nov goldens.
6. **The m37 mailbox: a bug, fixed (VREG-MAILBOX, 1fea8ce4).** The prop is still placed (`DrawProps`' wall rule, 0.40
   toward the wall, its back ~0.10 off the map's wall). The facade kit (on by default since 42a4acdf) stands that wall's
   plinth and piers 0.185-0.195 proud, so the kit hid the mailbox and left a sliver of its door. With the kit stream
   loaded, wall props (mailbox, bin, bench, hydrant) keep their back 0.20 off the map's wall. After: the mailbox stands
   in front of the wall again.
7. **The m37 mini-map: intended, no change.** The disc's content is the same map. The old disc turned 36 deg
   matches the new one to 0.4 grey levels (mean, ring 14-60 px round the player). The disc is heading-up by the
   street camera's yaw (`ViewCameraAngles`). The regression camera overrides only the drawn eye, not that yaw. So the
   disc shows the chase camera's heading under the fixed pose. Since the boom changes, that camera settles behind
   the player after the warp (yaw 0, he faces north, his arrow points up). On 14 Nov it was 36 deg off. The "dark
   block" at the west edge is the block west of him, which comes into the disc's left side when north is up.

The goldens `849f8a79` still hold the band and the hidden mailbox: reseed `raised_w03_*` and `m37_street`
(or the whole set) at the next reseed.

## Partial reseed of 1 Dec (`goldens/849f8a79+c135a2f1`), and the cityinfo crowd

The 849f8a79 reseed listed "pavement people missing after the warp" (`cityinfo_chase`, `cityinfo_street`) as a
likely regression. It is not one: **whether people stand on that pavement at the shot is random per capture, at
every revision**. From the frames themselves (crops of the two shots, every capture in out/ since 11 Nov):

| captures | with people at cityinfo |
|---|---|
| 11-13 Nov, 25 captures of various stages | 3 (pedsvar4, citymap 22:17, seed_2e077285_1) |
| 4b7bd2ff goldens (5) | 2 (samples 0 and 4) |
| other 14 Nov captures (10) | 1 (lighting 09:27) |
| 17 Nov - 1 Dec, before the reseed (8) | 2 (pedpop_off, adviz) |
| 849f8a79 goldens (5) | 1 (sample 4: three people) |
| 5376810e, 849f8a79+holds on/off, nokit, kit9 (6) | 0 |
| c135a2f1 (5) | 1 (capture 2: three people) |

So the 14 Nov goldens had people in 2 of 5 and the 849f8a79 goldens in 1 of 5; the side-by-side review compared
sample 0 with sample 0. Nothing to bisect. The holds-off A/B (`GTA2DX9_FIRST_USE_HOLD=0`) and 5376810e (before the
first-use holds) show the same empty pavement. A golden set needs at least one crowd sample for these two shots,
or a capture with people FAILs: 849f8a79's set and c135a2f1's each have one, and seed_849f8a79_5 (people) PASSes
against the merged set.

The reseed takes only these shots from 5 captures of camera-modes c135a2f1 (`out/vreg_head_c135a2f1_1..5`,
leave-one-out 0 of 155), the rest stays 849f8a79's (`tools/vreg/merge_goldens.py`: the pngs, manifest entries and noise of the named shots;
`manifest.json` "partial" names the shots):
- `raised_w03_chase`, `raised_w03_street`: the green-yellow horizon band is gone (07be0fa8); the pale haze is back as
  on 14 Nov. Builds with the band now FAIL `raised_w03_chase` (27 tiles) and WARN `_street`: that is the point.
- `m37_street`: the blue mailbox is back (07be0fa8).
- `cityinfo_chase`, `cityinfo_street`: same look, new samples (one with people).
Not reseeded: `yakuza1_chase` (the tall teal wall is still there at c135a2f1, so it stays a finding; the current
golden already has it), `cityinfo_high` (the grey roof box, item 5, unchanged), `spawn_third` (WARNs 9 tiles in 2 of
5 head captures, the chase camera's settle, as before).
Check of a head capture against the merged set: PASS 30, WARN 1 (`spawn_third`).
