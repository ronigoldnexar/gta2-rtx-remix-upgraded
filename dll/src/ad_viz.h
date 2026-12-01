// AD-VIZ: the Auto Drive visualisation (docs/auto-drive.md, "Visualisation").
//
// While Auto Drive is driving the player's car (auto_drive.h, agent A) and BADAS-3-edge
// (badas_link.h, agent B) predicts the collision risk and six future ego trajectories, this
// draws, in the street views (and the classic view, only while Auto Drive is on):
//   - the best predicted trajectory as a glowing ribbon lying on the road, car-wide, fading
//     with distance; the other five modes as faint thin lines weighted by their probability;
//     coloured by the smoothed risk (calm blue/cyan, amber, red at the alert), interpolated
//     between the 8 Hz outputs so nothing flickers;
//   - the navigation route as chevrons on the road ahead, and a destination beacon and pin;
//   - a hazard highlight (a footprint outline on the road and screen brackets) on the car or
//     pedestrian nearest the predicted path while the risk is high, and a BRAKING cue;
//   - a compact HUD card (state, distance and ETA, speed, the BADAS risk meter with its alert
//     threshold, "BADAS offline", a "Powered by BADAS" credit);
//   - an optional cinematic camera (key-cycled shots that ease into each other).
// Plain Direct3D: blended world geometry, depth-tested, lifted off the road with a depth bias.
// RTX Remix: small opaque emissive API meshes (no blending, no clip planes, which Remix does
// not honour), instanced per segment. Nothing at all is drawn while Auto Drive is off, so the
// classic view is byte-for-byte the game's.
#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>

#include "../../src/camera.h"

namespace gta2dx9 {

struct PlayerState;

// Once a frame from WorldView::RenderFrame, after the world's sprites (live_.Draw): the world
// part (ribbon, mode lines, route chevrons, destination beacon, hazard outline).
void AdVizDrawWorld(IDirect3DDevice9* device, const gta2::Camera& camera, int frame, bool remix, bool street);

// After the modern HUD (screen space, Dear ImGui in a context of its own): the card, the risk
// meter, the BRAKING cue, the hazard brackets, the destination pin, the camera shot's name.
void AdVizDrawHud(IDirect3DDevice9* device, int width, int height);

// From WorldView::UpdateCamera once the chase solver has placed the camera (third person at the
// wheel): the cinematic camera, eased in and out over the solver's pose. `queries` are the
// camera's own world tests. True when it changed the camera.
bool AdVizCamera(const PlayerState& player, gta2::Camera* camera, float dt);

// The CITYMAP ground chevrons step aside while the Auto Drive route is drawn (city_map.cpp).
bool AdVizOwnsRoute();

// Auto Drive is on (driving, braking, stuck or just arrived) and the visualisation is enabled.
bool AdVizActive();

// The modern HUD (hud3d.cpp) steps aside for the Auto Drive HUD in the street views: money, lives, weapon,
// respect, mini-map and health bar hidden; hearts and wanted stars kept.
bool AdVizHudTakeover();

}  // namespace gta2dx9
