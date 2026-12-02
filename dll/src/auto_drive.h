// AUTO-DRIVE (core): the player's car drives itself to a destination over the level's road graph,
// through the game's own controls. See auto_drive.cpp and docs/auto-drive.md.
//
// The destination is the city map's waypoint (set on the map with a click, Enter, or the Auto Drive
// key at the cursor), else the current mission objective (the HUD's place arrow), else
// [devtools] auto_drive_dest=x,y. The route is the city map's drivable graph (citymap::Level: lane
// arrows, one-ways, bridges on their own level), searched from the destination; the car follows the
// lane's own line (GTA2 drives on the right) with pure-pursuit steering and a speed plan (cruise, slow
// for corners, stop at the destination, gap to cars and people ahead, give way at junctions, the
// game's traffic lights), pressing only the keys a player would (Up, Down, Left, Right, Space) through
// the DirectInput filter in view_modes.cpp. The game's physics drive the car: nothing is moved.
//
// BADAS (badas_link.h, another module) is a second opinion; the rules stay primary. A full brake only when
// its alert and the rules' own obstacle check (a car or a person in the path within the stopping distance)
// agree and the car is faster than 2 m/s; the model alone (alert, or risk_smoothed >= 0.5) caps the speed at
// half the cruise until it clears. With no fresh output for 0.5 s the state says BADAS is offline.
//
// [auto_drive] in gta2dx9.ini, enabled=0 by default. Needs [citymap] enabled=1 (the graph).
#pragma once

#include <cstdint>
#include <vector>

namespace gta2dx9 {

enum class AutoDriveMode : int {
    Off = 0,
    Driving,       // on the route (including slowing or holding for traffic: see AutoDriveState::hold)
    Arrived,       // stopped at the destination (shown a few seconds, then Off)
    BadasBrake,    // full brake: the BADAS alert and the rules' own obstacle check agree (above 2 m/s)
    Stuck,         // no progress for 3 s: backing up, then a new route
    HandedBack,    // gave up (boxed in, no progress, under attack): stopped and handed back to the player; the reason
                   // is in AutoDriveState::hold; shown a few seconds, then Off
};

struct AutoDriveState {
    AutoDriveMode mode = AutoDriveMode::Off;
    bool badasOnline = false;      // a fresh BADAS output within the last 0.5 s
    float distanceM = 0.0f;        // to the destination along the route, metres
    float speedMps = 0.0f;         // the car's speed now (signed: < 0 reversing), metres a second
    float speedLimitMps = 0.0f;    // the speed the planner allows here now (cruise, corner, gap, light...), m/s
    float cruiseMps = 0.0f;        // [auto_drive] cruise_kmh in m/s
    float destX = 0.0f, destY = 0.0f;   // the destination in the game's frame (blocks: x east, y south)
    const char* hold = "";         // what limits the speed now: "", "corner", "destination", "car ahead",
                                   // "pedestrian", "give way", "red light", "badas" (full brake),
                                   // "badas caution" (the model alone: the speed cap), "nudging", "reversing"
    const char* destSource = "";   // "map", "objective", "devtools"
    float metresPerBlock = 4.0f;   // the read-outs' scale (the city map's)
    int badasInterventions = 0;    // BADAS full brakes this drive (alert and the rules' obstacle check agreed)
    int badasCautions = 0;         // BADAS speed caps this drive (the model alone: ease off, no hard stop)
    bool badasCaution = false;     // the BADAS speed cap is on now
    int stuckEvents = 0, replans = 0, hits = 0;
    uint32_t serial = 0;           // bumped at every new route (the polyline changed)
};

// Once a frame on the game's thread, after CityMapUpdate (world_view.cpp).
void AutoDriveUpdate(bool worldLoaded);

const AutoDriveState& AutoDrive();
inline bool AutoDriveActive() { const AutoDriveMode m = AutoDrive().mode; return m == AutoDriveMode::Driving || m == AutoDriveMode::BadasBrake || m == AutoDriveMode::Stuck; }
const char* AutoDriveModeName(AutoDriveMode mode);

// The route still ahead, from the point of the lane nearest the car to the destination: the game's frame
// in blocks (x east, y south; z the surface height, the game's z of a car on it). False: no route.
// One block is AutoDrive().metresPerBlock metres. For the visualisation.
bool AutoDriveRoute(std::vector<float>* xs, std::vector<float>* ys, std::vector<float>* zs);

}  // namespace gta2dx9
