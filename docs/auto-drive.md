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
- **Destination on a lane** (2 Dec): the asked point goes to a road cell with lane arrows on one axis (not a
  junction, not a yard or car park without arrows) in the main network; of the nearest few, one per direction of
  travel, the side the route reaches cheapest. The car so always arrives on a lane, never in a bay or a forecourt.
- **Merging** (2 Dec): waiting 3 s to pull into a lane, only cars within 3 blocks hold it (those further can brake
  for it, as GTA2's traffic does for an obstacle) and it creeps out at 0.6 blocks/s to show intent. Held 20 s at
  the same spot (merging, too close, a car beside) that way out is marked blocked and another exit or route is
  taken, once per spot, before any hand-back.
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
- **BADAS policy** (`BadasLatest`, `badas_link.h`; revised 1 Dec after the in-game evaluation below: the
  shipped 5 % point catches ~24 % of collisions and alerts ~1.1 times a minute in normal driving). The rules
  (gap keeping, people, lights, giving way) stay primary; BADAS is a second opinion:
  - **full brake** (Down while rolling, then Space; mode `badas-brake`) only when the model's alert *and*
    the core's own obstacle check agree - a car or a person on the route ahead, within the lane, closer than
    the stopping distance (`v^2 / 2 decel + 1 block`) - and the car is faster than `badas_brake_min_mps`
    (2 m/s). Once begun it holds while both still hold, to a standstill;
  - **caution**: the model alone (its alert with nothing in the path, or `risk_smoothed >= badas_caution_risk`
    0.5) eases off: the speed is capped at `badas_caution_cap_pct` (50 %) of the cruise (hold `badas caution`),
    no hard stop, until a fresh output clears it;
  - every change of decision is logged with its reason (`autodrive: BADAS decision caution -> full brake at
    x,y: alert (risk 0.81) and a car 5.2 m ahead in the path, inside the stopping distance, at 9.4 m/s (seq n)`).
  With no fresh output for 0.5 s the state says BADAS offline and the rules drive alone.
  `[devtools] auto_drive_badas_sim=<s>` stands in an alert for tests (the policy still asks the rules).
- **People in the lane**: a person within 0.62 blocks of the line ahead (or walking into it within 0.8 s), or
  inside the space the car sweeps (below), stops the car 0.6 blocks short, always: no creeping past. Hurt while
  it holds for a person (a gang shooting at it), it hands the car back (below).
- **Clearance (QA r131/r132, no contact caused by Auto Drive)**: besides the lane ahead, the car's own box
  (1.16 x 0.6 blocks), driven over its stopping distance plus `0.3 + 0.3 v` block on the arc the wheel is
  about to hold (GTA2's full lock turns about a 1.5-block radius) and straight on, must stay clear of other
  cars' boxes (1.24 x 0.6 by their heading, a margin of `0.05 + 0.1 v` up to 0.15) and people; anything it would touch stops the car (`hold 'too
  close'`). A car already touching him counts only if the move comes closer. Manoeuvring (turning round,
  backing, a hard lock, off the line at a walk) a car or person whose centre an arc pose comes within 1.3 (0.55 for a person)
  blocks of, closer than now, counts too, and the leading corners must stay over road or pavement on his level
  (`hold 'wall'`; then another lock or straight if that one is clear). A moving car is also checked where it
  will be in 0.5 and 1 s; merging (off the lane line or manoeuvring), a car coming up from behind on the side
  he moves to is checked where it will be in 0.5-1.5 s (`hold 'giving way to a car'`). Turning round is done at a walk (0.9 blocks/s, `hold 'turning round'`) and only with no moving car within 3.5 blocks (`hold 'waiting to turn round'`). In close
  quarters (slow or turning hard, a standing car within 1.7 blocks beside or ahead) it moves at a walk (0.6
  blocks/s). Cars ahead in the lane are kept 1.35 blocks centre to centre plus `0.5 + 0.3 v`.
- **Recovery**: wanting to move (target over 0.3 blocks/s, no BADAS brake) and not 0.4 blocks further in
  3 s: back up 1.3 s with the wheel turned away from the route, then a new route from there; also when held 12
  s by a car standing across his way (two cars waiting for each other at a corner). Held 25 s by a car in his
  lane that never moves: that stretch is marked blocked and a new route goes round it at once, passing that car with the boxes alone. **Backing up**
  (here and in a three-point turn) happens only when the car's box backed `1.4 + 0.6 |v|` blocks on the arc of
  the wheel it holds (the rear swings) touches no car or person (0.3 margin) and its trailing corners stay over
  road or pavement on his level (no wall); it is held to a walk (0.9-1.3 blocks/s). Refused, the car turns
  forward instead.
  (r131: the old check, 2.2 blocks straight behind and 0.9 across from the centre, missed a car 1.1 blocks
  behind on the side the rear swings to: hit #1 on 6 of 10 legs from 241,211.)
- **Handing back** (mode `handed-back`, the HUD's TAKE THE WHEEL with the reason, 6 s): three recoveries within
  4 blocks of each other (`boxed in`; a recovery whose backing up was refused does not count), held in front at a standstill 20 s while backing up is refused (`boxed
  in`), no 3 blocks of progress in 60 s outside red lights and give-ways, 150 s in a queue, close behind a car or waiting for a gap in the traffic, the clock restarting when another exit is taken (`no progress`), or hurt while holding
  for a person (`under attack`). The car is left standing, the keys go back to the player. (r131 night leg 4:
  12 recoveries, 3 hits and a burnt van before.)
- **Blocked lanes**: held 25 s by a car in his lane that never moves, or stuck twice at the same spot, the
  route's own lane cells there are marked blocked for 3 minutes and the search passes round them (the
  backward Dijkstra skips them: `citymap::Level::CostTo(..., avoid)`): a lane change onto a parallel lane
  running the same way where there is one, else another way round. With no way round, the route goes through
  after all. `[devtools] auto_drive_block_ahead=<blocks>` marks the lane that far ahead, for tests.
- **U-turns**: a destination behind him is first tried round the block (a start a few blocks ahead that leads
  there for under 150 blocks more, else along the lane he is on, running his way, for up to 400 blocks more: turning round across traffic is the riskier way); else a three-point turn: back up (with the wheel the other way, else
  straight, else the other lock: the first that backs clear) until the
  nose is within 65 degrees of the route (0.4-1.8 s, only with the space behind clear, above), then
  forward at full lock.
- **Hits** in the log say whether he was moving (`moving: ours`), struck while standing, or shot (`gunfire`: a rise in round hundreds of 500 or more, bullets and fire); the summary counts all and those while moving.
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

15 runs on the L4 test host (`out/ad_w2`, `ad_wil3..6`, `ad_ste1/2/4/6/7`, `ad_bil1/3..6`), each a chain of 3 or 6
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
`game.mp4` on the L4 test host; per-leg numbers from `gamerun/ad_stats.py <runs>`.

### The BADAS policy, blocked lanes and U-turns (1 Dec, later; runs `ad_p_*`)

Six runs with the policy above, the link in its mock mode (`GTA2DX9_BADAS_MOCK=1`: outputs made up from the
game, risk from the time to reach the car ahead, so alerts come mostly with a car close ahead; the real model's
false alerts in free road are what the caution rule is for), a simulated alert with nothing ahead
(`auto_drive_badas_sim`), a lane marked blocked mid-leg (`auto_drive_block_ahead=4`) and the player override:
**27 of 27 legs arrived** (`ad_p_wil1/2`, `ad_p_ste1/2`, `ad_p_bil1/2`; 2 330 blocks, 9.3 km).

- Every decision is in the log with its reason. Examples (`ad_p_bil2`): `none -> caution: alert (risk 1.00)
  with nothing in the path within the stopping distance: ease off, cap 28 km/h`; `caution -> full brake: alert
  (risk 0.84) and a car 10.2 m ahead in the path, inside the stopping distance, at 12.9 m/s`; `none -> caution:
  alert and a car in the path, but only 1.8 m/s: the rules handle it`. The simulated alert on an empty road
  gave the caution cap only, no stop.
- With the hysteresis (a full brake holds 0.5 s while the obstacle is there, the cap 1.5 s past the model's
  last word) the second round logged 101 full-brake and 39 caution decisions in 710 s of driving: the mock
  alerts on most cars it closes on, so this rate says nothing about the real model's; each full brake ends as
  soon as the stopping distance is enough again and the rules' own gap keeping takes over.
- Blocked lanes: the devtools mark gave a new route round it at once in every run (`route (round a blocked
  lane)`); in real traffic `ad_p_ste2` met a car that never moved, marked that stretch after 25 s and drove
  round it (arrived).
- U-turns: 3 three-point turns lined up after 0.7-1.1 s of backing; 2 starts went round the block.

### End to end with the real model (1 Dec, evening; fork/auto-drive 530d7a74 = auto-drive + camera-modes 849f8a79)

Nine runs on the L4 test host (`out/ad_live_{wil,ste,bil}_{day,night}`, `out/ad_live2_{wil,ste,bil}_night`), each with its own
BADAS server (`tools/badas_drive/server.py`, badas3edge bf16 on an L4, shipped 5 %
point) and the windscreen dashcam at 90 degrees, the brake policy and the visualisation on; the clock held at 13:00
or 22:30 (`[weather] hour_hhmm`, `clock_paused=1`). Runner `gamerun/ad_live.sh` (server + game), numbers
`gamerun/ad_live_report.py`. Containers reach the server on the docker bridge (`badas_host=172.17.0.1`):
`--network host` shares Xvfb's abstract `:99` socket between game containers, so two games at once read each
other's keys (a first attempt drove two games from one keyboard).

| | Downtown | Residential | Industrial | all |
|---|---|---|---|---|
| legs (day / night) | 6 / 9 | 6 / 9 | 6 / 9 | **45, all arrived** |
| minutes driven | 11.3 | 10.2 | 14.6 | 36.1 |
| damage events | 4 | 11 | 10 | 25 (incl. Industrial gang fire) |
| BADAS cautions / min | 0.35 | 0.68 | 0.41 | **0.47** |
| BADAS full brakes | 0 | 0 | 1 | **1 (0.03 / min)** |

- **Why**: all 17 cautions were the model alone (`risk_smoothed >= 0.5`, below its alert) or an alert with a car in
  the path under 2 m/s (1, left to the rules): no alert with an empty path in 36 minutes. The one full brake: alert
  (risk 0.91) with a car right ahead at 9.1 m/s in Industrial's Mad Island jam (`ad_live_bil_night`), released to
  the rules at 0.2 m/s. Against the 1.1 false alerts a minute measured before, the policy turns the model's
  free-road alerts into a speed cap and keeps the hard stop for agreement.
- **Frame time** (the renderer's 256-frame windows, the work less the wait for the frame cap, load hitches out):
  23.4 ms with Auto Drive driving against 20.5 ms with it off in the same runs (standing in the car before the
  first leg and between legs; the "on" windows also drive and stream). Of the 2.9 ms: Auto Drive's own update
  0.09-0.11 ms (`autodrive: cost`), the dashcam 7.8-9.7 ms per captured frame plus 0.5-2.0 ms readback at 7.2-7.6
  captures a second (about 2.3 ms a game frame), the rest the overlay and the motion.
- **Faults, hangs**: 0 FAULT, 0 hang dumps; one stall-sampler stall per run (3.3-5.8 s), always at the level
  load before Auto Drive starts, none while driving. The watchdog (FIX-HANG-3b) never fired with the dashcam pass.
- **flipdetect.py** on the nine recordings (5 050-5 680 frames each): 0 one-frame intrusions.
- **vreg** `stage` of this build with `[auto_drive] enabled=1`: `spawn_classic` PASS, 0 tiles. The 3D shots FAIL
  against the 14 Nov goldens (4b7bd2ff) exactly as camera-modes 849f8a79 itself does (`vreg check 849f8a79`:
  PASS 1, WARN 2, FAIL 28 both): stale goldens, not this branch.
- The hold-until-ready cars and people (QA5090-HITCH3/4) do not touch Auto Drive: it reads the game's car and
  people lists, not what is drawn. In the dashcam pass a car not yet made ready is drawn from its sprite body or
  not at all for a frame or two (the pass shares the main pass's frame and its 6 ms budget); the pass's car cost
  was 3.4-4.2 ms mean (p90 5.5-7.0 ms).

### Lane goals, merging, resume after a hand-back (3 Dec; runs `ad_s3_*`, `ad_s4_ste_night`, build 22925ced)

Each leg's destination is snapped to a lane (above), legs start on a lane and not in the harness's parking bay, and
Downtown runs the QA chain (r131/r132) that ends at 236.5,207.95 and starts the next leg from 241,212 (the yard
exit merging at 241,213). After a hand-back the harness (`gamerun/ad_test.py`) does what a player who took the wheel
would do: it moves to that leg's goal lane, gets into a car (the developer scene key when no car is near), and drives
the next leg from there. Those later legs are marked `resumed=1`, and a hand-back counts as *first-occurrence* only
when the leg did not start from a resume. Hits are split as in "the BADAS policy" above: *ours* (moving, the other
party on the side he moves toward, and not closing faster than he does), *struck while standing*, and *gunfire*.
Numbers come from `gamerun/ad_final_report.py`.

| run | legs | arrived | hand-backs (first) | other | hits ours | struck while standing | gunfire |
|---|---|---|---|---|---|---|---|
| Downtown day (QA chain + override) | 7 | 5 | 1 (1) | 1 timeout | 0 | 8 | 0 |
| Downtown night (QA chain) | 7 | 7 | 0 | 0 | 0 | 4 | 0 |
| Residential day | 6 | 6 | 0 | 0 | 0 | 0 | 0 |
| Residential night (`ad_s3`, stopped after leg 1) | 2 | 1 | 1 (1) | 0 | 0 | 0 | 0 |
| Residential night (`ad_s4`, rerun) | 6 | 5 | 1 (1) | 0 | 0 | 1 | 0 |
| Industrial day | 6 | 6 | 0 | 0 | 0 | 1 | 0 |
| Industrial night | 6 | 6 | 0 | 0 | 0 | 0 | 0 |
| **all** | **40** | **36** | **3 (3) = 1 in 13** | **1** | **0** | **14** | **0** |

- The three hand-backs: boxed in at Residential 143,152 (a car standing across his way; he backed up three times),
  no progress at Residential 51,52 (a jam), and no progress at the Downtown merge at 241,214 (below). The one
  timeout was a 150-block Downtown leg slowed by three jams; he drove round each of them (a car that never moves,
  then another exit) and ran out of the harness's 280 s budget.
- `ad_s3_ste_night` stopped after its hand-back: the resume moved him to an empty street at night with no car near.
  The harness now uses the developer scene key in that case, and `ad_s4_ste_night` is the rerun.
- The 241,212 start on the QA chain: in 3 of 4 starts (two a run) he backed round or pulled forward and merged. On the fourth,
  a car standing face to face with him at the yard mouth (1.2 blocks ahead, 0.9 blocks to the side) and a stream of
  people kept him waiting. The yield timeout picked another way out after 20 s, but it led through the same mouth,
  and he handed back after 60 s with no progress. All four hits there were *struck while standing*.

### Open issues

- **A face-off at a yard mouth** (Downtown 241,213): a car standing head-on in the only way out is waited for, not
  backed away from. The yield timeout's other route can lead through the same mouth, and then he hands back.
- **U-turns** on a narrow road can still put a wheel on the kerb in the forward leg of the three-point turn.
- **Mission target** as the destination is implemented (the HUD's place arrow) but was not driven in these
  tests (no mission was running); a moving target is re-read every 2 s.
- **Traffic lights** use the game's one global phase and the light zones; the stop line is the zone's
  edge less 0.4 blocks, which on a few wide junctions stops the car a little inside the crossing's
  zebra. Pedestrian phase (7) and all-red (8) are treated as red for both axes.
- **Give way** looks only at moving cars square to his way in; it does not reason about who is on the
  right, and after 6 s of waiting it creeps on (the gap rule still stops it short of a car in its lane).
- **A lane blocked for good** is only recognised after 25 s of waiting behind it (or two stuck events); a
  wreck is not told from a car waiting in a long jam, so a jam that lasts 25 s also gets routed round.
- **Speed**: one cruise speed (55 km/h) everywhere; no speed limits per street (GTA2's map has none).
- No look behind or to the side while changing lanes (the lane line can step across one cell before a
  turn); the gap rule only sees what is on the route ahead.
- The damage word also rises from gunfire and fire, so *hits* over-counts collisions in a gang fight.

## BADAS (safety layer)

BADAS is the safety layer of Auto Drive. The car drives itself on rule-based navigation; Nexar's
**BADAS-3 edge** model watches the road from a dashcam on the car and gives two things:

- a collision risk, which drives the emergency brake;
- the future ego trajectory, which the overlay draws on the road.

The model is `empiricearth/badas-3.0-edge` on Hugging Face: a 29.1M-parameter causal ViT-S with a
128 px input at 8 fps, 2-frame tubelets and a KV cache. It runs two phase streams, so it gives one
output every 0.125 s. Its heads are collision risk, a six-mode 6.4 s trajectory with a selector,
ego speed and pose, and a long past path from MotionStream. The weights are never committed to this
repository. `server.py` downloads them from Hugging Face.

### Architecture

```
gta2dx9.dll (render thread)                         tools/badas_drive/server.py (Python, CUDA or CPU)
  every 1/8 game second, while the link runs:
  WorldView::BadasDashcamPass                         StreamGuard: restart on a cut, a gap,
    sky + DrawWorld + sprite pass from the dashcam      a time step outside 0.06-0.2 s, a jump > 3 blocks
    -> 256x256 target (own, states captured)          StreamingSession (badas3), 2 phase streams, long ego
    StretchRect (linear) -> 128x128                   q = sigmoid(logit + b), RiskSmoother @ 8 Hz,
    event query; once the GPU is done (>= 2 frames):    alert at >= 0.75
    GetRenderTargetData -> system memory -> RGB       answer: risk, alert, 6 x 64 trajectory, probs,
  client thread (Winsock, TCP 127.0.0.1:47820)          speed, past path
    newest frame out (an unsent older one dropped,  <-
    flagged as a cut), answers in -> BadasLatest()
```

**When it runs.** The link is off unless Auto Drive calls `BadasSetAutoDrive(true)`, or
`[auto_drive] badas=1` (or `GTA2DX9_BADAS=1`) is set. While it is off, nothing is drawn, read back or
sent. A frame is captured only while the player is at the wheel in a settled street view (third or
first person, with no view move in progress). The classic top-down view draws cars as flat sprites, so
a dashcam there would show the model nothing it knows. When a frame is skipped, the next one carries a
cut, and the server restarts the stream; outputs come back 2 s later.

**The dashcam.** BADAS was trained on real dashcams, so the camera copies one. It sits behind the
windscreen at the mirror, 1.40 m above the car's ground (0.35 block at 4 m a block; never above the
roof), pitched -3 degrees, with no roll and **90 degrees across**. The frame is squashed, not cropped,
to a square (`preprocessor_config.json`: `resize_mode squash_area`).

The pass sets `fovY = 2 atan(tan(hfov / 2) / aspect)` at the back buffer's aspect, which `DrawWorld`
uses for its projection, and renders into a square target. That is the same squash.

The player's own car (its body, model, cab, glass and seated figures) is left out of the dashcam's pass,
so the windscreen camera sees the road and not the inside of the car. The position comes from the
body's cabin record (`CarBodiesCabin`: the windscreen's base, the roof).

The first version put the camera just ahead of the drawn nose instead (`badas_cam_mount=nose`), with
the car drawn. That makes obstacles look about 2 m nearer than on a real dashcam. The paired
comparison under "Camera A/B" below chose the windscreen mount at 90 degrees: it has the best recall
at 5 %, the fewest false alarms in Auto Drive's driving, and the best speed calibration.

`badas_cam_mount`, `badas_cam_height_m`, `badas_cam_ahead`, `badas_cam_pitch` and `badas_hfov` are
configurable.

**Why after the main world.** The pass runs after the main frame's `EndWorldShading`. By then the
post-processing pass has resolved, so it is no longer active or recording shadow casters. Run earlier,
the dashcam's draws would have gone into the frame's shadow casters, and its `Resolve` would have
post-processed the main frame with the dashcam's camera.

The dashcam frame therefore has no post-processing: no shadows, no AO and no tone map. The main
view's state is restored by a `D3DSBT_ALL` state block and by putting back the saved render and depth
targets.

**The secondary pass.** The sprite pass (`LiveGeometry::Draw`) runs again for the dashcam as a
*secondary pass* (`LiveSetSecondaryPass`). In that pass:

- It puts back every piece of per-frame state the rest of the renderer reads: the frame counter, the
  figure, effect, aim and blood spots, the eye, the props' footprints and contact props, the pop log,
  and the cars' footprints (`CarBodiesSecondaryPass`). In the first version these were overwritten
  until the next frame.
- It draws cars, map objects and the game's quads only within 15 blocks (60 m) ahead, and figures and
  props only within 5 blocks (20 m).
- The props reuse the main pass's cached placements. The dashcam's own eye used to throw that cache
  away for both passes: 1.8 ms each.
- It skips the view model, the skid, lamp and texture warm-up tail, the cars' interior-through-glass
  pass, and the car lamps by day.

**Nothing of the dashcam reaches the screen.** The pass draws into its own 256x256 render target and
depth surface. `BadasBeginCapture` captures every device state (`D3DSBT_ALL`) and the bound render and
depth targets. `BadasEndCapture` sets back the saved render target and depth surface first, then
applies the state block, which restores the viewport, the transforms and the projection, before any
other draw.

The surface is never a texture, is never bound at Present, and is only ever the source of
`StretchRect` into the link's own 128x128 slots. The secondary sprite pass skips the first-person view
model.

On 1 Dec a first-person AD-VIZ run (`out/adlive_n7`) showed frames that were the whole screen
flipped upside-down, HUD included. Checked with `tools/badas_drive/flipdetect.py`, which flags any
frame that differs from both its neighbours far more than they differ from each other:
- `adlive_n7` has 59 such frames. The first is in GTA2's **front-end menu** at 6 s, where the link
  draws nothing and is not even in a level. `adlive_n1` has 3.
- Every other run on that host has none: the AD-VIZ runs `adlive_a3`, `d2` and `n3`, the `adrv_*`
  runs, the ad-core runs, and all the BADAS runs.
- That includes these live checks with the current build, in first and third person: `badas_L1`-`L5`,
  `badas_ad5` and `badas_c2`. `badas_L3` also recorded the screen a second time with x11grab, as the
  AD-VIZ harness does.

So the flipped frames are not the dashcam capture: they come from that run's screen recording or
presentation path, outside the BADAS code. Run `flipdetect.py out/<run>/game.mp4` on any recording to
check for them.

**More than one game per server.** Every connection gets its own stream (session, smoother, restart
logic and recording) on the one model. Ticks are serialised, so two games on the L4 test host answer in about
107 ms each, and 80-90 ms with the round trip in the game. `--single` refuses a second game
instead. The refused game's log says why once a minute and retries every 5 s; the server log says
which port to give it.

**Under RTX Remix.** The sprite pass submits Remix API instances (`DrawInstance`). A second pass would
put every car into the path-traced scene twice, and a second camera in the frame is exactly what
QA5090-TDR-2 guards against. So on the Remix device the offscreen pass never runs.

Instead, `badas_capture=auto` downsamples the main view, and only in first person, where the main
camera is a dashcam (`[camera] dashcam=1` gives the clean dashcam look). No camera other than the
player's ever reaches Remix, so there is no cut and no extra geometry. See "Remix" below for what this
gives.

**Frame timing.** GTA2 steps its simulation once per rendered frame (docs/throughput.md), so game time
is the count of unpaused level frames divided by 30. A frame is captured when `floor(frames * 8 / 30)`
changes, so the spacing is 3 or 4 game frames (0.100 or 0.133 s, 0.125 s on average). The model sees
game time, not wall time, so a slow game or `GTA2_SPEED` still feeds it 8 fps.

The DLL marks a cut after any of these:
- a pause (GTA2's focus-pause byte);
- leaving the car;
- a view without 3D cars;
- a capture-mode change;
- a dropped frame;
- a jump of more than 2.5 blocks.

The server also restarts on its own checks.

### Interface (`dll/src/badas_link.h`)

```c++
struct BadasOutput {
  uint32_t seq; double t_game; float risk_q; float risk_smoothed; uint8_t alert; float speed_mps;
  int n_modes; int n_steps; float dt; float mode_prob[6]; int best_mode;
  float traj[6][64][2];   // ego frame metres: x forward, y left
  int n_long; float long_path[128][2];
  float metres_per_block;
};
bool BadasLatest(BadasOutput* out); // false if no output newer than 0.5 s
```

- `traj[m][i]` is the position at `(i + 1) * dt` (`dt` = 0.1 s, so 64 steps cover 6.4 s), in the car's
  frame at the time of the frame. Divide by `metres_per_block` to get blocks.
- `mode_prob` is the softmax of the selector's logits, and `best_mode` is its argmax (the mode the
  model recommends).
- `speed_mps` is the model's own speed head.
- `long_path` is MotionStream's online past path: `(0, 0)` first, then points 0.5 s apart going back.
- `risk_q` is `sigmoid(logit + b)`, and `risk_smoothed` is its value after the shipped smoother.
  `alert` is set when `risk_smoothed` is at least 0.75.
- `BadasLatest` returns false while the server is down, while the stream warms up (2 s after any
  cut), during a pause, or when the newest answer is older than 0.5 s of wall clock or game time.

Other calls:
- `BadasSetAutoDrive(bool)`: called by Auto Drive.
- `BadasActive()`, `BadasMockMode()`, `BadasMetresPerBlock()`.
- `BadasFrame`, `BadasDashcamCamera`, `BadasBeginCapture`, `BadasEndCapture` and
  `BadasCaptureMainView`: used by world_view only.

**Mock** (`GTA2DX9_BADAS_MOCK=1` or `[auto_drive] badas_mock=1`): no capture and no socket. Every
1/8 s the DLL makes an output from the game itself:
- six modes at the car's speed: straight, two gentle and two sharper curves, and a braking mode;
- risk from the time to reach the nearest car ahead in the lane, using the same smoother and alert
  rule;
- the past path from the car's own positions.

**Wire protocol** (little-endian, packed; `badas_link.cpp` and `server.py`):
- Frame: a 64-byte header (`'BDF1'`, header size, seq, flags, `t_game` double, w, h, x/y/z in blocks
  in the game frame, heading = `atan2(dirY, dirX)`, speed in blocks/s, metres per block, the car's
  damage counter), then w x h x 3 bytes of RGB.
- Flags: 1 = in vehicle, 2 = cut, 4 = Remix, 8 = main view.
- Answer: 4196 bytes (`'BDO1'`, size, seq, flags, t, q, smoothed, alert, speed, n_modes, n_steps,
  dt, probs[6], best, traj[768], n_long, long[256], metres per block, server ms, raw logit).

### Metres per block: 4 m (one value for the whole of Auto Drive)

Auto Drive uses **4.0 m per block** everywhere:
- the core's km/h;
- the overlay, which reads `BadasOutput.metres_per_block`;
- the link (`kBadasMetresPerBlock`, `[auto_drive] metres_per_block=4`);
- the city map (`[citymap] metres_per_block=4`) and the Remix scene scale (`sceneScale` 0.0025).

The evidence:

| measure | game | real | m per block |
|---|---|---|---|
| car length (a car sprite is one block, the bodies are fitted to it) | 1.0 block | sedan 4.7 m | 4.7 |
| car roof (car_bodies.cpp) | 0.35-0.37 block | 1.45 m | 4.0 |
| adult figure (`kPedHeight`, scaled from the roofs) | 0.46 block | 1.75 m | 3.8 |
| parking meter / mailbox props | 0.36 / 0.31 block | 1.3 / 1.2 m | 3.6 / 3.9 |
| BADAS's own speed head, Auto Drive's smooth driving (dashcam 1.4 m = 0.32 block in these runs) | 0.86 x game speed at 4.4 m a block | | 3.8 |

The cars span 4.0-4.7 m per block, and people, props and the model's visual speed estimate give
3.6-3.9. 4.0 sits in the middle of that range and is the value the rest of the program already uses.

The dashcam height in blocks follows from this value: 1.40 m / 4.0 = 0.35 block, the height of a car's
roof. Changing `metres_per_block` moves the camera with it. That keeps the model's metres and the
game's blocks consistent, because image geometry scales with camera height.

The evaluation below was recorded before the value was unified, at 4.4 (camera 0.32 block, ground
truth converted at 4.4 m a block). At 4.0, metric errors would come out about 9 % smaller; the risk
numbers do not depend on the scale.

The speed head only reads 0.5 x the game's speed under the scripted test driver. That driver pulses
the throttle (0 to 20 m/s in about 2 s, then braking). Under Auto Drive's smooth driving it reads
0.86 x, with a mean absolute error of 1.0 m/s.

Speeds at 4 m a block:
- the scripted route driver's cap of 4 blocks/s is 16 m/s (58 km/h);
- the fastest car in the ram runs reached 5.6 blocks/s (22.5 m/s, 81 km/h);
- Auto Drive cruises at 55 km/h.

### Latency

All measurements were taken on the L4 test host: an L4 GPU, a shared Xeon host, the game under Wine at
1280x720.

**Service, per answer**
- 60-62 ms median, 74-77 ms p95 (bf16 trunk; fp32 is the same).
- The model step alone is 54 ms. It is bound by the CPU (Python and kernel launches in the rotary
  attention and the selector heads), not by the GPU.
- The first tick after a start takes about 1 s (warm-up).
- A desktop CPU (the 5090 machine) should be several times faster.
- Anything under 125 ms keeps up with 8 Hz.

**Round trip in the renderer** (frame sent to answer received, `badas: 10 s` log line)
- 66 ms average, 80-120 ms worst, in two live runs (`badas_live1` and `badas_ad1`, with the service on
  the host).
- No frame was dropped and there were no restarts during driving.

**Render-thread cost** (the L4 test host, wined3d, `badas: dashcam pass CPU` and `badas: 10 s` log lines)

| | first version | secondary pass (now) |
|---|---|---|
| Sky + world | 3 ms | 2.0-2.9 ms |
| Sprite pass | 6-17 ms (cars 1.5-7, game quads 2-5, figures 1.3-4.4, props 1.8) | 3.0-5.4 ms (cars 1.7-2, quads 0-1.9, figures 0.8-1.9, props 0.1) |
| Whole capture, average (state block, targets, downsample included) | 12-15 ms | **7.0 ms** (`badas_cost4`) |
| Per game frame (1 in 3.75) | 3.5-4 ms | about 1.9 ms |
| Readback, average per captured frame | 0.35-1.3 ms | 1.6 ms |

The target of 4 ms per captured frame is **not met**: it is at 7 ms. What remains:
- the static world pass (2-3 ms; it has no shorter far plane yet);
- the near cars' hull draws;
- the figures' per-frame logic before their loop.

Rendering at 4 Hz and duplicating frames was rejected: the model's 2-frame tubelets would then see
alternating still and moving pairs, which is out of distribution.

The readback starts at least two frames after the draw, once the event query reports done, and runs
at the top of the next frame. Reading it back in the middle of the frame cost 4-8 ms on average,
because wined3d's `GetRenderTargetData` first drains the frame queued so far.

**From dashcam instant to the answer in `BadasLatest`**
- 2 frames of readback delay (67 ms at 30 fps), plus transfer, plus 66 ms: about 0.13-0.15 s.
- That is about one output period.
- `t_game` in the answer is the frame's own game time, so a consumer can age it.

Other overheads: socket, conversion, and an unsent frame being replaced (newest wins).


### Evaluation on in-game footage

**First evaluation (the nose camera at 75 degrees, 4.4 m a block).** **Footage.** 20 recordings, 29,100 dashcam frames (61 min at 8 Hz), all with the plain renderer on
the L4 test host, recorded through the live link (`server.py --record`):

- **Scripted** (`gamerun/keys_badas.sh`, `badas_scen.py`): 9 runs of about 7 minutes in Downtown
  (wil), at clocks from 10:00 to 17:30.
  - `cruise`: mission_lib's smooth route driver along the Downtown legs.
  - `ram`: drive at the nearest car ahead at full throttle, or every fourth time turn into the wall
    beside the road; back off; repeat.
  - `mixed`: both.
  - Third person, with about 30 % first person.
- **Auto Drive** (ad-core's `ad_test.py` with the link turned on by Auto Drive itself): 4 runs in
  Downtown, Industrial (ste) and Residential (bil), at 11:00-16:00. That is 1.4 km of normal city
  driving.

**Labels and protocol** (`eval_clips.py`, which replays each recording through the service's own
path):
- An impact is a rise of at least 40 in the car's damage counter, read from every frame, at the
  start of a burst (merged within 2 s).
- An impact is scored when the car was doing at least 4.4 m/s over the 0.5 s before it, and the
  stream had at least 2 s of outputs before it. 99 of the 172 impacts met that; the rest were slow
  scrapes or came right after a restart.
- A positive clip is the 4 s ending at the impact.
- Negative clips are 4 s windows (2 s step) while moving, with no impact from 6 s after the window
  to 3 s before it (797 windows; 25.5 min of normal driving).
- The clip score is the window's maximum. AUROC is clip-level, as in the BADAS benchmarks.

**Collision risk**

| | all 20 | scripted 9 | Auto Drive 11 recordings |
|---|---|---|---|
| impacts scored / negative windows | 99 / 797 | 96 / 692 | 3 / 105 |
| AUROC, smoothed risk | **0.816** | 0.814 | 0.78 (3 impacts: not meaningful) |
| AUROC, raw q | 0.814 | 0.811 | 0.79 |

**Operating points** (smoothed risk at least 0.75, all 20 recordings; "FA windows" is the share of
negative 4 s windows with an alert)

| offset (bundle.json) | recall | mean TTA of the alert | FA windows | alerts per minute, normal driving |
|---|---|---|---|---|
| 5 % (shipped, -1.8099) | 0.24 | 1.85 s | 3.3 % | 1.1 |
| 10 % (-0.835) | 0.39 | 1.84 s | 5.9 % | 2.0 |
| 20 % (+0.5215) | 0.71 | 2.35 s | 19.8 % | 7.5 |

What the plots show (in `docs/auto-drive/`: `badas_roc.png` is the ROC, `badas_risk_ram.png` is the ram run r2, and
`badas_risk_autodrive.png` and `badas_speed_autodrive.png` come from Auto Drive; `badas_eval_summary.json` holds the numbers):
- Risk rises before most rams.
- It also rises on the approach and back-off manoeuvres in between, and in heavy traffic.
- In Auto Drive's normal driving it stays low at 5 %: below 0.25 smoothed in `ad3`, with one
  20 %-offset excursion past 0.75 behind a car in a queue.

Compared with real footage, the in-game rank quality (AUROC 0.82) is below the model's real-dashcam
numbers (0.85-0.99 deployed-stream AUROC). The 5 % point's recall here (0.24) matches its Kaggle
recall (0.31) more than its DoTA recall (0.81). So the synthetic look costs some separation, but the
model clearly works on it.

**Trajectory** (metres at 4.4 m a block; only futures where the car keeps moving forward, starting
above 2 m/s; best = the selector's mode, min = best of six, CV = constant velocity straight ahead at
the game speed)

| | ADE 3 s best / min6 / CV | ADE 6.4 s best / min6 / CV | FDE 6.4 s best / min6 |
|---|---|---|---|
| Auto Drive (739 / 508 samples) | **5.5** / 3.9 / 6.3 | 16.8 / 9.1 / 18.9 | 39 / 16 |
| scripted (3943 / 2831) | 7.2 / 5.4 / 7.1 | 17.3 / 10.1 / 16.4 | 37 / 17 |

Under Auto Drive the selected mode beats a straight line by 13 % at 3 s and 11 % at 6.4 s, and the
best of the six modes is 38 % better. Under the scripted driver, with its stop-go throttle, stalls and
reversing, nothing beats a straight line.

The errors are large next to real driving (minADE6 1.0-1.3 m in the model card). That is expected for
three reasons:
- GTA2's cars accelerate and brake far harder than real ones.
- They corner on a one-block grid.
- The 4 s horizons often cross a 90-degree junction turn.

The trajectory is fed the game's speed (`--speed-source sensor`). With the model's own speed it would
inherit the head's under-reading.

**Camera A/B: paired, same drives** (8 new recordings: 5 scripted and 3 Auto Drive, 56 impacts,
510 normal windows, 15.9 min of normal driving; every tick drew all three cameras,
`GTA2DX9_BADAS_EVAL_CAMS=nose:75,windscreen:75,windscreen:90`; `eval_clips.py --variant N`; 4 m a
block)

| camera | AUROC (raw q) | 5 %: recall / TTA / FA windows / alerts per min | 10 %: recall / alerts per min | 20 %: recall / alerts per min | Auto Drive alerts per min at 5 % | speed head / game |
|---|---|---|---|---|---|---|
| nose, 75 deg (first version) | 0.824 (0.828) | 0.25 / 1.46 s / 2.4 % / 1.13 | 0.38 / 2.83 | 0.61 / 6.6 | 2.26 | 0.66 |
| windscreen, own car hidden, 75 deg | **0.859** (0.858) | 0.21 / 2.42 s / 3.3 % / 1.01 | 0.46 / 2.07 | 0.71 / 6.3 | 0.62 | 0.67 |
| **windscreen, own car hidden, 90 deg (default)** | 0.855 (**0.867**) | **0.30** / 1.74 s / 3.9 % / 1.19 | 0.46 / **1.95** | **0.73** / 6.5 | **0.21** | **0.81** (1.09 under Auto Drive) |

Moving the camera from the nose to the windscreen raised AUROC by 0.03 and cut false alerts in Auto
Drive's driving from 2.3 to 0.2-0.6 a minute. The wider 90-degree view added recall at 5 %.

Caveats:
- With 56 impacts a recall is good to about ±0.12, so the 75 vs 90 difference is within noise.
- The nose-to-windscreen gain shows on every measure but recall at 5 %.
- The trajectory is unchanged by the camera (ADE at 3 s 5.8 m for all three; constant velocity 5.9 m).

**Remix: settled, not BADAS, and no Remix footage yet**

All the Remix runs on the RTX PRO 6000 (the demo6k4e rig, first person
with `[camera] dashcam=1`) were ended by the renderer's stall watchdog about a minute after the Remix
attach, before the player reached a car:

| run | DLL | BADAS link | ended |
|---|---|---|---|
| `badas_rx1`-`rx3`, `rx7` | this branch | on | yes |
| `badas_rx4` | this branch | **off** | yes |
| `badas_rx6` | camera-modes **d1dec615** (no auto-drive code at all) | - | **yes** |
| `badas_rx5` | the rig's older 4e9b67c2 DLL (before FIX-HANG-2) | - | no |

The report line is the same every time:

`HANG: game thread 376 has drawn no frame for 6.1-6.7 s (limit 6000 ms, not a wait on the Remix server (a lock, a spin or a dead server))`

The stack is `gbh_EndScene` -> d3d9 (the bridge's Present) -> a kernelbase wait.

So the trigger is a Remix present stall of 6-7 s, which the watchdog (FIX-HANG-1/2) does not classify
as a wait on the Remix server, so it applies the plain 6 s limit. Two things to note:
- The thread's eip under Proton is not at one of the `NtWait*` export stubs `InHandleWait` checks.
- The 6000 has an **unlicensed vGPU** (`License Status: Unlicensed`, 6 days uptime), which throttles.
  Present ran at 100-190 ms on average in these runs.

The AD-VIZ agent's runs on the same rig survive because they run with `hang_kill_ms=30000`. It is
camera-modes, not auto-drive. Whether it is a release regression depends on the stall happening on
real hardware. The misclassification would kill a 6 s present stall on any machine where the wait
lands outside those stubs.

To do: reboot the 6000 (this clears the throttle), rerun `badas_rx6`, and have FIX-HANG-2 treat a
present call inside d3d9 as a Remix wait.

BADAS under Remix therefore stays **untested**. By design the Remix path never runs a second world
pass. It downsamples the main view in first person. Whether the D3D9 back buffer holds the
path-traced picture under Remix is still unseen (`renderer.h` says it does not).

### Recommendations

1. **Use BADAS as a second opinion on the brake, not as the brake.** With the default windscreen
   90-degree camera and the shipped 5 % offset, it catches about 30 % of in-game impacts, 1.7 s ahead.
   It raises about 1.2 false alerts a minute across all moving driving, but only 0.2 a minute in Auto
   Drive's own smooth driving. Recommended rule for the core:
   - full brake when `alert` is set, the drive's own perception agrees (a car or obstacle in the
     lane within the stopping distance), and the speed is above 2 m/s;
   - otherwise ease off (cap the speed target) while `risk_smoothed` is at least 0.5.
2. **Operating point:** the shipped **5 %** offset (`--fpr 0.05`) for the brake.
   - The 10 % offset is the candidate for the "ease off" cue: 0.46 recall at about 2 false alerts a
     minute.
   - The 20 % offset (0.73 recall, 6.5 false alerts a minute) is too noisy for anything but a display.
3. **Trajectory overlay:** draw the selector's mode (`best_mode`); it is the most useful under Auto
   Drive. Fade it with `mode_prob[best]` and shorten it to about 3 s: past 3-4 s it loses the grid's
   turns. Scale it with `metres_per_block` (4).
4. **Capture cost:** 7 ms per captured frame (about 1.9 ms per game frame) after the secondary pass.
   Next steps:
   - a far plane for the dashcam's world pass (a `Camera::SetFarZ`, with the fog ending there);
   - a cheaper figure pre-pass.
5. **The 5090 (native Windows):** run `server.py` natively with CUDA torch (README). The model step
   should drop well below the L4 test host's CPU-bound 54 ms. The plain renderer's capture path is native D3D9
   there and was not measured.

### Files

- `dll/src/badas_link.h`, `dll/src/badas_link.cpp`: the interface, the capture, the client and the mock.
- `dll/src/world_view.cpp`: the `BadasDashcamPass` call sites.
- `package/gta2dx9.ini [auto_drive]`: the settings.
- `tools/badas_drive/`:
  - `server.py`: the service and the recorder;
  - `replay_client.py`: a stand-in renderer and round-trip meter;
  - `eval_clips.py`: the evaluation;
  - `requirements.txt` and `README.md`: installation on Linux and Windows.
- The evaluation drives use `gamerun/keys_badas.sh` and `gamerun/badas_scen.py` on the program host.
  These sit outside the repository, like the other run scripts.
## Visualisation (AD-VIZ)

While Auto Drive drives the player's car (`auto_drive.h`) and BADAS-3-edge predicts the collision risk and six
future ego trajectories (`badas_link.h`), the renderer shows what the car intends to do and what worries it.

The art direction (owner, 1 Dec 2026) is the composition of a modern in-car "reality view" visualisation in the
BADAS product's palette:

- a camera above and behind the car;
- one wide, flat, solid path band on the road;
- a realistic city, with no wireframe look;
- a minimal HUD.

It uses the visual language only: no product's logos, names or fonts.

Code: `dll/src/ad_viz.cpp` and `ad_viz.h`. Hooks:

- `world_view.cpp`: the world shapes after the sprites, the HUD after the modern HUD, the camera after the chase
  solver.
- `city_map.cpp`: its ground chevrons step aside while the band is drawn.
- `hud3d.cpp`: money, lives, weapon, respect, mini-map and health bar step aside while Auto Drive is on. The hearts
  and wanted stars stay.

Nothing is drawn while Auto Drive is off. The classic view stays the game's, byte for byte (vreg `spawn_classic`:
PASS, 0 of 144 tiles). In the classic view with Auto Drive on, only a one-line Auto Drive / risk chip is drawn.

### The palette

| Role | Colour |
|---|---|
| Panels | near-black navy #0B0E14, 1 px border #1F2633, corner radius 14 |
| Future trajectory (the band) | mint #19D3A2 / #2EE6B0. With the smoothed risk it turns amber #F59E0B, then red #EF4444 at the 0.75 alert. Auto Drive braking for BADAS also reads red. |
| Past path | violet #8B5CF6 |
| Labels | small letter-spaced capitals, grey #7C8696 |
| Intent | violet |
| Accelerate | green |
| Braking | amber |

### What it shows

| Element | Source |
|---|---|
| **The band**: about 1.1x the car's width, from just behind the rear bumper, flat and solid (85 %), crisp-edged, lying on the asphalt from under the car. No glow and no tube. It follows the road's height (`VehicleFxGroundAt`, with the ceiling chained along) and its curves, narrows slightly with distance, and fades only over its last 5 blocks. It is the BADAS best mode, eased from the last 8 Hz output over 0.25 s, then the Auto Drive route from where the prediction ends, up to 36 blocks. On an alert, or while Auto Drive brakes for BADAS, it shortens to the stopping point (v²/2a + 0.8 block). Standing still, it is a dim stub. | `traj[best_mode]`: ego metres, placed from the car's pose at `t_game` and divided by `metres_per_block` from the output itself. Then `AutoDriveRoute`. |
| **Turn chevron**: a dark arrow lying on the band where it turns more than 35 degrees within 60 m | the band's own curvature |
| **Other five modes**: very thin, faint mint lines, alpha by `mode_prob`, only while the risk is low or medium | `traj[m]`, `mode_prob[m]` |
| **Past path**: a thin violet line over the last ~3 s | the car's pose history |
| **Hazard**: a soft red ring on the ground round the vehicle or person nearest the predicted path while the risk passes 0.45 or the alert is up. The highlight is sticky for 0.5 s, so it does not flicker between two candidates. | `CarBodiesFootprints`, `LiveAimPeds` (not the driver in the cab) |
| **BRAKING**: a red pill at the top centre with "BADAS COLLISION ALERT" under it | `AutoDriveMode::BadasBrake` |
| **Destination**: a mint ground ring and a thin column of light, plus a mint pin in the objective pin's form with the distance | `AutoDrive().destX/destY`, `distanceM` |

### The HUD

All text is white, or the palette colours, on translucent dark.

- **Top left.** The speed as a big light numeral with km/h under it, "Auto Drive" in mint, and a rounded MAX box.
  The box shows Auto Drive's cruise speed, rounded to 5.
- **Next to it.** The next turn: an arrow, the distance in metres, and the district ahead. The turn comes from the
  city map guide; failing that, from the band's own turn.
- **Top right.** The game clock.
- **Bottom right of centre.** The trip card (black at 52 %):
  - arrival time, minutes and km left;
  - the destination district, or its coordinates;
  - a progress line;
  - "End Trip" with its key, J.
- **Bottom left.** The BADAS panel:
  - a circular risk gauge in the risk colour, the alert threshold ticked;
  - PREDICTED INTENT: Turn left / Turn right / Straight, from the best mode's bearing at 3 s, with an arrow,
    in violet;
  - Accelerate / Cruise / Braking with chevrons, and the best mode's acceleration over its first 2 s;
  - COLLISION RISK: a sparkline of the last 10 s with the threshold dashed;
  - the footer "BADAS - collision anticipation" in grey monospace, and the Auto Drive state.
  - With no output newer than 1.5 s the intent area reads BADAS OFFLINE.

Fonts: the HUD's Barlow (SemiBold for numerals and text, Bold for the small capitals) and ImGui's built-in
monospace face for the footer.

### The camera

`viz_camera=2` (the default) is the **Auto Drive view**. It replaces the chase camera in third person at the wheel
while Auto Drive is on, eased over it in 0.45 s:

- about 2.1 blocks (~8.5 m) behind and a little to the right, and 1.4 blocks (~5.5 m) up;
- looking at a point 2 blocks ahead on the road (pitch ~19 degrees), field of view 55 degrees;
- the car in the lower middle third, the band running ahead of it;
- the car's heading followed with a 0.55 s lag, so turns swing gently.

**Obstacles.** Elevated railways and decks above the street are common in wil. Under one, the view first tries
lower heights at full distance, then pulls in. It never comes closer than the car's half length plus 0.7 block.
A shot still walled in hands back to the chase solver until it is clear.

**Shots.** The key (`viz_camera_key`, K by default; not F8, which opens GTA2's Options) cycles through: off,
cinematic, Auto Drive view, low chase, high orbit, side tracking, front. Cinematic plays the shots in turn every
`viz_camera_shot_seconds`; an alert brings back the Auto Drive view. Shots ease into each other in polar form
round the car, over 1.8 s.

**Remix.** The Remix camera-cut guard (QA5090-TDR-2, `world_view.cpp`) runs after this hook.

### Two renderers

**Plain Direct3D 9.** Blended world geometry after the world's sprites:

- depth-tested, z writes off;
- lifted 0.02 block with a slope-scaled depth bias, so it never z-fights the road, and the car and anything in
  front of the band hide it;
- the band uses a solid profile texture with a one-texel antialiased edge; the hazard ring is soft;
- states are saved and restored with a state block.

**RTX Remix.** Remix drops vertex colour, does not light additive draws, draws blended emissive dark grey and
ignores clip planes (docs/remix-lighting.md, docs/weather.md). So the shapes are opaque Remix API meshes with
their own materials:

- each material is a matte paint of the colour (albedo 0.55 of it; the faint lines darker) plus a low emission;
- 20 risk colours and their pale variants, violet, mint and red, each in 7 brightness steps.

Five findings on the 6000 (Wine, DLSS-RR) decided the form:

1. Untextured materials with no instance draw state were never seen: only their light on the road showed (runs
   adviz_rn3 to rn7). Each material now carries a texture, and each draw gets the wet layer's opaque instance
   state (`remix_wet.cpp` Draw). With that the strips render (adviz_rn8).
2. **The albedo texture is the colour.** With an albedo texture set, Remix takes the paint from the texture and
   ignores `albedoConstant`. A white 4x4 texture made every strip white paint under the street lamps (adviz_rr1
   to rr7: near-white whatever the risk). Each palette colour now gets its own 4x4 texture
   (`gta2dx9_cache/adviz_<rrggbb>.dds`). The band is a saturated paint (#1FD8A4 at 0.85) with emission <= ~0.1.
   Mint, amber and red are each clearly distinct at night (adviz_rc1, `viz_force_risk` 10 / 62 / 95).
3. Strong emission washed the strips white too. Hence the paint plus low emission.
4. They go out as one still mesh per layer, one surface per material: the band, modes and trail in one, the
   destination in another. A mesh is rebuilt only on a new BADAS output, a risk step, the car 0.4 block on, a turn
   or day/night change, or once a second, and drawn once a frame. This keeps Ray Reconstruction's history.
   Per-segment instances smeared. The hazard ring is still per-frame instances.
5. The mesh's vertex arrays must live until `CreateMesh` returns. adviz_rr1 freed them first, and the bridge
   faulted in d3d9.dll.

The strips are lifted 0.08 block (`viz_remix_lift_milli`).

### Settings (`[auto_drive]` in gta2dx9.ini)

| Key | Default | Meaning |
|---|---|---|
| `viz` | 1 | the whole visualisation (it only ever shows while Auto Drive is on) |
| `viz_ribbon` | 1 | the band |
| `viz_modes` | 1 | the other five modes |
| `viz_long` | 1 | the violet past path |
| `viz_route` | 1 | the band continues along the route; the destination ring, column and pin |
| `viz_hazard` | 1 | hazard ring, BRAKING pill |
| `viz_hud` | 1 | the HUD (and the modern HUD's step aside); sized 1.4x the window height / 720 |
| `viz_classic` | 1 | the chip in the classic view |
| `viz_camera` | 2 | 0 off, 1 cinematic, 2 Auto Drive view, 3 low chase, 4 orbit, 5 side, 6 front |
| `viz_camera_key` | K | cycles the camera |
| `viz_camera_shot_seconds` | 8 | a cinematic shot's length |
| `viz_ribbon_pct` | 100 | plain-renderer opacity |
| `viz_remix_emissive_pct` | 100 | Remix emission |
| `viz_remix_rail_milli` | 70 | Remix line width |
| `viz_remix_lift_milli` | 80 | Remix lift off the road |
| `viz_remix_fill` | 3 | Remix fill steps |

Developer keys, read live, with no ini lines:

- `viz_remix_mesh=0`: per-segment instances.
- `viz_remix_tex=0`: untextured materials.
- `viz_remix_state=0|1|2`: the instance draw state.
- `viz_remix_test=1`: a standing panel 4 blocks ahead.
- `viz_screen=1`: the band in screen space.
- `viz_force_risk=<percent>`: the shown risk held there, for colour checks; -1 off.

Environment variables:

- `GTA2DX9_AD_VIZ=0` turns the visualisation off.
- `GTA2DX9_AD_CAM=<n>` sets the starting camera.
- `GTA2DX9_AD_VIZ_MOCK=1` replaces the BADAS output with the visualisation's own synthetic stream. That stream
  has six arcs round the car's measured speed and turn, the best following the route, with a risk from the time
  to the nearest car or person on it. With `=2`, a scripted risk pulse every 24 s is added, for the colours.

### Testing

`gamerun/adviz_real.py` (`keys_adviz_real.sh`; on the RTX rig `keys_adviz_real_remix.sh`) films the core's `ad_test.py` chain:

- shots every 2.5 s once Auto Drive is on (the `autodrive: on (` line);
- a 30 fps burst;
- the camera cycled with K;
- classic-view shots.

Run it with `AD_EXTRA=badas` for a simulated BADAS brake, and with `GTA2DX9_AD_VIZ_MOCK=1|2`.

### Open

- Live model output (`tools/badas_drive/server.py` on the L4 test host, venv `a Python venv with the requirements`, one server per
  game: two renderers on one port restart each other's stream and get no answers) drives the band and the panel
  in runs adlive_d2 and adlive_a4. The scripted chain often ends in first person or classic, between legs.
- Under Remix the hazard ring is per-frame instances and may smear under RR.
- The Remix brightness ladder was tuned at night.
- The MAX box shows Auto Drive's cruise speed (GTA2 has no speed limits).
