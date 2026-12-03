// AUTO-DRIVE: the BADAS link as the auto-driver reads it. badas_link.h (the BADAS module) defines
// BadasOutput and BadasLatest; until that module is in the tree this declares the same interface and
// auto_drive.cpp supplies a stand-in that never has an output (BADAS offline).
#pragma once

#if defined(__has_include)
#if __has_include("badas_link.h")
#include "badas_link.h"
#define GTA2DX9_HAVE_BADAS_LINK 1
#endif
#endif

#ifndef GTA2DX9_HAVE_BADAS_LINK
#include <cstdint>
struct BadasOutput {
    uint32_t seq;             // increments per model output (8 Hz)
    double t_game;            // game time (s) of the newest frame used
    float risk_q;             // calibrated probability 0..1
    float risk_smoothed;      // after RiskSmoother
    uint8_t alert;            // 1 = model alert (shipped 5% FA operating point)
    float speed_mps;          // model's ego speed estimate
    int n_modes;              // 6
    int n_steps;              // points per trajectory
    float dt;                 // seconds between trajectory points
    float mode_prob[6];
    int best_mode;
    float traj[6][64][2];     // ego frame metres: x forward, y left, at t=dt..n_steps*dt
    int n_long;
    float long_path[128][2];  // long-horizon ego path, metres
    float metres_per_block;   // conversion used by the link
};
#endif
