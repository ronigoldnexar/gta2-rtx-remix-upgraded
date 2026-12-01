# Auto Drive (AUTO-DRIVE, Dec 2026)

The player picks a destination and his car drives there by itself: along the roads, in the right-hand
lane, keeping the one-way arrows, stopping at the game's red lights, giving way at junctions, keeping a
gap to the traffic and stopping for people, while the player watches (any view). A BADAS collision-risk
model can override it with a full brake (its own module; the hook is here).

## Core: route, speed plan, controls

Code: `dll/src/auto_drive.{h,cpp}` (called once a frame from `world_view.cpp` right after
`CityMapUpdate`), the key filter in `dll/src/view_modes.cpp` (`ViewSetAutoDriveKeys`,
`ViewPhysicalArrows`), the map hooks in `dll/src/city_map.cpp` (`CityMapLevel`, `CityMapWaypoint`,
`CityMapTakeAutoDriveRequest`), the BADAS interface `dll/src/auto_drive_badas.h`. Settings `[auto_drive]`
in `package/gta2dx9.ini` (`enabled=0` by default); needs `[citymap] enabled=1` (the road graph).

### Using it

| How | What |
|---|---|
| J (`[auto_drive] key`) at the wheel | start Auto Drive to the destination; J again stops it |
| J on the open city map (M) | the waypoint at the map cursor, the map closes, the car drives there |
| any arrow key | the player takes the car back (Auto Drive off) |
| `[devtools] auto_drive_dest=x,y` | tests: that destination, start at once (`auto_drive=1/0`, `auto_drive_badas_sim=<s>`) |

The destination is, in order: the devtools point, the city map's waypoint (set on the map with a click,
Enter, or J), else the current mission target (the HUD's place arrow, kind 5, nearest; else the nearest
non-phone target; re-read every 2 s so a moving target is followed). With none, J says so in the log
and does nothing.

### How it drives

- **Graph and route.** The city map's drivable graph (`citymap::Level`, docs/citymap.md: a node per road
  lid, edges along the lane arrows, one-ways kept, bridges and tunnels on their own level, the main
  strongly connected network). One backward Dijkstra from the destination (2-9 ms), the start picked by
  the map's `StartNode` (near the car, lined up with its heading). The car follows the **lane's own line**
  (`Polyline(centre=false)`: GTA2 drives on the right, each lane is a cell), corners rounded with a
  0.9-block fillet. Re-planned when the car is more than 2.2 blocks off the line for a second, after a
  back-up, and when a mission target moves more than 3 blocks.
- **Steering**: pure pursuit, lookahead `1.1 + 0.32 * speed` blocks (1 to 3.6) along the line; the heading
  error less 0.22 s of the measured yaw rate (damping) becomes a duty cycle on Left / Right (sigma-delta
  over frames: GTA2's wheel is on/off). Facing more than 110 degrees off the route at low speed (a start
  the wrong way round, a spin) it backs round with the wheel the other way for 1.1 s.
- **Speed plan**: the lowest of: cruise (`cruise_kmh` 55, 3.8 blocks/s at 4 m a block); each corner ahead
  at a speed from cruise down to `turn_kmh` (25) for a square turn, braked for at 2.6 blocks/s^2;
  stopping 0.6 blocks short of the destination; the gap to a car or a person on the route ahead (projected
  onto the line, within 0.68 / 0.62 blocks of it, up to 12 blocks): stop `0.35 + 0.25 v` blocks behind a
  car (keeping its speed along the lane), 0.5 behind a person; the traffic lights; giving way. Throttle:
  Up while under the target, coast near it, Down (brake) when well over; standing, Space holds it.
- **Traffic lights.** GTA2 has them: the map's zones of type 2 are lit junctions, and one phase drives
  every light in the level (gta2_re `TrafficLights`; in 9.6 the object is `[0x6721CC]`, read off the game
  loop's only call `0x45C2BC -> 0x4C4A60`, whose body matches 10.5's `TrafficLightsService_5C2950` byte for
  byte: `+0x192` the phase, `+0x193` its timer). Phase 1 is north-south green, 2 amber, 3 red, 4 east-west
  green, 5 amber, 6 red, 7 pedestrians, 8 all red (100/24/24/100/24/24/150/80 frames). The car stops
  before a lit junction it enters travelling north/south unless the phase is 1 (east/west: 4); on amber it
  goes through if it cannot stop comfortably.
- **Giving way** at the other junctions (a route cell with lane arrows on both axes): within
  `max(3.5, 1.5 v + 1.5)` blocks of it, a car moving faster than 0.7 blocks/s within 6 blocks of the
  junction, crossing (more than 55 % square to the car's way in) and reaching it within 2.6 s or already
  in it, holds the car at the junction's edge; never more than 6 s (then it creeps on, the gap rule keeps it
  off the car itself).
- **BADAS** (`BadasLatest`, `badas_link.h`; until that module is merged `auto_drive_badas.h` declares the
  same struct and a stand-in that never has an output): an output with `alert` set or `risk_smoothed >=
  badas_brake_risk` (0.75) gives a full brake that overrides the planner (Down while rolling, then Space)
  until a fresh output clears it; every intervention is logged (`autodrive: BADAS brake ON #n ... seq risk
  alert`). With no fresh output for 0.5 s the state says BADAS offline and the rules drive alone.
- **People in the lane**: a person within 0.62 blocks of the line ahead (or walking into it within 0.8 s)
  stops the car 0.5 blocks short. One who stays there is crept past at walking pace after 8 s; if the car
  is hurt while it holds for a person (a gang shooting at it), people are ignored for 4 s and it drives on.
- **Recovery**: wanting to move (target over 0.3 blocks/s, no BADAS brake) and not 0.4 blocks further in
  3 s: back up 1.3 s with the wheel turned away from the route, then a new route from there. The same when
  it is held by a car that does not move: 6 s if that car stands across his way (two cars waiting for each
  other at a corner), 25 s if it stands in his lane. Backing up is refused with a car or a person within
  2.2 blocks behind: a start facing away then turns forward at full lock instead, and a car boxed in front
  and behind nudges forward at walking pace for 2.5 s through the car ahead (the game's physics push it;
  people still stop him), the way a player gets out of a GTA2 jam.
- **Off**: J, any arrow, leaving the car, another car, a WASTED/BUSTED beat, or arriving (within 1.2
  blocks of the route's end, under 0.6 blocks/s: `arrived`, shown 5 s).
- **Keys**: while on, the game's Up/Down/Left/Right and Space are the auto-driver's through the
  DirectInput filter the camera-relative controls use (both `GetDeviceState` and buffered
  `GetDeviceData`); the physical arrows are read, not passed. Off, the keys go back to the player
  (released for the game where he is not holding them). Nothing in the game is written.

### For the HUD and the visualisation (`auto_drive.h`)

`AutoDrive()` returns the state: `mode` (off / driving / arrived / badas-brake / stuck), `hold` (what
limits the speed now: corner, destination, car ahead, pedestrian, give way, red light, badas, reversing),
`distanceM`, `speedMps`, `speedLimitMps` (the planner's allowed speed now), `cruiseMps`, `badasOnline`,
the destination and its source, counters (BADAS interventions, stuck events, re-plans, hits) and a
`serial` bumped with every new route. `AutoDriveRoute(xs, ys, zs)` gives the route still ahead (from the
car's point on the lane to the destination) in the game's frame, blocks (x east, y south, z the surface
height); `metresPerBlock` (4) converts.

### Log

`autodrive: on (...) to x,y (source)`, `route (...)` with the lane's corners (`route lane`), `status`
once a second (position, s along the route, off-line, speed, target, hold, heading error, yaw rate, the
keys held, BADAS online/offline), `hold a -> b` at each change, `BADAS brake ON/off`, `stuck #n`, `hit #n`
(the car's damage word rising; one per contact), `summary <how>` (time, distance, average speed overall and
while moving, hits, stuck, re-plans, BADAS brakes) and `off (why)`.

### Testing

Runner `gamerun/ad_test.py` + `keys_ad.sh` (not in git, like the other probes): a car at the level's test
start (`gamerun/ad_routes.json`, made by an offline picker over `tools/citymap/roadgraph.py`: an east lane
near the middle of the road net, then destinations of short / medium / long route length with corners,
one-way stretches and lit junctions), the chain driven by `auto_drive_dest`, third person, a shot every
4 s; `AD_EXTRA=badas` (a 2.5 s simulated alert on the second leg), `mapkey` (the last leg set on the open
map with J at the cursor), `override` (an arrow press 8 s into one more leg). `gamerun/ad_sheet.py <out>`
makes the contact sheet.

### Measured (1 Dec 2026, L4 host, plain renderer, third person, 1280x720)

15 runs on Tokyo (`out/ad_w2`, `ad_wil3..6`, `ad_ste1/2/4/6/7`, `ad_bil1/3..6`), each a chain of 3 or 6
destinations from the level's test start (`gamerun/ad_routes.json`, `ad_routes_s11.json`) among the game's
own traffic, pedestrians and lights: 63 legs, 5227 blocks (20.9 km) of route. Short < 50 blocks (200 m),
medium 50-100, long > 100. The code changed between runs (each miss below was fixed and that leg driven
again); the last build drove 18 legs (`ad_wil6`, `ad_ste6`, `ad_ste7`, `ad_bil6`), 17 of them to the end.

| District | Legs short / medium / long | Arrived | Damage events | Average speed (with stops) | While moving |
|---|---|---|---|---|---|
| Downtown (wil) | 24: 4 / 11 / 9 | **22** | 2 contacts | 26.5 km/h | 39.3 km/h |
| Residential (ste) | 21: 8 / 7 / 6 | **19** | 10 (most manoeuvring: dead-end starts, jams) | 25.4 km/h | 34.7 km/h |
| Industrial (bil) | 18: 2 / 6 / 10 | **16** | 13 (gunfire and fire bombs on the police car included) | 23.2 km/h | 33.2 km/h |
| all | 63 | **57 (90 %)** | 25 | 25.0 km/h | 35.6 km/h |

The six legs that did not arrive: a start facing away with a car right behind (backing round refused for
ever: `ad_ste4`; fixed, turns forward instead, and `ad_ste6` drove it); a gang member standing in the lane
shooting at the car, held for until WASTED (`ad_bil4`; fixed, a hit while holding for a person drives on,
`ad_bil6` drove it); two cars waiting for each other at a corner, three times (`ad_bil5`, `ad_wil5` x2;
fixed, backs up after 6 s and nudges when boxed in, `ad_bil6` and `ad_wil6` drove those legs); a lane
blocked for good by a car that never moved (`ad_ste7` leg 5: open, below). (`ad_ste7` leg 0 arrived 2 s
after the runner's budget: counted as arrived.)

Also checked: the BADAS override 5 of 5 (simulated alerts at 1.4-3.5 blocks/s: standstill within 0.9
blocks and a second, held while the alert lasted, then away), the player override 6 of 6
(`off (the player steered)`), J on the open map 4 of 4 (the waypoint at the cursor, the map closed, the
drive), red lights (stops before the junction, goes on green: holds of 2.6-14 s), give way (holds of
0.3-6 s), queues behind cars (up to 38 s in Industrial's traffic).

What the numbers mean: *arrived* = stopped within 1.2 blocks of the route's end (all arrivals ended 0.5-0.8
blocks from the requested point, except a map-key leg, whose click was 13 blocks from the nearest road:
the waypoint snaps to the road). *Damage events* = contacts that raised the car's damage word (gunfire too: in
Industrial the police car the scene key handed us was shot and set alight by a gang at the end of a leg).
*Average speed* counts the time held at red lights and in queues; *moving* only the time over 0.3 blocks/s.
Red lights cost the most time: the game's one light phase gives each axis 100 of 526 frames of green
(3.3 s in 17.5 s), so a car that meets a red waits 8-14 s, as the game's own traffic does.

Frames: `out/ad_*/ad_sheet.jpg` (contact sheets, a shot every 4 s, made by `gamerun/ad_sheet.py`) and
`game.mp4` on Tokyo; per-leg numbers from `gamerun/ad_stats.py <runs>`.

### Open issues

- **U-turns**: a destination behind him starts with backing round (1.1 s, the wheel the other way, only with
  nothing within 2.2 blocks behind) or a forward turn at full lock, which can run over a kerb or a verge.
  A start a few blocks ahead that goes round the block is preferred when it costs under 30 blocks more.
- **Mission target** as the destination is implemented (the HUD's place arrow) but was not driven in these
  tests (no mission was running); a moving target is re-read every 2 s.
- **Traffic lights** use the game's one global phase and the light zones; the stop line is the zone's
  edge less 0.4 blocks, which on a few wide junctions stops the car a little inside the crossing's
  zebra. Pedestrian phase (7) and all-red (8) are treated as red for both axes.
- **Give way** looks only at moving cars square to his way in; it does not reason about who is on the
  right, and after 6 s of waiting it creeps on (the gap rule still stops it short of a car in its lane).
- **A lane blocked for good** (a wreck, a car that never moves) is not routed round: the search has no
  way to close a cell yet, so after 25 s it backs up and takes the same route again (`ad_ste7` leg 5).
- **Speed**: one cruise speed (55 km/h) everywhere; no speed limits per street (GTA2's map has none).
- No look behind or to the side while changing lanes (the lane line can step across one cell before a
  turn); the gap rule only sees what is on the route ahead.
- The damage word also rises from gunfire and fire, so *hits* over-counts collisions in a gang fight.

## Visualisation (AD-VIZ)

While Auto Drive drives the player's car (`auto_drive.h`) and BADAS-3-edge predicts the collision risk
and six future ego trajectories (`badas_link.h`), the renderer shows what the car intends to do and
what worries it. The look takes its cue from in-car driver-assist visualisations and cinematic
auto-drive cameras, set in GTA2's own HUD type and colours, and copies no product's art or branding.

Code: `dll/src/ad_viz.cpp` and `ad_viz.h`. Hooks: three lines in `world_view.cpp` (the world shapes
after the sprites, the card after the modern HUD, the camera after the chase solver) and one in
`city_map.cpp` (its chevrons step aside).

Nothing is drawn while Auto Drive is off, so the classic view stays the game's, byte for byte (vreg
`spawn_classic`: PASS, 0 of 144 tiles). In the classic view with Auto Drive on, only the card is drawn.

### What it shows

| Element | Where | Source |
|---|---|---|
| **Trajectory ribbon**: the best mode as a car-wide band on the road, with bright rails, a translucent fill, a soft glow and chevrons flowing forward. It tapers and fades with distance. Standing or creeping, it shrinks to a dim 1.8-block stub ahead of the nose. | world | `BadasOutput.traj[best_mode]`: ego metres, x forward, y left, the point at index i at (i + 1) x dt. Each output is placed from the car's pose at `t_game` (a 3 s pose history on the same clock: frames / 30) and divided by `metres_per_block` from the output itself. It is laid on the map's lids (`VehicleFxGroundAt`, with the ceiling chained along the path) and cut at the car's nose. |
| **Other five modes**: thin, pale lines, each weighted by its `mode_prob` relative to the likeliest of them | world | `traj[m]`, `mode_prob[m]` |
| **Risk colour**: calm blue, cyan, amber, then red at the alert; the whole ribbon pulses under an alert | ribbon, lines, card | `risk_smoothed`, eased again (time constant 0.35 s). Each new 8 Hz output morphs from the last over 0.25 s, including a change of the best mode, so nothing flickers. |
| **Past path**: faint dots behind the car | world | `long_path` (MotionStream's past ego path, newest first, 0.5 s apart) |
| **Route**: small white chevrons on the road from where the ribbon fades, for about 34 blocks | world | `AutoDriveRoute` |
| **Destination**: a pulsing ground ring and a column of light, plus a screen pin in the objective pin's style (lit and shaded halves, drop shadow, bob) with the distance over it | world + screen | `AutoDrive().destX/destY`, `distanceM` |
| **Hazard**: once the risk passes 0.45 or the alert is up, the car or pedestrian nearest the predicted path gets a pulsing outline of its footprint on the road and corner brackets on screen, labelled VEHICLE or PEDESTRIAN. A new target takes over only 0.5 s after the old one is gone, so the highlight does not flicker between two. | world + screen | `CarBodiesFootprints` (drawn cars) and `LiveAimPeds` (drawn people, not the driver in the cab), scored by distance to the ribbon |
| **BRAKING**: a red chip at the top centre, with "BADAS COLLISION ALERT" under it | screen | `AutoDriveMode::BadasBrake` |
| **Card**, bottom right: AUTO DRIVE with a state chip (DRIVING / ARRIVED / BRAKING / STUCK); speed in km/h; distance and ETA, or what holds the car (RED LIGHT, CAR AHEAD...); the COLLISION RISK meter (risk-coloured cells up to the smoothed risk, the 0.75 alert threshold marked, outlined red on an alert); **BADAS OFFLINE** when no output is newer than 1.5 s; "Powered by BADAS" (text only) | screen | `AutoDrive()` (mode, hold, distanceM, speedMps, cruiseMps), `BadasLatest` |

### The cinematic camera

The Auto Drive camera replaces the chase camera in third person at the wheel. It eases over the
chase camera in 0.45 s.

The key (`viz_camera_key`, K by default; not F8, which opens GTA2's Options) cycles through: off,
cinematic, high chase (the default shot: the road ahead and the path on it), low chase, high orbit,
side tracking, front. In cinematic mode the shots take turns every `viz_camera_shot_seconds`, and an
alert brings back the high chase. In the classic view the key also switches to third person.

- **Easing between shots.** The camera swings round the car in polar form: azimuth, distance and
  height are eased over 1.8 s, so going from chase to front circles the car instead of passing
  through it. The car's heading is smoothed with a 0.35 s time constant.
- **Obstacles.** The lens is pulled in along the line from the car when a wall, a solid block or
  another car's body is in the way. It pulls in fast and lets out slowly, and never comes closer than
  the car's half length plus 0.7 block. If the shot is still walled in at that distance, the chase
  solver's pose shows through until the shot is clear.
- **Remix camera-cut guard.** The guard (QA5090-TDR-2, `world_view.cpp`) runs after this hook, so no
  frame moves the lens further than it allows.

### Two renderers

- **Plain Direct3D 9.** Blended world geometry, drawn after the world's sprites:
  - Depth-tested with z writes off, lifted 0.025 block off the road with a slope-scaled depth bias.
    It does not z-fight the road, and cars in front still hide it.
  - Layers, in order: an additive glow; by day a blended tint, because an additive glow vanishes on
    pale asphalt; the core band (rails and fill from a 64x4 profile texture); then additive mode
    lines, chevrons, hazard outline and beacon.
  - States are saved and restored with a state block.
- **RTX Remix.** Remix drops vertex colour, does not light additive draws (they come out black), draws
  blended emissive dark grey and ignores clip planes (docs/remix-lighting.md, docs/weather.md). So
  under Remix the same shapes are **opaque emissive Remix API meshes**:
  - Materials: 20 risk colours and their pale variants, plus route, destination and hazard, each in 7
    brightness steps, created lazily.
  - The ribbon is its rails, a dim fill between them (`viz_remix_fill` steps darker) and the chevrons.
  - Three findings on the 6000 (Wine, DLSS-RR) decided the form:
    - With an untextured material and no instance draw state, the strips were never seen; only
      their light on the road showed (runs adviz_rn3 to rn7). The materials now carry a white 4x4
      albedo texture and the draw call's alpha state, and each draw gets the wet layer's opaque
      instance state (`remix_wet.cpp` Draw). With that the rails and fill render crisply (adviz_rn8).
    - The shapes go out as one still mesh per layer (ribbon and modes; route and beacon), one surface
      per material. A mesh is rebuilt only when its shape changes: a new BADAS output, a risk step,
      day/night, or once a second for the ribbon; every 1.5 s or on a jump for the route. Each mesh
      is drawn once a frame. This keeps Ray Reconstruction's history; the hazard outline is still
      per-frame instances.
    - The strips are lifted 0.08 block (`viz_remix_lift_milli`).
  - The brightness ladder sits two steps higher by day, because `rtx.emissiveIntensity` is cut to a
    fifth then.
  - The emitters light the road around them.

### Settings (`[auto_drive]` in gta2dx9.ini)

| Key | Default | Meaning |
|---|---|---|
| `viz` | 1 | the whole visualisation (it only ever shows while Auto Drive is on) |
| `viz_ribbon`, `viz_modes`, `viz_long` | 1 | the best trajectory, the other modes, the past-path dots |
| `viz_route` | 1 | route chevrons, destination beacon and pin |
| `viz_hazard` | 1 | hazard outline and brackets, the BRAKING cue |
| `viz_hud` | 1 | the card |
| `viz_classic` | 1 | the card in the classic view too |
| `viz_camera` | 0 | the camera at start: 0 off, 1 cinematic, 2 high chase, 3 low chase, 4 orbit, 5 side, 6 front |
| `viz_camera_key` | K | cycles the camera |
| `viz_camera_shot_seconds` | 8 | a cinematic shot's length |
| `viz_ribbon_pct` | 100 | plain-renderer brightness |
| `viz_remix_emissive_pct`, `viz_remix_rail_milli`, `viz_remix_lift_milli`, `viz_remix_fill` | 100, 70, 80, 3 | Remix emission, rail width, lift, fill steps |

Developer keys, read live, with no ini lines:

- `viz_remix_mesh=0`: per-segment instances.
- `viz_remix_tex=0`: untextured materials.
- `viz_remix_state=0|1|2`: the instance draw state.
- `viz_remix_test=1`: a standing emissive panel 4 blocks ahead.
- `viz_screen=1`: the ribbon in screen space.

Environment: `GTA2DX9_AD_VIZ=0` turns the visualisation off. `GTA2DX9_AD_CAM=<n>` sets the starting
camera. `GTA2DX9_AD_VIZ_MOCK=1` replaces the BADAS output with the visualisation's own synthetic
stream; while `badas_link.h` is absent, `GTA2DX9_BADAS_MOCK` does the same. The synthetic stream has
six arcs round the car's measured speed and turn; the best one follows the route, and the risk comes
from the time to the nearest car or person on it. Level 2 adds a scripted risk pulse every 24 s,
which helps when judging the colours.

### Testing

`gamerun/adviz_real.py` (`keys_adviz_real.sh`) films the core's `ad_test.py` chain: shots every
2.5 s once Auto Drive is on, a 30 fps burst, the camera cycled with K, then classic-view shots.
Run it with `AD_EXTRA=badas` for a simulated BADAS brake, and with `GTA2DX9_AD_VIZ_MOCK=2` for the
synthetic risk. The 6000 Remix probe is `keys_adviz_remix.sh`.

`gamerun/adviz.py` with `adpilot.py` is the earlier probe: pure pursuit on the logged
`ad viz: route` line. It needs a route source, so it is used with the core now.

### Open

- Only the synthetic BADAS stream has been seen so far; real model output is not merged yet.
- The hazard outline under Remix is per-frame instances and may smear under RR.
- The ribbon is not drawn in the classic view.
- The Remix brightness ladder is tuned at night only.
