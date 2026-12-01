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
- **Recovery**: wanting to move (target over 0.3 blocks/s, no BADAS brake) and not 0.4 blocks further in
  3 s: back up 1.3 s with the wheel turned away from the route, then a new route from there.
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
