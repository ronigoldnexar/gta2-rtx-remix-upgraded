// AD-VIZ: the Auto Drive visualisation. See ad_viz.h and docs/auto-drive.md ("Visualisation").
//
// Inputs:
//   badas_link.h (agent B): BadasLatest() hands over the newest BADAS-3-edge output (8 Hz): the
//     raw and smoothed risk, the alert, six ego-frame trajectories (x forward, y left, metres)
//     with their probabilities and the best mode, a long-horizon ego path and the metres a block.
//     Until that header is in the tree this file carries the struct and a synthetic stand-in
//     (GTA2DX9_BADAS_MOCK=1), so the picture can be built and judged first.
//   auto_drive.h: the Auto Drive state (AutoDrive()), the destination, the distance, the speed, what
//     holds the car, and the route still ahead (AutoDriveRoute()).
//
// The two renderers:
//   - plain Direct3D 9: blended, depth-tested world geometry (a soft additive glow under a core
//     band with bright rails, flowing chevrons), lifted 0.025 block off the road with a slope
//     depth bias, z writes off; the road never fights it and the cars in front hide it.
//   - RTX Remix: Remix drops vertex colour, does not light additive draws (black) and draws
//     blended emissive slabs dark grey (docs/remix-lighting.md, docs/weather.md), and ignores
//     clip planes. So the same shapes go through the Remix API as small OPAQUE emissive quads:
//     one unit-quad mesh per colour and brightness step, instanced once per segment with its own
//     transform. The rails and chevrons glow and light the road a little; nothing is blended.
#include "ad_viz.h"

#include <d3d9.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include <imgui.h>

#include "../../src/gta2_map.h"
#include "car_bodies.h"
#include "city_map.h"
#include "city_route.h"
#include "hud3d.h"
#include "debug_overlay.h"
#include "live_geometry.h"
#include "log.h"
#include "remix_api.h"
#include "time_of_day.h"
#include "vehicle_fx.h"
#include "view_modes.h"
#include "world_view.h"

#include "hud3d_font.inc"

// ---- inputs: BADAS (agent B) ---------------------------------------------------------------
#if __has_include("badas_link.h")
#include "badas_link.h"
#define AD_VIZ_BADAS_LINK 1
#else
#define AD_VIZ_BADAS_LINK 0
// The interface agent B publishes in dll/src/badas_link.h (kept field for field).
struct BadasOutput {
    uint32_t seq; double t_game; float risk_q; float risk_smoothed; uint8_t alert; float speed_mps;
    int n_modes; int n_steps; float dt; float mode_prob[6]; int best_mode;
    float traj[6][64][2];   // ego frame metres: x forward, y left
    int n_long; float long_path[128][2]; float metres_per_block;
};
#endif

// ---- inputs: Auto Drive (agent A) -----------------------------------------------------------
#include "auto_drive.h"

namespace gta2dx9 {
namespace {

constexpr float kPi = 3.14159265f;
constexpr float kStep = 1.0f / 30.0f;   // GTA2 moves one fixed step a rendered frame

float Clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }
float Smooth(float v) { v = Clamp01(v); return v * v * (3.0f - 2.0f * v); }
float Lerp(float a, float b, float t) { return a + (b - a) * t; }
float WrapPi(float a) { while (a > kPi) a -= 2.0f * kPi; while (a < -kPi) a += 2.0f * kPi; return a; }

double NowSec() {
    static LARGE_INTEGER f = {};
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) / static_cast<double>(f.QuadPart);
}

bool EnvInt(const char* name, int* out) {
    char b[16] = {};
    if (!GetEnvironmentVariableA(name, b, sizeof b)) return false;
    *out = atoi(b);
    return true;
}

int ParseKey(const char* name) {
    if (!name || !name[0]) return 0;
    if ((name[0] == 'F' || name[0] == 'f') && name[1]) { const int n = atoi(name + 1); if (n >= 1 && n <= 24) return VK_F1 + n - 1; }
    if (!name[1]) return toupper(static_cast<unsigned char>(name[0]));
    if (name[0] == '0' && (name[1] == 'x' || name[1] == 'X')) return static_cast<int>(strtol(name, nullptr, 16));
    return 0;
}

// ---- settings ([auto_drive] in gta2dx9.ini; re-read once a second) --------------------------

struct Config {
    bool viz = true;          // viz: the whole visualisation (nothing is ever drawn while Auto Drive is off)
    bool ribbon = true;       // viz_ribbon: the best trajectory
    bool modes = true;        // viz_modes: the other five modes
    bool longPath = true;     // viz_long: the long-horizon path past the ribbon (faint dots)
    bool route = true;        // viz_route: the route chevrons and the destination beacon/pin
    bool hazard = true;       // viz_hazard: the hazard highlight and the BRAKING cue
    bool hud = true;          // viz_hud: the card
    bool classic = true;      // viz_classic: also in the classic view while Auto Drive is on
    int camera = 2;           // viz_camera: the cinematic camera at start: 0 off, 1 auto, 2 high chase, 3 low chase, 4 orbit, 5 side, 6 front
    int cameraKey = 'K';     // viz_camera_key (not F8: GTA2 opens its Options there)
    float shotSeconds = 8.0f; // viz_camera_shot_seconds (auto: each shot this long)
    float ribbonPct = 1.0f;   // viz_ribbon_pct / 100: plain renderer brightness
    int remixPct = 100;       // viz_remix_emissive_pct: Remix emission
    float remixRail = 0.07f;  // viz_remix_rail_milli / 1000: Remix rail and chevron width, blocks
    float remixLift = 0.08f;  // viz_remix_lift_milli / 1000: extra lift off the road under Remix (its rays' offset and the
                              // road materials' relief swallowed strips 0.025 block up: only their light showed)
    int remixState = 2;       // viz_remix_state (dev): the instance's draw state: 0 none (renders only its light), 1 the
                              // wet layer's opaque probe-board state (texture alpha), 2 the same with the alpha from the factor
    int forceRisk = -1;       // viz_force_risk (dev): the shown risk held at this percent (colour checks); -1 off
    bool remixTest = false;   // viz_remix_test (dev): a standing 1.6 x 1.5 block emissive panel 4 blocks ahead of the car
    bool remixTex = true;     // viz_remix_tex (dev): the materials carry a white albedo texture and the draw call's alpha state
    bool remixMesh = true;    // viz_remix_mesh (dev): 1 one still mesh per layer; 0 an instance per segment (smeared by RR)
    int remixFill = 3;        // viz_remix_fill: 0 rails only; n: a dim solid fill between them, n brightness steps below the rails
    bool screenFallback = false;   // viz_screen (dev): draw the ribbon in screen space (as without Remix instances)
    float alertThreshold = 0.75f;  // the BADAS alert threshold (calibration.json: smoothed >= 0.75)
};
Config g_cfg;
DWORD g_cfgRead = 0;
bool g_cfgLogged = false;

void ReadConfig() {
    if (g_cfgRead && GetTickCount() - g_cfgRead < 1000) return;
    g_cfgRead = GetTickCount();
    const char* ini = ViewModes().devIniPath;
    Config c = g_cfg;
    if (ini && ini[0]) {
        auto I = [&](const char* k, int d) { return static_cast<int>(GetPrivateProfileIntA("auto_drive", k, d, ini)); };
        c.viz = I("viz", 1) != 0;
        c.ribbon = I("viz_ribbon", 1) != 0;
        c.modes = I("viz_modes", 1) != 0;
        c.longPath = I("viz_long", 1) != 0;
        c.route = I("viz_route", 1) != 0;
        c.hazard = I("viz_hazard", 1) != 0;
        c.hud = I("viz_hud", 1) != 0;
        c.classic = I("viz_classic", 1) != 0;
        if (!g_cfgLogged) c.camera = (std::max)(0, (std::min)(6, I("viz_camera", 2)));
        char key[16] = {};
        GetPrivateProfileStringA("auto_drive", "viz_camera_key", "K", key, sizeof key, ini);
        c.cameraKey = ParseKey(key);
        c.shotSeconds = static_cast<float>((std::max)(3, (std::min)(60, I("viz_camera_shot_seconds", 8))));
        c.ribbonPct = (std::max)(10, (std::min)(300, I("viz_ribbon_pct", 100))) / 100.0f;
        c.remixPct = (std::max)(5, (std::min)(1000, I("viz_remix_emissive_pct", 100)));
        c.remixRail = (std::max)(10, (std::min)(400, I("viz_remix_rail_milli", 70))) / 1000.0f;
        c.remixFill = (std::max)(0, (std::min)(6, I("viz_remix_fill", 3)));
        c.remixMesh = I("viz_remix_mesh", 1) != 0;
        c.remixTex = I("viz_remix_tex", 1) != 0;
        c.remixTest = I("viz_remix_test", 0) != 0;
        c.forceRisk = I("viz_force_risk", -1);
        c.remixState = (std::max)(0, (std::min)(2, I("viz_remix_state", 2)));
        c.remixLift = (std::max)(0, (std::min)(500, I("viz_remix_lift_milli", 80))) / 1000.0f;
        c.screenFallback = I("viz_screen", 0) != 0;
    }
    int e = 0;
    if (EnvInt("GTA2DX9_AD_VIZ", &e)) c.viz = e != 0;
    if (!g_cfgLogged && EnvInt("GTA2DX9_AD_CAM", &e)) c.camera = (std::max)(0, (std::min)(6, e));
    if (EnvInt("GTA2DX9_AD_VIZ_SCREEN", &e)) c.screenFallback = e != 0;
    g_cfg = c;
    if (!g_cfgLogged) {
        g_cfgLogged = true;
        Log("ad viz: viz %d ribbon %d modes %d long %d route %d hazard %d hud %d classic %d camera %d (key 0x%02X, %.0f s shots), "
            "remix emission %d%%, BADAS link %s, auto drive %s",
            c.viz, c.ribbon, c.modes, c.longPath, c.route, c.hazard, c.hud, c.classic, c.camera, c.cameraKey, c.shotSeconds,
            c.remixPct, AD_VIZ_BADAS_LINK ? "badas_link.h" : "stand-in (GTA2DX9_BADAS_MOCK)",
            "auto_drive.h");
    }
}

// ---- the car ---------------------------------------------------------------------------------

struct Pose {
    double t = 0.0;            // game seconds (renderer frames / 30)
    float x = 0, y = 0, z = 0; // renderer frame: x east, y up, z north (blocks); y the road under the car
    float nx = 0, nz = 1;      // the nose, unit
    float halfW = 0.25f, halfL = 0.5f;
    bool valid = false;
};
Pose g_pose;                    // this frame
std::vector<Pose> g_hist;       // the last 3 s
float g_speedBps = 0.0f;        // blocks a second, signed along the nose, smoothed
float g_yawRate = 0.0f;         // rad/s, + to the left, smoothed
double g_gameT = 0.0;
int g_lastFrame = -1;

void LeftOf(float nx, float nz, float* lx, float* lz) { *lx = -nz; *lz = nx; }

bool GroundY(float x, float z, float ceiling, float* y) { return VehicleFxGroundAt(x, z, ceiling, y); }

void UpdatePose(int frame) {
    const PlayerState& p = ViewPlayer();
    Pose np;
    np.t = frame * kStep;
    if (p.valid && p.inVehicle) {
        np.valid = true;
        np.x = p.x;
        np.z = static_cast<float>(gta2::kMapHeight) - p.y;
        np.y = p.z;
        if (p.facingKnown) { np.nx = p.dirX; np.nz = -p.dirY; }
        CarFootprint feet[48];
        const int n = CarBodiesFootprints(feet, 48);
        for (int i = 0; i < n; ++i) {
            if (feet[i].object != reinterpret_cast<uintptr_t>(p.vehicleSprite)) continue;
            np.x = feet[i].cx; np.z = feet[i].cz; np.y = feet[i].cy;
            const float l = std::hypot(feet[i].fx, feet[i].fz);
            if (l > 1e-4f) { np.nx = feet[i].fx / l; np.nz = feet[i].fz / l; }
            np.halfW = feet[i].hx; np.halfL = feet[i].hz;
            break;
        }
        float gy;
        if (GroundY(np.x, np.z, np.y + 0.75f, &gy)) np.y = gy;
        const float l = std::hypot(np.nx, np.nz);
        if (l > 1e-4f) { np.nx /= l; np.nz /= l; } else { np.nx = 0; np.nz = 1; }
    }
    if (np.valid && g_pose.valid) {
        const float dt = static_cast<float>(np.t - g_pose.t);
        const float jump = std::hypot(np.x - g_pose.x, np.z - g_pose.z);
        if (dt > 0.0f && dt < 0.5f && jump < 3.0f) {
            const float v = ((np.x - g_pose.x) * np.nx + (np.z - g_pose.z) * np.nz) / dt;
            const float a0 = std::atan2(g_pose.nz, g_pose.nx), a1 = std::atan2(np.nz, np.nx);
            const float w = WrapPi(a1 - a0) / dt;
            const float k = 1.0f - std::exp(-dt / 0.25f);
            g_speedBps += (v - g_speedBps) * k;
            g_yawRate += ((std::max)(-3.0f, (std::min)(3.0f, w)) - g_yawRate) * k;
        } else if (jump >= 3.0f) {
            g_hist.clear();
            g_speedBps = 0.0f; g_yawRate = 0.0f;
        }
    }
    g_pose = np;
    g_gameT = np.t;
    if (np.valid) {
        g_hist.push_back(np);
        while (!g_hist.empty() && np.t - g_hist.front().t > 3.0) g_hist.erase(g_hist.begin());
    } else {
        g_hist.clear();
    }
}

// Inside the player's own car's footprint (his own figure at the wheel, drawn in the cab).
bool InOwnCar(float x, float z) {
    if (!g_pose.valid) return false;
    float lx, lz;
    LeftOf(g_pose.nx, g_pose.nz, &lx, &lz);
    const float dx = x - g_pose.x, dz = z - g_pose.z;
    return std::fabs(dx * g_pose.nx + dz * g_pose.nz) < g_pose.halfL + 0.15f && std::fabs(dx * lx + dz * lz) < g_pose.halfW + 0.15f;
}

// The car's pose at game time t (interpolated); the current one when t is outside the kept span
// (another clock, or a stale output).
Pose PoseAt(double t) {
    if (g_hist.empty()) return g_pose;
    if (t >= g_hist.back().t || t < g_hist.front().t - 0.05) return g_hist.back();
    for (size_t i = g_hist.size() - 1; i > 0; --i) {
        const Pose& a = g_hist[i - 1];
        const Pose& b = g_hist[i];
        if (t >= a.t) {
            const float u = b.t > a.t ? static_cast<float>((t - a.t) / (b.t - a.t)) : 0.0f;
            Pose o = b;
            o.t = t;
            o.x = Lerp(a.x, b.x, u); o.y = Lerp(a.y, b.y, u); o.z = Lerp(a.z, b.z, u);
            o.nx = Lerp(a.nx, b.nx, u); o.nz = Lerp(a.nz, b.nz, u);
            const float l = std::hypot(o.nx, o.nz);
            if (l > 1e-4f) { o.nx /= l; o.nz /= l; }
            return o;
        }
    }
    return g_hist.front();
}

// ---- Auto Drive state ---------------------------------------------------------------------

enum class AdState { Off = 0, Driving, Arrived, Braking, Stuck, HandBack };
const char* AdStateName(AdState s) {
    switch (s) {
        case AdState::Driving: return "DRIVING";
        case AdState::Arrived: return "ARRIVED";
        case AdState::Braking: return "BRAKING";
        case AdState::Stuck: return "STUCK";
        case AdState::HandBack: return "TAKE THE WHEEL";
        default: return "OFF";
    }
}

struct AdInfo {
    AdState state = AdState::Off;
    bool haveDest = false;
    float destX = 0, destZ = 0;        // renderer frame
    float remainingBlocks = -1.0f;
    float etaSeconds = -1.0f;
    std::vector<float> routeX, routeZ; // renderer frame, from near the car on
    float speedMps = -1.0f;            // Auto Drive's own reading of the car's speed (< 0: none, measure it)
    float maxMps = -1.0f;              // the speed Auto Drive allows itself here (cruise, corner...)
    const char* hold = "";             // what holds the car back now ("red light", "car ahead", ...)
};
AdInfo g_ad;
AdState g_adPrev = AdState::Off;
double g_arrivedAt = -1.0;

// ---- BADAS --------------------------------------------------------------------------------

struct Pred {
    bool valid = false;
    uint32_t seq = 0;
    double t = 0.0;
    Pose anchor;
    int nModes = 0, nSteps = 0;
    float dt = 0.1f;
    float prob[6] = {};
    int best = 0;
    float traj[6][64][2] = {};
    int nLong = 0;
    float lng[128][2] = {};
    float mpb = 4.0f;
    float riskQ = 0, riskS = 0;
    bool alert = false;
    float speedMps = 0;
};
Pred g_cur, g_prev;
float g_blend = 1.0f;             // 0..1 from the previous output to the newest
double g_lastNewAt = -100.0;      // wall clock of the newest output
bool g_badasOnline = false;
float g_riskShown = 0.0f;         // the smoothed risk, eased for the picture
float g_alertShown = 0.0f;        // 0..1 the alert's weight, eased
float g_brakeShown = 0.0f;        // 0..1 the BRAKING cue
float g_modeShown[6] = {};        // the mode weights, eased
float g_riskHist[100] = {};       // the shown risk, every 0.1 s game time, the last 10 s (ring)
int g_riskHistAt = 0;
double g_riskHistT = -1.0;
int g_intentTurn = 0;             // the best mode's intent: -1 left, 0 straight, 1 right
int g_intentSpeed = 0;            // -1 braking, 0 holding, 1 accelerating
float g_intentAccel = 0.0f;       // m/s^2 over the first two seconds of the best mode
float g_tripStart = -1.0f;        // blocks to go when this drive began (the trip card's progress)

// The visualisation's own stand-in for the BADAS output (GTA2DX9_AD_VIZ_MOCK=1, or GTA2DX9_BADAS_MOCK=1
// while badas_link.h is not in the tree; 2 adds a scripted risk pulse every 24 s for judging the colours). Six constant-turn arcs round the car's measured speed and
// turn (the best one follows the Auto Drive route when there is one), a risk from the time to the
// nearest car or person on the best path, and the edge model's smoother (rise 0.85, fall 0.5).
int MockLevel() {
    static int level = -1;
    if (level < 0) {
        int e = 0;
        level = EnvInt("GTA2DX9_AD_VIZ_MOCK", &e) ? (std::max)(0, e) : 0;
        if (!AD_VIZ_BADAS_LINK && !level && EnvInt("GTA2DX9_BADAS_MOCK", &e)) level = (std::max)(0, e);
    }
    return level;
}

bool VizMockLatest(BadasOutput* out) {
    const int level = MockLevel();
    if (level <= 0 || !g_pose.valid) return false;
    static BadasOutput o = {};
    static double lastT = -1.0;
    static float smoothed = 0.0f;
    const double now = g_gameT;
    if (lastT >= 0.0 && now - lastT < 0.125 && now >= lastT) { *out = o; return o.seq != 0; }
    lastT = now;
    const float mpb = 4.0f;
    o.seq += 1;
    o.t_game = now;
    o.metres_per_block = mpb;
    o.n_modes = 6;
    o.n_steps = 64;
    o.dt = 0.1f;
    const float v = (std::max)(0.0f, g_speedBps) * mpb;   // m/s
    o.speed_mps = v;
    static const float kTurn[6] = {0.0f, 0.18f, -0.18f, 0.45f, -0.45f, 0.0f};
    static const float kSpeed[6] = {1.0f, 0.96f, 0.96f, 0.85f, 0.85f, 0.45f};
    static const float kProb[6] = {0.52f, 0.14f, 0.12f, 0.08f, 0.07f, 0.07f};
    for (int m = 0; m < 6; ++m) {
        float x = 0, y = 0, th = 0;
        const float w = g_yawRate + kTurn[m] * (0.4f + (std::min)(1.0f, v / 12.0f));
        for (int k = 0; k < 64; ++k) {
            const float vk = v * kSpeed[m] * (m == 5 ? (std::max)(0.0f, 1.0f - k * 0.02f) : 1.0f);
            th += w * o.dt;
            x += vk * std::cos(th) * o.dt;
            y += vk * std::sin(th) * o.dt;
            o.traj[m][k][0] = x;
            o.traj[m][k][1] = y;
        }
        o.mode_prob[m] = kProb[m];
    }
    o.best_mode = 0;
    // The best mode along the route ahead, when Auto Drive has one (the planner leads the car): the route from
    // the point on it nearest the car, blended in from the car's own heading over the first 3 blocks (the route
    // runs down the road's middle, the car in its lane).
    if (g_ad.routeX.size() >= 2 && v > 0.5f) {
        const std::vector<float>& rx = g_ad.routeX;
        const std::vector<float>& rz = g_ad.routeZ;
        float best = 1e9f, s0 = 0.0f, acc = 0.0f;
        for (size_t i = 0; i + 1 < rx.size(); ++i) {
            const float dx = rx[i + 1] - rx[i], dz = rz[i + 1] - rz[i], L2 = dx * dx + dz * dz, L = std::sqrt(L2);
            const float u = L2 > 1e-8f ? Clamp01(((g_pose.x - rx[i]) * dx + (g_pose.z - rz[i]) * dz) / L2) : 0.0f;
            const float d = std::hypot(rx[i] + dx * u - g_pose.x, rz[i] + dz * u - g_pose.z);
            if (d < best) { best = d; s0 = acc + u * L; }
            acc += L;
        }
        float lx, lz;
        LeftOf(g_pose.nx, g_pose.nz, &lx, &lz);
        for (int k = 0; k < 64; ++k) {
            const float want = v / mpb * o.dt * (k + 1);
            // the route point at s0 + want
            float s = s0 + want, a2 = 0.0f, px = rx.back(), pz = rz.back();
            for (size_t i = 0; i + 1 < rx.size(); ++i) {
                const float L = std::hypot(rx[i + 1] - rx[i], rz[i + 1] - rz[i]);
                if (a2 + L >= s) { const float u = L > 1e-5f ? (s - a2) / L : 0.0f; px = rx[i] + (rx[i + 1] - rx[i]) * u; pz = rz[i] + (rz[i + 1] - rz[i]) * u; break; }
                a2 += L;
            }
            const float sx = g_pose.x + g_pose.nx * want, sz = g_pose.z + g_pose.nz * want;
            const float w = Smooth(want / 3.0f);
            const float wx = Lerp(sx, px, w) - g_pose.x, wz = Lerp(sz, pz, w) - g_pose.z;
            o.traj[0][k][0] = (wx * g_pose.nx + wz * g_pose.nz) * mpb;
            o.traj[0][k][1] = (wx * lx + wz * lz) * mpb;
        }
    }
    // Risk: the time to the nearest car or person within 0.55 block of the best path.
    float tHit = 99.0f;
    {
        float lx, lz;
        LeftOf(g_pose.nx, g_pose.nz, &lx, &lz);
        auto test = [&](float ox, float oz) {
            for (int k = 0; k < 40; k += 2) {
                const float px = g_pose.x + (o.traj[0][k][0] * g_pose.nx + o.traj[0][k][1] * lx) / mpb;
                const float pz = g_pose.z + (o.traj[0][k][0] * g_pose.nz + o.traj[0][k][1] * lz) / mpb;
                if (std::hypot(ox - px, oz - pz) < 0.42f) { tHit = (std::min)(tHit, (k + 1) * o.dt); return; }
            }
        };
        CarFootprint feet[48];
        const int n = CarBodiesFootprints(feet, 48);
        for (int i = 0; i < n; ++i) {
            if (std::hypot(feet[i].cx - g_pose.x, feet[i].cz - g_pose.z) < 0.3f) continue;   // ourselves
            test(feet[i].cx, feet[i].cz);
        }
        for (const AimPed& ap : LiveAimPeds()) if (!ap.corpse && !InOwnCar(ap.x, ap.z)) test(ap.x, ap.z);
    }
    float q = tHit < 90.0f ? Clamp01(1.1f - tHit / 2.6f) : 0.04f;
    if (v < 1.0f) q *= v;   // standing still is not a risk
    if (level >= 2) {
        const float ph = std::fmod(static_cast<float>(now), 24.0f);
        q = (std::max)(q, ph > 14.0f && ph < 19.0f ? 0.97f : (ph > 11.0f && ph <= 14.0f ? 0.25f + 0.1f * (ph - 11.0f) : 0.0f));
    }
    o.risk_q = q;
    const float a = q > smoothed ? 0.85f : 0.5f;
    smoothed += (q - smoothed) * a;
    o.risk_smoothed = smoothed;
    o.alert = smoothed >= 0.75f ? 1 : 0;
    o.n_long = 0;
    *out = o;
    return true;
}

bool ReadBadas(BadasOutput* out) {
    if (MockLevel() > 0) return VizMockLatest(out);
#if AD_VIZ_BADAS_LINK
    return BadasLatest(out);
#else
    return false;
#endif
}

void ReadInputs() {
    // BADAS
    BadasOutput o;
    memset(&o, 0, sizeof o);
    const bool got = ReadBadas(&o);
    const double now = NowSec();
    if (got && o.n_modes > 0 && o.n_steps > 1 && (!g_cur.valid || o.seq != g_cur.seq)) {
        g_prev = g_cur;
        Pred& p = g_cur;
        p.valid = true;
        p.seq = o.seq;
        p.t = o.t_game;
        p.anchor = PoseAt(o.t_game);
        p.nModes = (std::min)(6, o.n_modes);
        p.nSteps = (std::min)(64, o.n_steps);
        p.dt = o.dt > 0.0f ? o.dt : 0.1f;
        p.best = (o.best_mode >= 0 && o.best_mode < p.nModes) ? o.best_mode : 0;
        memcpy(p.prob, o.mode_prob, sizeof p.prob);
        memcpy(p.traj, o.traj, sizeof p.traj);
        p.nLong = (std::max)(0, (std::min)(128, o.n_long));
        memcpy(p.lng, o.long_path, sizeof p.lng);
        p.mpb = o.metres_per_block > 0.1f ? o.metres_per_block : 4.0f;
        p.riskQ = o.risk_q;
        p.riskS = o.risk_smoothed;
        p.alert = o.alert != 0;
        p.speedMps = o.speed_mps;
        // A new output eases in over a quarter second (two outputs at 8 Hz), from where the last one was shown.
        // (a change of the best mode morphs the old best line into the new one: ShownMode pairs them)
        g_blend = g_prev.valid && g_prev.nSteps == p.nSteps && now - g_lastNewAt < 1.0 ? 0.0f : 1.0f;
        g_lastNewAt = now;
    }
    g_badasOnline = g_cur.valid && now - g_lastNewAt < 1.5;
    if (!g_badasOnline && now - g_lastNewAt > 3.0) g_cur.valid = false;

    // Auto Drive
    AdInfo ad;
    {
        const AutoDriveState& st = AutoDrive();
        switch (st.mode) {
            case AutoDriveMode::Driving: ad.state = AdState::Driving; break;
            case AutoDriveMode::Arrived: ad.state = AdState::Arrived; break;
            case AutoDriveMode::BadasBrake: ad.state = AdState::Braking; break;
            case AutoDriveMode::Stuck: ad.state = AdState::Stuck; break;
            case AutoDriveMode::HandedBack: ad.state = AdState::HandBack; break;   // the core gave up: its reason in hold
            default: ad.state = AdState::Off; break;
        }
        if (ad.state != AdState::Off) {
            ad.haveDest = true;
            ad.destX = st.destX;
            ad.destZ = static_cast<float>(gta2::kMapHeight) - st.destY;
            const float mpb = st.metresPerBlock > 0.1f ? st.metresPerBlock : kCityMapMetresPerBlock;
            ad.remainingBlocks = st.distanceM / mpb;
            ad.speedMps = st.speedMps;
            ad.maxMps = st.cruiseMps;
            ad.hold = st.hold ? st.hold : "";
            const float v = (std::max)(std::fabs(st.speedMps), 0.5f * st.cruiseMps);
            if (v > 0.5f && ad.state != AdState::Arrived && ad.state != AdState::HandBack) ad.etaSeconds = st.distanceM / v;
            std::vector<float> xs, ys, zs;
            if (AutoDriveRoute(&xs, &ys, &zs)) {
                for (size_t i = 0; i < xs.size() && i < ys.size(); ++i) {
                    ad.routeX.push_back(xs[i]);
                    ad.routeZ.push_back(static_cast<float>(gta2::kMapHeight) - ys[i]);
                }
            }
        }
    }
    // The route ahead in the game's frame, a point a block, every half second (scripted drivers steer by it:
    // gamerun/adpilot.py stands in for Auto Drive's own steering until auto_drive.h is in the tree).
    {
        static double lastRoute = 0.0;
        if (!ad.routeX.empty() && now - lastRoute > 0.5) {
            lastRoute = now;
            char line[1400];
            int n = snprintf(line, sizeof line, "ad viz: route");
            float acc = 1e9f, px = 0, pz = 0;
            int pts = 0;
            for (size_t i = 0; i < ad.routeX.size() && pts < 40 && n < static_cast<int>(sizeof line) - 24; ++i) {
                if (acc < 1.0f && i + 1 < ad.routeX.size()) { acc += std::hypot(ad.routeX[i] - px, ad.routeZ[i] - pz); px = ad.routeX[i]; pz = ad.routeZ[i]; continue; }
                acc = 0.0f; px = ad.routeX[i]; pz = ad.routeZ[i];
                n += snprintf(line + n, sizeof line - n, " %.1f,%.1f", ad.routeX[i], static_cast<float>(gta2::kMapHeight) - ad.routeZ[i]);
                ++pts;
            }
            Log("%s", line);
        }
    }
    if (ad.state == AdState::Arrived && g_adPrev != AdState::Arrived) g_arrivedAt = now;
    g_adPrev = ad.state;
    g_ad = ad;
}

// ---- risk colours ---------------------------------------------------------------------------

struct Rgb { float r, g, b; };
// The BADAS palette: the future trajectory in mint (#2EE6B0), shifting to amber (#F59E0B) and red (#EF4444) with
// the smoothed risk (red from the 0.75 alert); the past path violet (#8B5CF6), the speed cyan (#22D3EE).
constexpr Rgb kMint = {0.180f, 0.902f, 0.690f}, kMintDeep = {0.122f, 0.847f, 0.643f} /* #1FD8A4 */, kAmber = {0.961f, 0.620f, 0.043f},
              kRed = {0.937f, 0.267f, 0.267f}, kViolet = {0.545f, 0.361f, 0.965f}, kCyanUi = {0.133f, 0.827f, 0.933f};
Rgb RiskColour(float r) {
    static const float kAt[4] = {0.0f, 0.35f, 0.60f, 0.75f};
    static const Rgb kC[4] = {kMintDeep, kMintDeep, kAmber, kRed};
    r = Clamp01(r);
    for (int i = 0; i < 3; ++i) {
        if (r <= kAt[i + 1]) {
            const float u = Smooth((r - kAt[i]) / (kAt[i + 1] - kAt[i]));
            return {Lerp(kC[i].r, kC[i + 1].r, u), Lerp(kC[i].g, kC[i + 1].g, u), Lerp(kC[i].b, kC[i + 1].b, u)};
        }
    }
    return kRed;
}
Rgb Pale(Rgb c, float w) { return {Lerp(c.r, 1.0f, w), Lerp(c.g, 1.0f, w), Lerp(c.b, 1.0f, w)}; }

// ---- the paths in the world -----------------------------------------------------------------

struct PathPt {
    float x, y, z;     // on the road (+ lift)
    float lx, lz;      // left, unit, horizontal
    float s;           // blocks from the start
};

// World points of one mode of one output (its own anchor), n steps.
void ModeWorld(const Pred& p, int m, std::vector<float>* xs, std::vector<float>* zs) {
    xs->clear(); zs->clear();
    float lx, lz;
    LeftOf(p.anchor.nx, p.anchor.nz, &lx, &lz);
    for (int k = 0; k < p.nSteps; ++k) {
        const float fx = p.traj[m][k][0] / p.mpb, fy = p.traj[m][k][1] / p.mpb;
        xs->push_back(p.anchor.x + p.anchor.nx * fx + lx * fy);
        zs->push_back(p.anchor.z + p.anchor.nz * fx + lz * fy);
    }
}

// The shown polyline of mode m: the newest output eased from the last one, starting at the car.
bool ShownMode(int m, std::vector<float>* xs, std::vector<float>* zs) {
    if (!g_cur.valid || m >= g_cur.nModes) return false;
    ModeWorld(g_cur, m, xs, zs);
    if (g_blend < 1.0f && g_prev.valid && m < g_prev.nModes) {
        std::vector<float> px, pz;
        // the previous output's best mode morphs into the new best; the others pair by index
        const int pm = (m == g_cur.best) ? g_prev.best : (m == g_prev.best ? g_cur.best : m);
        ModeWorld(g_prev, pm < g_prev.nModes ? pm : m, &px, &pz);
        const float u = Smooth(g_blend);
        for (size_t k = 0; k < xs->size() && k < px.size(); ++k) {
            (*xs)[k] = Lerp(px[k], (*xs)[k], u);
            (*zs)[k] = Lerp(pz[k], (*zs)[k], u);
        }
    }
    // Prepend where the output's clock started (the car's position then), so the line begins at the car.
    xs->insert(xs->begin(), g_cur.anchor.x);
    zs->insert(zs->begin(), g_cur.anchor.z);
    xs->insert(xs->begin(), g_cur.anchor.x - g_cur.anchor.nx * 1.5f);
    zs->insert(zs->begin(), g_cur.anchor.z - g_cur.anchor.nz * 1.5f);
    return xs->size() >= 2;
}

// Cuts a polyline where it passes the car's nose (the car has moved on since the output's clock) and
// resamples it every `step` blocks on the road, at most `maxLen`.
void BuildPath(const std::vector<float>& xs, const std::vector<float>& zs, float startAhead, float step, float maxLen, float lift,
               std::vector<PathPt>* out) {
    out->clear();
    if (xs.size() < 2 || !g_pose.valid) return;
    // the arc length of the point nearest the car's centre, then that plus the nose
    float best = 1e9f, sCar = 0.0f, acc = 0.0f;
    for (size_t i = 0; i + 1 < xs.size(); ++i) {
        const float ax = xs[i], az = zs[i], bx = xs[i + 1], bz = zs[i + 1];
        const float dx = bx - ax, dz = bz - az, L2 = dx * dx + dz * dz, L = std::sqrt(L2);
        float u = L2 > 1e-8f ? ((g_pose.x - ax) * dx + (g_pose.z - az) * dz) / L2 : 0.0f;
        u = Clamp01(u);
        const float d = std::hypot(ax + dx * u - g_pose.x, az + dz * u - g_pose.z);
        if (d < best) { best = d; sCar = acc + u * L; }
        acc += L;
        if (acc > sCar + 6.0f && best < 0.5f) break;
    }
    float total = 0.0f;
    for (size_t i = 0; i + 1 < xs.size(); ++i) total += std::hypot(xs[i + 1] - xs[i], zs[i + 1] - zs[i]);
    const float s0 = sCar + startAhead, s1 = (std::min)(total, s0 + maxLen);
    if (s1 - s0 < step) return;
    size_t seg = 0;
    float segStart = 0.0f;
    float ceiling = g_pose.y + 0.75f;
    for (float s = s0; s <= s1 + 1e-4f; s += step) {
        while (seg + 1 < xs.size()) {
            const float L = std::hypot(xs[seg + 1] - xs[seg], zs[seg + 1] - zs[seg]);
            if (s <= segStart + L || seg + 2 >= xs.size()) break;
            segStart += L; ++seg;
        }
        const float L = std::hypot(xs[seg + 1] - xs[seg], zs[seg + 1] - zs[seg]);
        const float u = L > 1e-5f ? Clamp01((s - segStart) / L) : 0.0f;
        PathPt p;
        p.x = xs[seg] + (xs[seg + 1] - xs[seg]) * u;
        p.z = zs[seg] + (zs[seg + 1] - zs[seg]) * u;
        float gy = 0.0f;
        if (GroundY(p.x, p.z, ceiling, &gy)) { p.y = gy; ceiling = gy + 0.75f; }
        else p.y = out->empty() ? g_pose.y : out->back().y - lift;
        p.y += lift;
        p.s = s - s0;
        p.lx = 0; p.lz = 0;
        out->push_back(p);
    }
    // left vectors from the smoothed tangent
    const size_t n = out->size();
    for (size_t i = 0; i < n; ++i) {
        const PathPt& a = (*out)[i > 0 ? i - 1 : 0];
        const PathPt& b = (*out)[i + 1 < n ? i + 1 : n - 1];
        float tx = b.x - a.x, tz = b.z - a.z;
        const float l = std::hypot(tx, tz);
        if (l < 1e-5f) { tx = g_pose.nx; tz = g_pose.nz; } else { tx /= l; tz /= l; }
        LeftOf(tx, tz, &(*out)[i].lx, &(*out)[i].lz);
    }
    // a step in the road (a kerb into a wall, a drop) ends the path there
    for (size_t i = 1; i < out->size(); ++i) {
        if (std::fabs((*out)[i].y - (*out)[i - 1].y) > 0.45f) { out->resize(i); break; }
    }
}

// ---- the hazard -------------------------------------------------------------------------------

struct Hazard {
    bool valid = false;
    bool ped = false;
    uintptr_t object = 0;
    float cx = 0, cy = 0, cz = 0, rx = 1, rz = 0, fx = 0, fz = 1, hx = 0.15f, hz = 0.15f;
    float weight = 0.0f;   // eased 0..1
    double seenAt = -10.0;
};
Hazard g_haz;

void FindHazard(const std::vector<PathPt>& path, double now, float dt) {
    const bool want = g_cfg.hazard && g_badasOnline && (g_riskShown > 0.45f || g_cur.alert);
    Hazard pick;
    if (want && path.size() >= 2) {
        float bestScore = 1e9f;
        auto score = [&](float ox, float oz, float radius) {
            float best = 1e9f;
            for (size_t i = 0; i < path.size(); i += 2) {
                const float d = std::hypot(ox - path[i].x, oz - path[i].z) - radius;
                if (d < best) best = d + path[i].s * 0.04f;
            }
            return best;
        };
        CarFootprint feet[48];
        const int n = CarBodiesFootprints(feet, 48);
        for (int i = 0; i < n; ++i) {
            const CarFootprint& f = feet[i];
            if (std::hypot(f.cx - g_pose.x, f.cz - g_pose.z) < 0.3f) continue;
            const float s = score(f.cx, f.cz, (std::min)(f.hx, f.hz));
            if (s < 1.0f && s < bestScore) {
                bestScore = s;
                pick.valid = true; pick.ped = false; pick.object = f.object;
                pick.cx = f.cx; pick.cy = f.cy; pick.cz = f.cz; pick.rx = f.rx; pick.rz = f.rz; pick.fx = f.fx; pick.fz = f.fz;
                pick.hx = f.hx; pick.hz = f.hz;
            }
        }
        for (const AimPed& ap : LiveAimPeds()) {
            if (ap.corpse || InOwnCar(ap.x, ap.z)) continue;
            const float s = score(ap.x, ap.z, 0.1f) - 0.15f;   // a person counts a little nearer
            if (s < 1.0f && s < bestScore) {
                bestScore = s;
                pick.valid = true; pick.ped = true; pick.object = ap.object;
                pick.cx = ap.x; pick.cy = ap.y; pick.cz = ap.z; pick.rx = 1; pick.rz = 0; pick.fx = 0; pick.fz = 1;
                pick.hx = 0.16f; pick.hz = 0.16f;
            }
        }
    }
    if (pick.valid) {
        const float w = g_haz.weight;
        const bool same = g_haz.valid && g_haz.object == pick.object;
        // a new target takes over only once the old one has been gone a moment (no flicker between two)
        if (same || !g_haz.valid || now - g_haz.seenAt > 0.5) {
            pick.weight = same ? w : (g_haz.valid ? w * 0.5f : 0.0f);
            g_haz = pick;
        }
        g_haz.seenAt = now;
    }
    const bool on = g_haz.valid && now - g_haz.seenAt < 0.6;
    g_haz.weight += ((on ? 1.0f : 0.0f) - g_haz.weight) * (1.0f - std::exp(-dt / (on ? 0.12f : 0.35f)));
    if (!on && g_haz.weight < 0.02f) g_haz.valid = false;
}

// ---- the frame's shapes, shared by both renderers -------------------------------------------

struct Shapes {
    std::vector<PathPt> ribbon;     // the band: the best mode, then the route on from where it ends
    float ribbonHalf = 0.25f;
    float trajLen = 0.0f;           // how much of the band is the prediction (the rest is the route)
    std::vector<PathPt> modes[6];
    float modeW[6] = {};
    std::vector<PathPt> trail;      // the last ~3 s driven (violet)
    bool turn = false;              // a turn on the band within 60 m
    PathPt turnAt = {};
    int turnDir = 0;                // -1 left, 1 right
    bool beacon = false;
    float bx = 0, by = 0, bz = 0;
    Rgb colour = kMint;
    bool stub = false;              // standing: the short stub
};
Shapes g_shapes;
bool g_active = false;

// The route on from the point of it nearest (x, z): its points after that, renderer frame.
void RouteFrom(float x, float z, std::vector<float>* xs, std::vector<float>* zs) {
    const std::vector<float>& rx = g_ad.routeX;
    const std::vector<float>& rz = g_ad.routeZ;
    if (rx.size() < 2) return;
    size_t best = 0;
    float bd = 1e9f;
    for (size_t k = 0; k < rx.size(); ++k) {
        const float d = std::hypot(rx[k] - x, rz[k] - z);
        if (d < bd) { bd = d; best = k; }
    }
    if (bd > 2.5f) return;   // the prediction left the route: the band ends with it
    for (size_t k = best + 1; k < rx.size(); ++k) { xs->push_back(rx[k]); zs->push_back(rz[k]); }
}

void BuildShapes(float dt) {
    (void)dt;
    Shapes& S = g_shapes;
    S = Shapes();
    S.colour = RiskColour((std::max)(g_riskShown, 0.9f * g_brakeShown));   // Auto Drive braking for BADAS reads red too
    S.ribbonHalf = (std::max)(0.19f, (std::min)(0.46f, g_pose.halfW * 1.12f));   // a little wider than the car
    const float mpb = g_cur.valid ? g_cur.mpb : kCityMapMetresPerBlock;
    std::vector<float> xs, zs;
    if (g_cfg.ribbon) {
        bool have = ShownMode(g_cur.best, &xs, &zs);
        float predLen = 0.0f;
        for (size_t k = 1; k < xs.size(); ++k) predLen += std::hypot(xs[k] - xs[k - 1], zs[k] - zs[k - 1]);
        if (!have) {   // no BADAS output: the band is the route (from behind the car)
            xs.assign({g_pose.x - g_pose.nx * 1.5f, g_pose.x}); zs.assign({g_pose.z - g_pose.nz * 1.5f, g_pose.z});
            predLen = 1.5f;
            have = true;
        }
        if (g_cfg.route && !xs.empty()) RouteFrom(xs.back(), zs.back(), &xs, &zs);
        // On an alert (or Auto Drive braking for BADAS) the band shortens to where the car would stop.
        const float v = (std::max)(0.0f, g_speedBps);
        const float stop = v * v / (2.0f * 2.6f) + 0.8f;
        const float hot = (std::max)(g_alertShown, g_brakeShown);
        const float maxLen = Lerp(36.0f, (std::max)(2.2f, stop), hot);   // at least a car length past the nose: the red reads
        BuildPath(xs, zs, -g_pose.halfL - 0.08f, 0.15f, maxLen + g_pose.halfL, 0.02f, &S.ribbon);   // from just behind the rear bumper
        S.trajLen = predLen;
        if (S.ribbon.empty() || S.ribbon.back().s < 1.6f) {
            std::vector<float> sx = {g_pose.x - g_pose.nx, g_pose.x + g_pose.nx * 4.0f}, sz = {g_pose.z - g_pose.nz, g_pose.z + g_pose.nz * 4.0f};
            BuildPath(sx, sz, -g_pose.halfL * 0.7f, 0.15f, 2.6f, 0.02f, &S.ribbon);
            S.stub = true;
        }
        // The next turn on the band within 60 m: where its heading has turned 35 degrees over 1.5 blocks.
        const size_t n = S.ribbon.size();
        const int span = 10;   // 1.5 blocks at 0.15
        for (size_t k = 0; k + span < n && !S.stub; ++k) {
            if (S.ribbon[k].s < 1.0f) continue;
            if (S.ribbon[k].s * mpb > 60.0f) break;
            const PathPt& a = S.ribbon[k];
            const PathPt& b = S.ribbon[k + span];
            const float ta = std::atan2(-a.lx, a.lz), tb = std::atan2(-b.lx, b.lz);   // forward = (lz, -lx)
            const float d = WrapPi(tb - ta);
            if (std::fabs(d) > 0.61f) {
                S.turn = true;
                S.turnAt = S.ribbon[k + span / 2];
                S.turnDir = d > 0 ? -1 : 1;
                break;
            }
        }
    }
    if (g_cfg.modes && g_cur.valid) {
        float maxP = 1e-3f;
        for (int m = 0; m < g_cur.nModes; ++m) if (m != g_cur.best) maxP = (std::max)(maxP, g_cur.prob[m]);
        const float lowRisk = 1.0f - Smooth((g_riskShown - 0.45f) / 0.15f);   // only while the risk is low or medium
        for (int m = 0; m < g_cur.nModes; ++m) {
            const float want = m == g_cur.best ? 0.0f : (0.25f + 0.75f * Clamp01(g_cur.prob[m] / maxP)) * lowRisk;
            g_modeShown[m] += (want - g_modeShown[m]) * (1.0f - std::exp(-kStep / 0.3f));
            if (m == g_cur.best || g_modeShown[m] < 0.03f) continue;
            if (ShownMode(m, &xs, &zs)) BuildPath(xs, zs, g_pose.halfL * 0.85f, 0.3f, 24.0f, 0.02f, &S.modes[m]);
            S.modeW[m] = g_modeShown[m] * Clamp01(0.15f + g_cur.prob[m] * 2.5f);
        }
    }
    // The past path: where the car was over the last ~3 s (the pose history), behind it.
    if (g_cfg.longPath && g_hist.size() >= 3) {
        float acc = 0.0f;
        for (size_t k = g_hist.size(); k-- > 0;) {
            const Pose& h = g_hist[k];
            PathPt p;
            p.x = h.x; p.z = h.z; p.y = h.y + 0.02f;
            if (!S.trail.empty()) acc += std::hypot(p.x - S.trail.back().x, p.z - S.trail.back().z);
            p.s = acc;
            LeftOf(h.nx, h.nz, &p.lx, &p.lz);
            if (std::hypot(p.x - g_pose.x, p.z - g_pose.z) < g_pose.halfL * 0.9f) continue;   // under the car
            if (!S.trail.empty() && std::hypot(p.x - S.trail.back().x, p.z - S.trail.back().z) < 0.12f) continue;
            S.trail.push_back(p);
        }
    }
    if (g_cfg.route && g_ad.haveDest) {
        S.beacon = true;
        S.bx = g_ad.destX; S.bz = g_ad.destZ;
        float gy = g_pose.y;
        if (!GroundY(S.bx, S.bz, g_pose.y + 6.0f, &gy)) gy = g_pose.y;
        S.by = gy;
    }
}

// ---- plain Direct3D -------------------------------------------------------------------------

struct FxV { float x, y, z; D3DCOLOR c; float u, v; };
constexpr DWORD kFxFvf = D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1;
IDirect3DTexture9* g_tex = nullptr;
IDirect3DDevice9* g_texDevice = nullptr;
// rows of the profile texture (v at the row's centre)
constexpr float kRowCore = 0.125f, kRowGlow = 0.375f, kRowLine = 0.625f, kRowSolid = 0.875f;

bool EnsureTexture(IDirect3DDevice9* d) {
    if (g_tex && g_texDevice == d) return true;
    if (g_tex) { g_tex->Release(); g_tex = nullptr; }
    g_texDevice = d;
    if (FAILED(d->CreateTexture(64, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &g_tex, nullptr)) || !g_tex) { g_tex = nullptr; return false; }
    D3DLOCKED_RECT lr;
    if (FAILED(g_tex->LockRect(0, &lr, nullptr, 0))) return false;
    for (int y = 0; y < 4; ++y) {
        uint32_t* row = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(lr.pBits) + y * lr.Pitch);
        for (int x = 0; x < 64; ++x) {
            const float d = std::fabs((x + 0.5f) / 32.0f - 1.0f);   // 0 middle .. 1 edge
            float a = 0.0f;
            if (y == 0) {   // the band: flat and solid, a crisp (one-texel antialiased) edge
                a = 1.0f - Smooth((d - 0.955f) / 0.045f);
            } else if (y == 1) {   // the glow under it
                a = std::exp(-d * d * 3.2f) * (1.0f - Smooth((d - 0.8f) / 0.2f));
            } else if (y == 2) {   // a soft line
                a = std::exp(-d * d * 4.0f) * (1.0f - Smooth((d - 0.75f) / 0.25f));
            } else {
                a = 1.0f - Smooth((d - 0.85f) / 0.15f);
            }
            const uint32_t A = static_cast<uint32_t>(Clamp01(a) * 255.0f + 0.5f);
            row[x] = (A << 24) | 0x00FFFFFFu;
        }
    }
    g_tex->UnlockRect(0);
    return true;
}

D3DCOLOR Col(Rgb c, float a, float k = 1.0f) {
    auto b = [](float v) { return static_cast<uint32_t>(Clamp01(v) * 255.0f + 0.5f); };
    return (b(a) << 24) | (b(c.r * k) << 16) | (b(c.g * k) << 8) | b(c.b * k);
}

std::vector<FxV> g_v;

void PushQuad(const float p[4][3], D3DCOLOR c0, D3DCOLOR c1, float v) {
    // p: left-near, right-near, right-far, left-far
    const FxV a{p[0][0], p[0][1], p[0][2], c0, 0.0f, v}, b{p[1][0], p[1][1], p[1][2], c0, 1.0f, v},
              cc{p[2][0], p[2][1], p[2][2], c1, 1.0f, v}, d{p[3][0], p[3][1], p[3][2], c1, 0.0f, v};
    g_v.push_back(a); g_v.push_back(b); g_v.push_back(cc);
    g_v.push_back(a); g_v.push_back(cc); g_v.push_back(d);
}

// A band along a path: half-width hw(s) and colour/alpha per point.
template <class HalfFn, class ColFn>
void Band(const std::vector<PathPt>& P, HalfFn hw, ColFn col, float v) {
    for (size_t i = 0; i + 1 < P.size(); ++i) {
        const PathPt& a = P[i];
        const PathPt& b = P[i + 1];
        const float ha = hw(a), hb = hw(b);
        const float q[4][3] = {{a.x + a.lx * ha, a.y, a.z + a.lz * ha}, {a.x - a.lx * ha, a.y, a.z - a.lz * ha},
                               {b.x - b.lx * hb, b.y, b.z - b.lz * hb}, {b.x + b.lx * hb, b.y, b.z + b.lz * hb}};
        PushQuad(q, col(a), col(b), v);
    }
}

// A stroke from (x0,y0,z0) to (x1,y1,z1) lying flat, `w` wide.
void Stroke(float x0, float y0, float z0, float x1, float y1, float z1, float w, D3DCOLOR c, float v) {
    float dx = x1 - x0, dz = z1 - z0;
    const float l = std::hypot(dx, dz);
    if (l < 1e-5f) return;
    dx /= l; dz /= l;
    const float lx = -dz * w * 0.5f, lz = dx * w * 0.5f;
    const float q[4][3] = {{x0 + lx, y0, z0 + lz}, {x0 - lx, y0, z0 - lz}, {x1 - lx, y1, z1 - lz}, {x1 + lx, y1, z1 + lz}};
    PushQuad(q, c, c, v);
}

void Flush(IDirect3DDevice9* d) {
    if (g_v.empty()) return;
    const size_t kMax = 3 * 20000;
    for (size_t i = 0; i < g_v.size(); i += kMax) {
        const UINT n = static_cast<UINT>((std::min)(kMax, g_v.size() - i) / 3);
        d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, n, &g_v[i], sizeof(FxV));
    }
    g_v.clear();
}

// The band is solid to its last five blocks, then fades out; it fades in under the car's tail.
float RibbonFade(const PathPt& p, float len) {
    return Smooth(p.s / 0.15f) * (1.0f - Smooth((p.s - (len - 5.0f)) / 5.0f));
}

// The band's half width at s: the car's, narrowing a little toward the far end.
float BandHalf(const Shapes& S, float s, float len) { return S.ribbonHalf * (1.0f - 0.10f * Clamp01(s / (len > 0.01f ? len : 1.0f))); }

// A turn chevron lying on the band at p (a "V" pointing into the turn's side and forward).
template <class Fn>
void TurnChevron(const PathPt& p, int dir, float size, Fn stroke) {
    const float fx = p.lz, fz = -p.lx;                 // forward
    const float sx = -p.lx * dir, sz = -p.lz * dir;    // toward the turn (dir 1 right: -left)
    // an arrow: a shaft along the band bending into the turn, and its head
    const float bx = p.x - fx * size, bz = p.z - fz * size;          // tail
    const float mx = p.x, mz = p.z;                                  // knee
    const float tx = p.x + sx * size * 0.9f, tz = p.z + sz * size * 0.9f;   // tip
    stroke(bx, bz, mx, mz);
    stroke(mx, mz, tx, tz);
    const float hx = (tx - mx), hz = (tz - mz);
    const float hl = std::hypot(hx, hz);
    if (hl < 1e-4f) return;
    const float ux = hx / hl, uz = hz / hl, vx = -uz, vz = ux;
    stroke(tx, tz, tx - ux * size * 0.45f + vx * size * 0.35f, tz - uz * size * 0.45f + vz * size * 0.35f);
    stroke(tx, tz, tx - ux * size * 0.45f - vx * size * 0.35f, tz - uz * size * 0.45f - vz * size * 0.35f);
}

void DrawPlain(IDirect3DDevice9* d) {
    const Shapes& S = g_shapes;
    if (!EnsureTexture(d)) return;
    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(d->CreateStateBlock(D3DSBT_ALL, &sb)) || !sb) return;
    sb->Capture();
    D3DMATRIX identity = {};
    identity._11 = identity._22 = identity._33 = identity._44 = 1.0f;
    d->SetTransform(D3DTS_WORLD, &identity);
    d->SetVertexShader(nullptr);
    d->SetPixelShader(nullptr);
    d->SetFVF(kFxFvf);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_FOGENABLE, FALSE);
    d->SetRenderState(D3DRS_SPECULARENABLE, FALSE);
    d->SetRenderState(D3DRS_ZENABLE, TRUE);
    d->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    d->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    d->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    d->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    d->SetRenderState(D3DRS_COLORWRITEENABLE, 0x0F);
    d->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
    const float slope = -1.0f, bias = -0.00002f;
    d->SetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, *reinterpret_cast<const DWORD*>(&slope));
    d->SetRenderState(D3DRS_DEPTHBIAS, *reinterpret_cast<const DWORD*>(&bias));
    d->SetTexture(0, g_tex);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
    d->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
    d->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    d->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    d->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    d->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    d->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    d->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);

    const float K = (std::min)(1.0f, g_cfg.ribbonPct);
    const Rgb c = S.colour;
    const float len = S.ribbon.empty() ? 1.0f : S.ribbon.back().s;
    // the past path: a thin violet line, fading to nothing ~3 s back
    if (S.trail.size() >= 2) {
        const float l = S.trail.back().s;
        Band(S.trail, [&](const PathPt&) { return 0.010f; }, [&](const PathPt& p) { return Col(kViolet, 0.9f * K * (1.0f - p.s / (l + 0.01f))); }, kRowSolid);
    }
    // the other modes: very thin, faint mint lines
    for (int m = 0; m < 6; ++m) {
        const std::vector<PathPt>& P = S.modes[m];
        if (P.size() < 2) continue;
        const float l = P.back().s, w = S.modeW[m];
        Band(P, [&](const PathPt&) { return 0.016f; }, [&](const PathPt& p) { return Col(Pale(kMint, 0.15f), 0.55f * w * K * RibbonFade(p, l)); }, kRowSolid);
    }
    // the band: flat, solid (85 %), crisp-edged, car-wide
    if (S.ribbon.size() >= 2) {
        const float a0 = (S.stub ? 0.55f : 0.85f) * K;
        Band(S.ribbon, [&](const PathPt& p) { return BandHalf(S, p.s, len); },
             [&](const PathPt& p) { return Col(c, a0 * RibbonFade(p, len)); }, kRowCore);
    }
    // the turn chevron on the band
    if (S.turn) {
        const PathPt& t = S.turnAt;
        const float sz = S.ribbonHalf * 0.75f;
        const D3DCOLOR wc = Col({0.04f, 0.06f, 0.09f}, 0.55f * K);
        TurnChevron(t, S.turnDir, sz, [&](float x0, float z0, float x1, float z1) { Stroke(x0, t.y + 0.004f, z0, x1, t.y + 0.004f, z1, 0.06f, wc, kRowSolid); });
    }
    // the hazard: a soft red ring on the ground round it, pulsing
    if (g_haz.valid && g_haz.weight > 0.02f) {
        const float a = g_haz.weight * (0.75f + 0.25f * std::sin(static_cast<float>(g_gameT) * 8.0f));
        float gy = g_haz.cy;
        if (!GroundY(g_haz.cx, g_haz.cz, g_haz.cy + 0.75f, &gy)) gy = g_haz.cy;
        gy += 0.03f;
        const float r = (std::max)(g_haz.hx, g_haz.hz) + 0.22f;
        for (int k = 0; k < 40; ++k) {
            const float a0 = k * 2.0f * kPi / 40, a1 = (k + 1) * 2.0f * kPi / 40;
            Stroke(g_haz.cx + std::cos(a0) * r, gy, g_haz.cz + std::sin(a0) * r, g_haz.cx + std::cos(a1) * r, gy, g_haz.cz + std::sin(a1) * r,
                   0.22f, Col(kRed, 0.55f * a), kRowGlow);
            Stroke(g_haz.cx + std::cos(a0) * r, gy, g_haz.cz + std::sin(a0) * r, g_haz.cx + std::cos(a1) * r, gy, g_haz.cz + std::sin(a1) * r,
                   0.045f, Col(Pale(kRed, 0.2f), 0.9f * a), kRowSolid);
        }
    }
    // the destination: a mint ring on the ground and a thin column
    if (S.beacon) {
        const float dist = std::hypot(S.bx - g_pose.x, S.bz - g_pose.z);
        const float a = Clamp01((dist - 1.0f) / 3.0f) * K;
        float ex = S.bx - g_pose.x, ez = S.bz - g_pose.z;
        const float el = std::hypot(ex, ez);
        if (el > 1e-3f) { ex /= el; ez /= el; } else { ex = 1; ez = 0; }
        const float w = 0.10f;
        const float q[4][3] = {{S.bx - ez * w, S.by, S.bz + ex * w}, {S.bx + ez * w, S.by, S.bz - ex * w},
                               {S.bx + ez * w, S.by + 5.0f, S.bz - ex * w}, {S.bx - ez * w, S.by + 5.0f, S.bz + ex * w}};
        PushQuad(q, Col(kMint, 0.7f * a), Col(kMint, 0.0f), kRowLine);
        for (int k = 0; k < 32; ++k) {
            const float a0 = k * 2.0f * kPi / 32, a1 = (k + 1) * 2.0f * kPi / 32, r = 0.5f;
            Stroke(S.bx + std::cos(a0) * r, S.by + 0.03f, S.bz + std::sin(a0) * r, S.bx + std::cos(a1) * r, S.by + 0.03f, S.bz + std::sin(a1) * r,
                   0.07f, Col(kMint, 0.85f * a), kRowSolid);
        }
    }
    Flush(d);
    d->SetTexture(0, nullptr);
    sb->Apply();
    sb->Release();
}

// ---- RTX Remix --------------------------------------------------------------------------------

constexpr int kBuckets = 20, kLevels = 7;
enum Palette { kPalRisk = 0, kPalPale = kBuckets, kPalRoute = 2 * kBuckets, kPalDest, kPalHaz, kPalCount };
struct RemixPiece { remixapi_MaterialHandle mat = nullptr; remixapi_MeshHandle mesh = nullptr; bool failed = false; };
std::map<int, RemixPiece> g_rx;
int g_rxPct = -1;
int g_rxInstances = 0, g_rxFailed = 0;

Rgb PaletteColour(int pal) {
    if (pal < kPalPale) return RiskColour((pal + 0.5f) / kBuckets);
    if (pal < kPalRoute) return Pale(RiskColour((pal - kPalPale + 0.5f) / kBuckets), 0.6f);
    if (pal == kPalRoute) return kViolet;   // the past path
    if (pal == kPalDest) return kMint;
    return kRed;
}

// A small white texture for the materials' albedo: the remix_wet fog slabs that render under Ray Reconstruction
// have one (and the draw call's alpha state); untextured emissive API materials lit the road but were not seen.
void ClearRemixLayers();
std::wstring g_whitePath;
bool g_whiteTried = false;
const wchar_t* WhiteTexture() {
    if (g_whiteTried) return g_whitePath.empty() ? nullptr : g_whitePath.c_str();
    g_whiteTried = true;
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir = exe;
    dir = dir.substr(0, dir.find_last_of(L"\\/")) + L"\\gta2dx9_cache";
    CreateDirectoryW(dir.c_str(), nullptr);
    const std::wstring path = dir + L"\\adviz_white.dds";
    const int n = 4;
    uint32_t header[32] = {};
    header[0] = 0x20534444; header[1] = 124; header[2] = 0x100F; header[3] = n; header[4] = n; header[5] = n * 4;
    header[19] = 32; header[20] = 0x41; header[22] = 32;
    header[23] = 0x00FF0000; header[24] = 0x0000FF00; header[25] = 0x000000FF; header[26] = 0xFF000000; header[27] = 0x1000;
    std::vector<uint8_t> px(static_cast<size_t>(n) * n * 4, 0xFF);
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) { Log("ad viz: the white texture could not be written"); return nullptr; }
    const bool ok = fwrite(header, 4, 32, f) == 32 && fwrite(px.data(), 1, px.size(), f) == px.size();
    fclose(f);
    if (ok) g_whitePath = path;
    return ok ? g_whitePath.c_str() : nullptr;
}

// A small texture of one colour (sRGB bytes): the material's albedo. With an albedo texture Remix takes the colour
// from the texture, not from albedoConstant: the white one made every strip a white paint lit by the street lamps
// (adviz_rr5, rr7: near-white whatever the risk). Each palette colour has its own (adviz_<rrggbb>.dds).
std::map<uint32_t, std::wstring> g_colourTex;
const wchar_t* ColourTexture(Rgb c) {
    auto b = [](float v) { return static_cast<uint32_t>(Clamp01(v) * 255.0f + 0.5f); };
    const uint32_t key = (b(c.r) << 16) | (b(c.g) << 8) | b(c.b);
    auto it = g_colourTex.find(key);
    if (it != g_colourTex.end()) return it->second.empty() ? nullptr : it->second.c_str();
    std::wstring& path = g_colourTex[key];
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir = exe;
    dir = dir.substr(0, dir.find_last_of(L"\\/")) + L"\\gta2dx9_cache";
    CreateDirectoryW(dir.c_str(), nullptr);
    wchar_t name[48];
    swprintf(name, 48, L"\\adviz_%06x.dds", key);
    const std::wstring p = dir + name;
    const int n = 4;
    uint32_t header[32] = {};
    header[0] = 0x20534444; header[1] = 124; header[2] = 0x100F; header[3] = n; header[4] = n; header[5] = n * 4;
    header[19] = 32; header[20] = 0x41; header[22] = 32;
    header[23] = 0x00FF0000; header[24] = 0x0000FF00; header[25] = 0x000000FF; header[26] = 0xFF000000; header[27] = 0x1000;
    std::vector<uint32_t> px(static_cast<size_t>(n) * n, 0xFF000000u | key);
    FILE* f = _wfopen(p.c_str(), L"wb");
    if (!f) return nullptr;
    const bool ok = fwrite(header, 4, 32, f) == 32 && fwrite(px.data(), 4, px.size(), f) == px.size();
    fclose(f);
    if (ok) path = p;
    return ok ? path.c_str() : nullptr;
}

RemixPiece* Piece(int pal, int level) {
    static int texWas = -1;
    if (texWas != (g_cfg.remixTex ? 1 : 0)) { texWas = g_cfg.remixTex ? 1 : 0; g_rx.clear(); ClearRemixLayers(); }
    if (g_rxPct != g_cfg.remixPct) {
        // a changed emission makes new materials (the old ones stay with the runtime; this is a dev knob)
        g_rx.clear();
        g_rxPct = g_cfg.remixPct;
    }
    const int key = pal * kLevels + level;
    RemixPiece& p = g_rx[key];
    if (p.mesh || p.failed) return p.mesh ? &p : nullptr;
    p.failed = true;
    const Rgb c = PaletteColour(pal);
    static const float kI[kLevels] = {4.0f, 2.0f, 1.0f, 0.5f, 0.25f, 0.12f, 0.06f};   // rn8: 3x this read white at night
    remixapi_MaterialInfoOpaqueEXT op = {};
    op.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    // a matte paint of the colour (the band reads as a saturated stripe on the road, lit by the scene) with a low
    // emission on top: brighter emission washed the strips to white (adviz_rr1, rr3)
    const float alb = pal < kPalPale ? 0.85f : (pal < kPalRoute ? 0.15f : 0.75f);   // strongly saturated paint   // the faint lines stay dark paint
    op.albedoConstant = {c.r * alb, c.g * alb, c.b * alb};
    op.opacityConstant = 1.0f;
    op.roughnessConstant = 0.9f;
    op.metallicConstant = 0.0f;
    op.useDrawCallAlphaState = g_cfg.remixTex ? 1 : 0;
    remixapi_MaterialInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    info.pNext = &op;
    info.hash = 0x4144564A00000000ull ^ (static_cast<uint64_t>(g_rxPct) << 20) ^ static_cast<uint64_t>(key) ^ (g_cfg.remixTex ? 0x80000000ull : 0);
    if (g_cfg.remixTex) {
        const wchar_t* t = ColourTexture(Rgb{c.r * alb / 0.85f > 1.0f ? 1.0f : c.r * alb / 0.85f, c.g * alb / 0.85f > 1.0f ? 1.0f : c.g * alb / 0.85f,
                                             c.b * alb / 0.85f > 1.0f ? 1.0f : c.b * alb / 0.85f});
        info.albedoTexture = t ? t : WhiteTexture();
    }
    info.emissiveColorConstant = {c.r, c.g, c.b};
    info.emissiveIntensity = kI[level] * g_rxPct / 100.0f;
    info.filterMode = 1; info.wrapModeU = 2; info.wrapModeV = 2;
    const remixapi_ErrorCode rc = RemixApi()->CreateMaterial(&info, &p.mat);
    if (rc != REMIXAPI_ERROR_CODE_SUCCESS || !p.mat) {
        if (g_rxFailed++ < 4) Log("ad viz: Remix material %d/%d refused (%d)", pal, level, static_cast<int>(rc));
        p.mat = nullptr;
        return nullptr;
    }
    remixapi_HardcodedVertex v[4] = {};
    const float px[4] = {-0.5f, 0.5f, 0.5f, -0.5f}, pz[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    for (int k = 0; k < 4; ++k) {
        v[k].position[0] = px[k]; v[k].position[1] = 0.0f; v[k].position[2] = pz[k];
        v[k].normal[1] = 1.0f;
        v[k].texcoord[0] = px[k] + 0.5f; v[k].texcoord[1] = pz[k];
        v[k].color = 0xFFFFFFFFu;
    }
    const uint32_t idx[6] = {0, 2, 1, 0, 3, 2};
    remixapi_MeshInfoSurfaceTriangles surface = {};
    surface.vertices_values = v; surface.vertices_count = 4;
    surface.indices_values = idx; surface.indices_count = 6;
    surface.skinning_hasvalue = 0; surface.material = p.mat;
    remixapi_MeshInfo mesh = {};
    mesh.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
    mesh.hash = 0x4144564D00000000ull ^ (static_cast<uint64_t>(g_rxPct) << 20) ^ static_cast<uint64_t>(key);
    mesh.surfaces_values = &surface; mesh.surfaces_count = 1;
    if (RemixApi()->CreateMesh(&mesh, &p.mesh) != REMIXAPI_ERROR_CODE_SUCCESS || !p.mesh) {
        if (g_rxFailed++ < 4) Log("ad viz: Remix mesh %d/%d refused", pal, level);
        p.mesh = nullptr;
        return nullptr;
    }
    p.failed = false;
    static int made = 0;
    if (made++ < 3 || (made % 20) == 0) Log("ad viz: Remix emissive piece %d (palette %d level %d, %.2f) made (%d so far)", key, pal, level, info.emissiveIntensity, made);
    return &p;
}

// A flat quad from a to b (`w` wide across, lying on the road) or, with up=true, standing (across horizontal).
// Batch mode (viz_remix_mesh=1, the default): the quads go into one mesh per layer, one surface per colour and
// brightness step, rebuilt only when its shape changes (a new BADAS output, a risk step, the route moving on) and
// drawn once a frame where it lies. Per-segment instances that change every frame (rn3-rn6) came out of Ray
// Reconstruction as a smear of light on the road and no visible strip: its history cannot follow a hundred anonymous
// instances that move each frame, as with the rain drops (docs/weather.md); a mesh that holds still between updates
// keeps its history.
bool g_rxBatching = false;
std::map<int, std::vector<remixapi_HardcodedVertex>> g_rxBatch;
uint64_t g_rxMeshSerial = 0;
struct DeadMesh { remixapi_MeshHandle h; int frame; };
std::vector<DeadMesh> g_rxDead;
int g_rxFrame = 0;

void BeginBatch() { g_rxBatching = true; g_rxBatch.clear(); }

remixapi_MeshHandle EndBatch(int slot) {
    g_rxBatching = false;
    std::vector<remixapi_MeshInfoSurfaceTriangles> surfaces;
    std::vector<std::vector<uint32_t>> indices;
    surfaces.reserve(g_rxBatch.size());
    indices.reserve(g_rxBatch.size());
    for (auto& kv : g_rxBatch) {
        RemixPiece* p = Piece(kv.first / kLevels, kv.first % kLevels);
        if (!p || !p->mat || kv.second.empty()) continue;
        indices.emplace_back();
        std::vector<uint32_t>& idx = indices.back();
        for (uint32_t q = 0; q < kv.second.size() / 4; ++q) {
            const uint32_t b = q * 4, t[6] = {b, b + 2, b + 1, b, b + 3, b + 2};
            idx.insert(idx.end(), t, t + 6);
        }
        remixapi_MeshInfoSurfaceTriangles sf = {};
        sf.vertices_values = kv.second.data(); sf.vertices_count = kv.second.size();
        sf.indices_values = idx.data(); sf.indices_count = idx.size();
        sf.skinning_hasvalue = 0; sf.material = p->mat;
        surfaces.push_back(sf);
    }
    if (surfaces.empty()) { g_rxBatch.clear(); return nullptr; }
    remixapi_MeshInfo mesh = {};
    mesh.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
    mesh.hash = 0x4144564200000000ull ^ (static_cast<uint64_t>(slot) << 28) ^ (++g_rxMeshSerial);
    mesh.surfaces_values = surfaces.data(); mesh.surfaces_count = surfaces.size();
    remixapi_MeshHandle h = nullptr;
    // (the surfaces point into g_rxBatch's arrays: cleared only after the runtime has copied them; adviz_rr1 read
    // freed memory here and the bridge faulted)
    const remixapi_ErrorCode rc = RemixApi()->CreateMesh(&mesh, &h);
    g_rxBatch.clear();
    if (rc != REMIXAPI_ERROR_CODE_SUCCESS) {
        if (g_rxFailed++ < 6) Log("ad viz: Remix layer mesh %d refused", slot);
        return nullptr;
    }
    return h;
}

void RetireMesh(remixapi_MeshHandle h) { if (h) g_rxDead.push_back({h, g_rxFrame}); }

void ReapMeshes() {
    for (size_t i = 0; i < g_rxDead.size();) {
        if (g_rxFrame - g_rxDead[i].frame > 4) {
            if (RemixApi()->DestroyMesh) RemixApi()->DestroyMesh(g_rxDead[i].h);
            g_rxDead[i] = g_rxDead.back(); g_rxDead.pop_back();
        } else ++i;
    }
}

void FillDrawState(remixapi_InstanceInfo* inst, remixapi_InstanceInfoBlendEXT* b);

void DrawLayer(remixapi_MeshHandle h) {
    if (!h) return;
    remixapi_InstanceInfo inst = {};
    inst.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
    inst.mesh = h;
    inst.doubleSided = 1;
    remixapi_InstanceInfoBlendEXT b = {};
    FillDrawState(&inst, &b);
    for (int r = 0; r < 3; ++r) for (int c = 0; c < 4; ++c) inst.transform.matrix[r][c] = r == c ? 1.0f : 0.0f;
    RemixApi()->DrawInstance(&inst);
    ++g_rxInstances;
}

void RxQuad(int pal, int level, float ax, float ay, float az, float bx, float by, float bz, float w, bool standing = false) {
    level = (std::max)(0, (std::min)(kLevels - 1, level));
    RemixPiece* p = Piece(pal, level);
    if (!p) return;
    if (!standing) { ay += g_cfg.remixLift; by += g_cfg.remixLift; }
    const float dx = bx - ax, dy = by - ay, dz = bz - az;
    float cx, cy = 0.0f, cz;   // across
    if (!standing) {
        const float l = std::hypot(dx, dz);
        if (l < 1e-5f) return;
        cx = -dz / l * w; cz = dx / l * w;
    } else {
        const gta2::Vec3 e = {g_pose.x, g_pose.y, g_pose.z};
        float vx = ax - e.x, vz = az - e.z;
        const float l = std::hypot(vx, vz);
        if (l < 1e-5f) { vx = 1; vz = 0; } else { vx /= l; vz /= l; }
        cx = -vz * w; cz = vx * w;
    }
    // normal: across x along
    float nx = cy * dz - cz * dy, ny = cz * dx - cx * dz, nz = cx * dy - cy * dx;
    const float nl = std::sqrt(nx * nx + ny * ny + nz * nz);
    if (nl < 1e-8f) return;
    const float ns = 0.02f / nl;   // the unit quad has no thickness; keep the matrix invertible
    nx *= ns; ny *= ns; nz *= ns;
    if (ny < 0.0f) { nx = -nx; ny = -ny; nz = -nz; }
    if (g_rxBatching) {
        std::vector<remixapi_HardcodedVertex>& v = g_rxBatch[pal * kLevels + level];
        const float nn = std::sqrt(nx * nx + ny * ny + nz * nz);
        const float px[4] = {-0.5f, 0.5f, 0.5f, -0.5f}, pz[4] = {0.0f, 0.0f, 1.0f, 1.0f};
        for (int k = 0; k < 4; ++k) {
            remixapi_HardcodedVertex q = {};
            q.position[0] = ax + cx * px[k] + dx * pz[k];
            q.position[1] = ay + cy * px[k] + dy * pz[k];
            q.position[2] = az + cz * px[k] + dz * pz[k];
            q.normal[0] = nx / nn; q.normal[1] = ny / nn; q.normal[2] = nz / nn;
            q.texcoord[0] = px[k] + 0.5f; q.texcoord[1] = pz[k];
            q.color = 0xFFFFFFFFu;
            v.push_back(q);
        }
        return;
    }
    remixapi_InstanceInfo inst = {};
    inst.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
    inst.mesh = p->mesh;
    inst.doubleSided = 1;
    // Without a draw state the instance lights the road but is not seen itself (rn3-rn5: only the glow on the
    // asphalt): the remix_wet probe board's opaque state (remix_wet.cpp Draw: colour = texture modulate, blend
    // ONE/ZERO, alpha test on, ref 1).
    remixapi_InstanceInfoBlendEXT b = {};
    FillDrawState(&inst, &b);
    remixapi_Transform& T = inst.transform;
    const float col0[3] = {cx, cy, cz}, col1[3] = {nx, ny, nz}, col2[3] = {dx, dy, dz}, o[3] = {ax, ay, az};
    for (int r = 0; r < 3; ++r) { T.matrix[r][0] = col0[r]; T.matrix[r][1] = col1[r]; T.matrix[r][2] = col2[r]; T.matrix[r][3] = o[r]; }
    RemixApi()->DrawInstance(&inst);
    ++g_rxInstances;
}

void FillDrawState(remixapi_InstanceInfo* inst, remixapi_InstanceInfoBlendEXT* b) {
    if (g_cfg.remixState > 0) {
        b->sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT;
        b->alphaTestEnabled = 1;
        b->alphaTestReferenceValue = 1;
        b->alphaTestCompareOp = 6;
        b->alphaBlendEnabled = 0;
        b->srcColorBlendFactor = 1;
        b->dstColorBlendFactor = 0;
        b->colorBlendOp = 0;
        b->srcAlphaBlendFactor = 1;
        b->dstAlphaBlendFactor = 0;
        b->alphaBlendOp = 0;
        b->writeMask = 0xFFFFFFFFu;
        b->textureColorArg1Source = 1;
        b->textureColorArg2Source = 0;
        b->textureColorOperation = 3;
        b->textureAlphaArg1Source = g_cfg.remixState == 2 ? 3 : 1;
        b->textureAlphaArg2Source = 0;
        b->textureAlphaOperation = 1;
        b->tFactor = 0xFFFFFFFFu;
        b->isTextureFactorBlend = 0;
        b->isVertexColorBakedLighting = 0;
        inst->pNext = b;
    }
}

int RiskBucket(float r) { return (std::max)(0, (std::min)(kBuckets - 1, static_cast<int>(Clamp01(r) * kBuckets))); }

// fade 1..0 -> a level (0 brightest); `base` shifts the whole ladder (day: brighter)
int FadeLevel(float fade, int base) {
    if (fade <= 0.04f) return -1;
    const int l = base + static_cast<int>((1.0f - fade) * 4.0f + 0.5f);
    return (std::min)(kLevels - 1, l);
}

void EmitRibbonLayer(const Shapes& S, int base, int bucket) {
    const float len = S.ribbon.empty() ? 1.0f : S.ribbon.back().s;
    // the band: a solid emissive strip, car-wide
    if (S.ribbon.size() >= 2) {
        const int stub = S.stub ? 1 : 0;
        for (size_t i = 0; i + 1 < S.ribbon.size(); ++i) {
            const PathPt& a = S.ribbon[i];
            const PathPt& b = S.ribbon[i + 1];
            const int lv = FadeLevel(RibbonFade(a, len), base + 4 + stub);   // rr5: at +3 it still read near-white
            if (lv < 0) continue;
            const float w = BandHalf(S, a.s, len) + BandHalf(S, b.s, len);
            RxQuad(kPalRisk + bucket, lv, a.x, a.y, a.z, b.x, b.y, b.z, w);
        }
        if (S.turn) {
            const PathPt& t = S.turnAt;
            TurnChevron(t, S.turnDir, S.ribbonHalf * 0.75f, [&](float x0, float z0, float x1, float z1) {
                RxQuad(kPalPale + bucket, base, x0, t.y + 0.01f, z0, x1, t.y + 0.01f, z1, 0.06f);
            });
        }
    }
    // the other modes: very thin pale lines
    for (int m = 0; m < 6; ++m) {
        const std::vector<PathPt>& P = S.modes[m];
        if (P.size() < 2) continue;
        const float l = P.back().s;
        if (S.modeW[m] < 0.35f) continue;
        const int dim = S.modeW[m] > 0.6f ? 3 : 4;
        for (size_t i = 0; i + 1 < P.size(); ++i) {
            const int lv = FadeLevel(RibbonFade(P[i], l), base + dim);
            if (lv < 0) continue;
            RxQuad(kPalPale + bucket, lv, P[i].x, P[i].y, P[i].z, P[i + 1].x, P[i + 1].y, P[i + 1].z, 0.014f);
        }
    }
    // the past path: a thin violet line
    for (size_t i = 0; i + 1 < S.trail.size(); ++i) {
        const float f = 1.0f - S.trail[i].s / (S.trail.back().s + 0.01f);
        const int lv = FadeLevel(f, base + 1);
        if (lv < 0) continue;
        RxQuad(kPalRoute, lv, S.trail[i].x, S.trail[i].y, S.trail[i].z, S.trail[i + 1].x, S.trail[i + 1].y, S.trail[i + 1].z, 0.025f);
    }
}

void EmitRouteLayer(const Shapes& S, int base) {
    // the destination: a standing column and a ring
    if (S.beacon) {
        const float dist = std::hypot(S.bx - g_pose.x, S.bz - g_pose.z);
        if (dist > 1.5f) {
            RxQuad(kPalDest, base + 1, S.bx, S.by, S.bz, S.bx, S.by + 5.0f, S.bz, 0.08f, true);
            for (int k = 0; k < 24; ++k) {
                const float a0 = k * 2.0f * kPi / 24, a1 = (k + 1) * 2.0f * kPi / 24, r = 0.5f;
                RxQuad(kPalDest, base + 1, S.bx + std::cos(a0) * r, S.by + 0.03f, S.bz + std::sin(a0) * r, S.bx + std::cos(a1) * r, S.by + 0.03f,
                       S.bz + std::sin(a1) * r, 0.06f);
            }
        }
    }
}

void EmitHazard(int base) {
    // the hazard: a red ring round it
    if (g_haz.valid && g_haz.weight > 0.1f) {
        const bool blink = std::sin(static_cast<float>(g_gameT) * 8.0f) > -0.3f;
        float gy = g_haz.cy;
        if (!GroundY(g_haz.cx, g_haz.cz, g_haz.cy + 0.75f, &gy)) gy = g_haz.cy;
        gy += 0.03f;
        const float r = (std::max)(g_haz.hx, g_haz.hz) + 0.22f;
        for (int k = 0; k < 24; ++k) {
            const float a0 = k * 2.0f * kPi / 24, a1 = (k + 1) * 2.0f * kPi / 24;
            RxQuad(kPalHaz, base + (blink ? 0 : 2), g_haz.cx + std::cos(a0) * r, gy, g_haz.cz + std::sin(a0) * r, g_haz.cx + std::cos(a1) * r, gy,
                   g_haz.cz + std::sin(a1) * r, 0.07f);
        }
    }
}

remixapi_MeshHandle g_rxLayer[2] = {nullptr, nullptr};
void ClearRemixLayers() { for (auto& h : g_rxLayer) { RetireMesh(h); h = nullptr; } }

void DrawRemix() {
    const Shapes& S = g_shapes;
    if (!RemixApiHasInstances()) return;
    g_rxInstances = 0;
    ++g_rxFrame;
    ReapMeshes();
    float el = 0.0f, az = 0.0f;
    TimeOfDayAngles(&el, &az);
    const bool day = el > 2.0f;
    const int base = day ? 0 : 2;   // rtx.emissiveIntensity is cut to a fifth by day (remix_day_emissive_percent)
    const int bucket = RiskBucket(g_riskShown);
    if (!g_cfg.remixMesh) {
        ClearRemixLayers();
        EmitRibbonLayer(S, base, bucket);
        EmitRouteLayer(S, base);
    } else {
        // the band layer: rebuilt on a new output, a risk step, a stub change, day/night, the car 0.4 block on, or 1 s
        static uint32_t seq = 0; static int bk = -1, bs = -1, stub = -1, built = -1000, turn = -2;
        static float px = 1e9f, pz = 1e9f;
        const bool moved = std::hypot(g_pose.x - px, g_pose.z - pz) > 0.4f;
        if (!g_rxLayer[0] || seq != g_cur.seq || bk != bucket || bs != base || stub != (S.stub ? 1 : 0) || moved || turn != (S.turn ? S.turnDir : 0) ||
            g_rxFrame - built > 30) {
            seq = g_cur.seq; bk = bucket; bs = base; stub = S.stub ? 1 : 0; built = g_rxFrame; px = g_pose.x; pz = g_pose.z;
            turn = S.turn ? S.turnDir : 0;
            BeginBatch();
            EmitRibbonLayer(S, base, bucket);
            RetireMesh(g_rxLayer[0]);
            g_rxLayer[0] = EndBatch(0);
        }
        // the destination layer: on a change of destination or day/night
        static float bx0 = 1e9f, bz0 = 1e9f; static int rbs = -1, hadB = -1;
        if ((S.beacon ? 1 : 0) != hadB || rbs != base || std::hypot(S.bx - bx0, S.bz - bz0) > 0.5f ||
            (S.beacon && std::hypot(S.bx - g_pose.x, S.bz - g_pose.z) < 1.6f)) {
            hadB = S.beacon ? 1 : 0; rbs = base; bx0 = S.bx; bz0 = S.bz;
            BeginBatch();
            EmitRouteLayer(S, base);
            RetireMesh(g_rxLayer[1]);
            g_rxLayer[1] = EndBatch(1);
        }
        DrawLayer(g_rxLayer[0]);
        DrawLayer(g_rxLayer[1]);
    }
    EmitHazard(base);
    if (g_cfg.remixTest) {
        const float tx = g_pose.x + g_pose.nx * 4.0f, tz = g_pose.z + g_pose.nz * 4.0f;
        RxQuad(kPalDest, 1, tx, g_pose.y + 0.1f, tz, tx, g_pose.y + 1.6f, tz, 1.6f, true);
    }
    static double lastLog = 0.0;
    const double now = NowSec();
    if (now - lastLog > 5.0) {
        lastLog = now;
        Log("ad viz: Remix instances this frame %d (ribbon %zu pts, %s, risk %.2f bucket %d, %zu materials)", g_rxInstances, S.ribbon.size(),
            day ? "day" : "night", g_riskShown, bucket, g_rx.size());
    }
}

// ---- the frame ----------------------------------------------------------------------------------

bool g_lastRemix = false;
void PollCameraKey();

void Tick(int frame) {
    if (frame == g_lastFrame) return;
    const float dt = g_lastFrame >= 0 && frame > g_lastFrame ? (std::min)(6, frame - g_lastFrame) * kStep : kStep;
    g_lastFrame = frame;
    ReadConfig();
    PollCameraKey();
    UpdatePose(frame);
    ReadInputs();
    g_active = g_cfg.viz && g_ad.state != AdState::Off && g_pose.valid;
    if (g_ad.state == AdState::Arrived && g_arrivedAt > 0.0 && NowSec() - g_arrivedAt > 8.0) g_active = false;
    if (g_blend < 1.0f) g_blend = (std::min)(1.0f, g_blend + dt / 0.25f);
    const float riskWant = g_badasOnline ? g_cur.riskS : 0.0f;
    g_riskShown += (riskWant - g_riskShown) * (1.0f - std::exp(-dt / 0.35f));
    if (g_cfg.forceRisk >= 0) g_riskShown = Clamp01(g_cfg.forceRisk / 100.0f);
    g_alertShown += ((g_badasOnline && g_cur.alert ? 1.0f : 0.0f) - g_alertShown) * (1.0f - std::exp(-dt / 0.2f));
    g_brakeShown += ((g_ad.state == AdState::Braking ? 1.0f : 0.0f) - g_brakeShown) * (1.0f - std::exp(-dt / 0.15f));
    if (!g_active) { g_tripStart = -1.0f; g_shapes = Shapes(); g_haz.valid = false; g_haz.weight = 0.0f; ClearRemixLayers(); return; }
    BuildShapes(dt);
    FindHazard(g_shapes.ribbon, NowSec(), dt);
    // the risk history (10 s) and the best mode's intent
    if (g_riskHistT < 0.0 || g_gameT - g_riskHistT >= 0.1 || g_gameT < g_riskHistT) {
        g_riskHistT = g_gameT;
        g_riskHist[g_riskHistAt] = g_badasOnline ? g_riskShown : 0.0f;
        g_riskHistAt = (g_riskHistAt + 1) % 100;
    }
    if (g_cur.valid && g_cur.nSteps >= 21) {
        const float (*t)[2] = g_cur.traj[g_cur.best];
        const int k = (std::min)(g_cur.nSteps - 1, 29);
        const float ang = std::atan2(t[k][1], (std::max)(0.5f, t[k][0]));
        g_intentTurn = ang > 0.2f ? -1 : (ang < -0.2f ? 1 : 0);
        const float d1 = std::hypot(t[9][0], t[9][1]), d2 = std::hypot(t[19][0], t[19][1]) - d1;   // metres in each second
        const float v1 = d1 / (10 * g_cur.dt), v2 = d2 / (10 * g_cur.dt);
        g_intentAccel = (v2 - v1) / (10 * g_cur.dt);
        g_intentSpeed = g_intentAccel > 0.35f ? 1 : (g_intentAccel < -0.35f ? -1 : 0);
    }
    if (g_ad.remainingBlocks > 0.0f && (g_tripStart < 0.0f || g_ad.remainingBlocks > g_tripStart + 3.0f)) g_tripStart = g_ad.remainingBlocks;
    static double lastLog = 0.0;
    const double now = NowSec();
    if (now - lastLog > 2.0) {
        lastLog = now;
        Log("ad viz: state %s, BADAS %s (seq %u, risk %.2f shown %.2f, alert %d, best %d), speed %.2f b/s, ribbon %zu pts (%.1f blocks), "
            "prediction %.1f, turn %d, trail %zu, hazard %s %.2f, dest %s %.1f blocks",
            AdStateName(g_ad.state), g_badasOnline ? "online" : "offline", g_cur.seq, g_cur.riskS, g_riskShown, g_cur.alert ? 1 : 0, g_cur.best,
            g_speedBps, g_shapes.ribbon.size(), g_shapes.ribbon.empty() ? 0.0f : g_shapes.ribbon.back().s, g_shapes.trajLen, g_shapes.turn ? g_shapes.turnDir : 0, g_shapes.trail.size(),
            g_haz.valid ? (g_haz.ped ? "person" : "car") : "none", g_haz.weight, g_ad.haveDest ? "set" : "none", g_ad.remainingBlocks);
    }
}

// ---- the HUD (Dear ImGui, a context of our own) -------------------------------------------------

ImGuiContext* g_ctx = nullptr;
IDirect3DDevice9* g_device = nullptr;
IDirect3DTexture9* g_fontTex = nullptr;
int g_fontHeight = 0;
float g_u = 1.0f;
struct Fonts { ImFont *num = nullptr, *big = nullptr, *mid = nullptr, *label = nullptr, *small = nullptr, *caps = nullptr, *mono = nullptr;
               float numPx = 0, bigPx = 0, midPx = 0, labelPx = 0, smallPx = 0, capsPx = 0, monoPx = 0; };
Fonts g_f;
struct UiVertex { float x, y, z; D3DCOLOR col; float u, v; };
constexpr DWORD kUiFvf = D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1;

void MakeFontTexture() {
    ImGuiIO& io = ImGui::GetIO();
    unsigned char* pixels = nullptr;
    int w = 0, h = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
    if (g_fontTex) { g_fontTex->Release(); g_fontTex = nullptr; }
    if (!g_device || !pixels) return;
    if (FAILED(g_device->CreateTexture(w, h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &g_fontTex, nullptr)) || !g_fontTex) { g_fontTex = nullptr; return; }
    D3DLOCKED_RECT lr;
    if (SUCCEEDED(g_fontTex->LockRect(0, &lr, nullptr, 0))) {
        for (int y = 0; y < h; ++y) {
            const unsigned char* src = pixels + static_cast<size_t>(y) * w * 4;
            uint32_t* dst = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(lr.pBits) + static_cast<size_t>(y) * lr.Pitch);
            for (int x = 0; x < w; ++x)
                dst[x] = (static_cast<uint32_t>(src[x * 4 + 3]) << 24) | (static_cast<uint32_t>(src[x * 4]) << 16) |
                         (static_cast<uint32_t>(src[x * 4 + 1]) << 8) | src[x * 4 + 2];
        }
        g_fontTex->UnlockRect(0);
    }
    io.Fonts->SetTexID(reinterpret_cast<ImTextureID>(g_fontTex));
}

void BuildFonts(int height) {
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
    g_u = 1.4f * static_cast<float>(height) / 720.0f;   // owner review: everything ~1.4-1.5x
    ImFontConfig cfg;
    cfg.FontDataOwnedByAtlas = false;
    cfg.OversampleH = 2;
    cfg.OversampleV = 1;
    static const ImWchar kRanges[] = {0x0020, 0x00FF, 0x2013, 0x2026, 0};
    auto add = [&](const unsigned char* data, size_t size, float px) {
        return io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(data), static_cast<int>(size), px, &cfg, kRanges);
    };
    // A clean, light sans for the numerals and text (the HUD's Barlow, its lighter cuts), small letter-spaced
    // capitals for labels, and a monospace face for the build / credit line.
    g_f.numPx = std::round(52 * g_u); g_f.bigPx = std::round(30 * g_u); g_f.midPx = std::round(19 * g_u); g_f.labelPx = std::round(14 * g_u);
    g_f.smallPx = std::round(12 * g_u); g_f.capsPx = std::round(9.5f * g_u); g_f.monoPx = std::round(10 * g_u);
    g_f.num = add(kHudFontText, sizeof kHudFontText, g_f.numPx);
    g_f.big = add(kHudFontText, sizeof kHudFontText, g_f.bigPx);
    g_f.mid = add(kHudFontText, sizeof kHudFontText, g_f.midPx);
    g_f.label = add(kHudFontBold, sizeof kHudFontBold, g_f.labelPx);
    g_f.small = add(kHudFontText, sizeof kHudFontText, g_f.smallPx);
    g_f.caps = add(kHudFontBold, sizeof kHudFontBold, g_f.capsPx);
    ImFontConfig mono;
    mono.SizePixels = (std::max)(10.0f, g_f.monoPx);
    g_f.mono = io.Fonts->AddFontDefault(&mono);
    g_f.monoPx = mono.SizePixels;
    io.Fonts->Build();
    MakeFontTexture();
    g_fontHeight = height;
}

bool EnsureContext(IDirect3DDevice9* device, int height) {
    if (g_ctx && g_device != device) return false;
    if (!g_ctx) {
        ImGuiContext* previous = ImGui::GetCurrentContext();
        g_ctx = ImGui::CreateContext();
        ImGui::SetCurrentContext(g_ctx);
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.BackendRendererName = "gta2dx9_adviz";
        io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;
        g_device = device;
        BuildFonts(height);
        ImGui::SetCurrentContext(previous);
    }
    return true;
}

void SetupUiState(IDirect3DDevice9* d, const ImDrawData* dd) {
    D3DVIEWPORT9 vp = {0, 0, static_cast<DWORD>(dd->DisplaySize.x), static_cast<DWORD>(dd->DisplaySize.y), 0.0f, 1.0f};
    d->SetViewport(&vp);
    d->SetPixelShader(nullptr);
    d->SetVertexShader(nullptr);
    d->SetFVF(kUiFvf);
    d->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
    d->SetRenderState(D3DRS_SHADEMODE, D3DSHADE_GOURAUD);
    d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ZENABLE, FALSE);
    d->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    d->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    d->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, TRUE);
    d->SetRenderState(D3DRS_SRCBLENDALPHA, D3DBLEND_ONE);
    d->SetRenderState(D3DRS_DESTBLENDALPHA, D3DBLEND_INVSRCALPHA);
    d->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
    d->SetRenderState(D3DRS_FOGENABLE, FALSE);
    d->SetRenderState(D3DRS_RANGEFOGENABLE, FALSE);
    d->SetRenderState(D3DRS_SPECULARENABLE, FALSE);
    d->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    d->SetRenderState(D3DRS_CLIPPING, TRUE);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
    d->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
    d->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    d->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    d->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    d->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    d->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    d->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    const float L = dd->DisplayPos.x + 0.5f, R = dd->DisplayPos.x + dd->DisplaySize.x + 0.5f;
    const float T = dd->DisplayPos.y + 0.5f, B = dd->DisplayPos.y + dd->DisplaySize.y + 0.5f;
    D3DMATRIX id = {{{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}}};
    D3DMATRIX proj = {{{2.0f / (R - L), 0, 0, 0, 0, 2.0f / (T - B), 0, 0, 0, 0, 0.5f, 0, (L + R) / (L - R), (T + B) / (B - T), 0.5f, 1.0f}}};
    d->SetTransform(D3DTS_WORLD, &id);
    d->SetTransform(D3DTS_VIEW, &id);
    d->SetTransform(D3DTS_PROJECTION, &proj);
}

void RenderUi(IDirect3DDevice9* d, ImDrawData* dd) {
    if (!d || !dd || dd->DisplaySize.x <= 0 || dd->DisplaySize.y <= 0 || dd->TotalVtxCount == 0) return;
    IDirect3DStateBlock9* sb = nullptr;
    if (FAILED(d->CreateStateBlock(D3DSBT_ALL, &sb)) || !sb) return;
    sb->Capture();
    D3DMATRIX w, v, p;
    d->GetTransform(D3DTS_WORLD, &w); d->GetTransform(D3DTS_VIEW, &v); d->GetTransform(D3DTS_PROJECTION, &p);
    SetupUiState(d, dd);
    std::vector<UiVertex> verts;
    for (int n = 0; n < dd->CmdListsCount; ++n) {
        const ImDrawList* cl = dd->CmdLists[n];
        verts.resize(cl->VtxBuffer.Size);
        for (int i = 0; i < cl->VtxBuffer.Size; ++i) {
            const ImDrawVert& s = cl->VtxBuffer.Data[i];
            const uint32_t c = s.col;
            verts[i] = {s.pos.x, s.pos.y, 0.0f, (c & 0xFF00FF00u) | ((c & 0xFF0000u) >> 16) | ((c & 0xFFu) << 16), s.uv.x, s.uv.y};
        }
        for (int c = 0; c < cl->CmdBuffer.Size; ++c) {
            const ImDrawCmd& cmd = cl->CmdBuffer[c];
            if (cmd.ElemCount == 0) continue;
            const RECT r = {static_cast<LONG>(cmd.ClipRect.x - dd->DisplayPos.x), static_cast<LONG>(cmd.ClipRect.y - dd->DisplayPos.y),
                            static_cast<LONG>(cmd.ClipRect.z - dd->DisplayPos.x), static_cast<LONG>(cmd.ClipRect.w - dd->DisplayPos.y)};
            if (r.right <= r.left || r.bottom <= r.top) continue;
            d->SetScissorRect(&r);
            d->SetTexture(0, reinterpret_cast<IDirect3DTexture9*>(cmd.GetTexID()));
            const UINT nv = static_cast<UINT>(cl->VtxBuffer.Size) - cmd.VtxOffset;
            d->DrawIndexedPrimitiveUP(D3DPT_TRIANGLELIST, 0, nv, cmd.ElemCount / 3, cl->IdxBuffer.Data + cmd.IdxOffset,
                                      sizeof(ImDrawIdx) == 2 ? D3DFMT_INDEX16 : D3DFMT_INDEX32, verts.data() + cmd.VtxOffset, sizeof(UiVertex));
        }
    }
    d->SetTransform(D3DTS_WORLD, &w); d->SetTransform(D3DTS_VIEW, &v); d->SetTransform(D3DTS_PROJECTION, &p);
    sb->Apply();
    sb->Release();
}

// Colours as they should reach the screen (the HUD's display path squares what it is given, as citymap's).
int Lin(int c) { return static_cast<int>(std::lround(255.0 * std::pow(c / 255.0, 1.0 / 2.2))); }
ImU32 UiCol(int r, int g, int b, float a = 1.0f) {
    return IM_COL32(Lin(r), Lin(g), Lin(b), static_cast<int>(Clamp01(a) * 255.0f + 0.5f));
}
ImU32 UiRgb(Rgb c, float a = 1.0f) { return UiCol(static_cast<int>(c.r * 255), static_cast<int>(c.g * 255), static_cast<int>(c.b * 255), a); }

float TextW(ImFont* f, float px, const char* s) { return f->CalcTextSizeA(px, FLT_MAX, 0.0f, s).x; }
// align 0 left, 1 centre, 2 right; y is the text's vertical centre
void Txt(ImDrawList* dl, ImFont* f, float px, float x, float y, const char* s, ImU32 col, int align = 0, bool shadow = true) {
    const float w = TextW(f, px, s);
    if (align == 1) x -= w * 0.5f; else if (align == 2) x -= w;
    y -= px * 0.5f;
    if (shadow) {
        const float o = (std::max)(1.0f, std::round(1.2f * g_u));
        const float a = ((col >> IM_COL32_A_SHIFT) & 0xFF) / 255.0f;
        dl->AddText(f, px, ImVec2(x + o, y + o), UiCol(0, 0, 0, 0.6f * a), s);
    }
    dl->AddText(f, px, ImVec2(x, y), col, s);
}

// The objective pin's look (hud3d.cpp DrawMarkerPin): a head pointing down and a shaft, lit left, shaded right.
void Pin(ImDrawList* dl, ImVec2 tip, float s, Rgb c, float a) {
    const float hw = 0.9f * s, hh = 1.0f * s, sw = 0.36f * s, sh = 1.05f * s;
    auto P = [&](float x, float y, float o) { return ImVec2(tip.x + x + o, tip.y + y + o); };
    const float o = (std::max)(1.5f, 0.16f * s);
    const ImVec2 shH[3] = {P(-hw * 1.08f, -hh * 1.04f, o), P(hw * 1.08f, -hh * 1.04f, o), P(0, hh * 0.08f, o)};
    const ImVec2 shS[4] = {P(-sw * 1.15f, -hh - sh * 1.04f, o), P(sw * 1.15f, -hh - sh * 1.04f, o), P(sw * 1.15f, -hh, o), P(-sw * 1.15f, -hh, o)};
    dl->AddConvexPolyFilled(shH, 3, UiCol(0, 0, 0, 0.45f * a));
    dl->AddConvexPolyFilled(shS, 4, UiCol(0, 0, 0, 0.45f * a));
    const Rgb lit = Pale(c, 0.3f), dark = {c.r * 0.62f, c.g * 0.62f, c.b * 0.62f};
    const ImVec2 hL[3] = {P(-hw, -hh, 0), P(0, -hh, 0), P(0, 0, 0)}, hR[3] = {P(0, -hh, 0), P(hw, -hh, 0), P(0, 0, 0)};
    const ImVec2 sL[4] = {P(-sw, -hh - sh, 0), P(0, -hh - sh, 0), P(0, -hh + 0.5f, 0), P(-sw, -hh + 0.5f, 0)};
    const ImVec2 sR[4] = {P(0, -hh - sh, 0), P(sw, -hh - sh, 0), P(sw, -hh + 0.5f, 0), P(0, -hh + 0.5f, 0)};
    dl->AddConvexPolyFilled(hL, 3, UiRgb(lit, a));
    dl->AddConvexPolyFilled(hR, 3, UiRgb(dark, a));
    dl->AddConvexPolyFilled(sL, 4, UiRgb(c, a));
    dl->AddConvexPolyFilled(sR, 4, UiRgb(dark, a));
}

// ---- the camera ------------------------------------------------------------------------------

const char* const kShotNames[7] = {"OFF", "CINEMATIC", "AUTO DRIVE VIEW", "LOW CHASE", "HIGH ORBIT", "SIDE TRACK", "FRONT"};
constexpr int kCamModes = 7;
int g_camMode = -1;              // 0 off, 1 auto, 2..5 a fixed shot
double g_camToastAt = -10.0;
float g_camWeight = 0.0f;        // eased 0..1 over the solver's pose
int g_shot = 2, g_shotPrev = 2;  // the shot shown (2..5) and the one it eases from
float g_shotT = 1.0f;            // 0..1 ease between them
float g_shotClock = 0.0f;
float g_orbit = 0.0f;
float g_camHeading = 0.0f;       // smoothed car heading (rad, atan2(nz, nx))
bool g_camHeadingInit = false;
float g_camDist = 0.0f;          // smoothed occlusion distance factor
float g_camHk = 1.0f;            // smoothed height factor (lowered under a deck)
float g_camOcc = 0.0f;           // 0..1 the shot is walled in: the solver's pose shows through
struct ShotPose { float az, dist, height, lookAhead, lookUp, fovDeg; };

// The lens inside another car's body (its footprint widened by 0.3 block, under its roof).
bool EyeInCar(float x, float y, float z) {
    CarFootprint feet[48];
    const int n = CarBodiesFootprints(feet, 48);
    for (int i = 0; i < n; ++i) {
        const CarFootprint& f = feet[i];
        if (std::hypot(f.cx - g_pose.x, f.cz - g_pose.z) < 0.3f) continue;   // our own
        if (y > f.cy + 1.2f) continue;
        const float dx = x - f.cx, dz = z - f.cz;
        if (std::fabs(dx * f.rx + dz * f.rz) < f.hx + 0.3f && std::fabs(dx * f.fx + dz * f.fz) < f.hz + 0.3f) return true;
    }
    return false;
}

ShotPose ShotOf(int s) {
    switch (s) {
        case 3: return {kPi, 2.35f, 0.62f, 2.6f, 0.22f, 60.0f};         // low chase
        case 4: return {kPi + g_orbit, 4.6f, 3.4f, 0.6f, 0.0f, 50.0f};   // high orbit (az from the nose; pi is behind)
        case 5: return {kPi * 0.42f, 2.9f, 0.55f, 0.9f, 0.18f, 52.0f};  // side tracking, a little ahead of the right door
        case 6: return {kPi * 0.08f, 3.7f, 0.75f, -0.2f, 0.15f, 46.0f}; // front, looking back at the car
        // the Auto Drive view: about 8.5 m back, a little to the right, and 5.5 m up (4 m a block), pitched down ~19 degrees, wide, the car in
        // the lower middle third and the band running ahead of it
        default: return {kPi - 0.12f, 2.1f, 1.4f, 2.0f, 0.0f, 55.0f};
    }
}

void PollCameraKey() {
    if (g_camMode < 0) g_camMode = g_cfg.camera;
    // the key cycles: off -> cinematic (auto) -> chase -> orbit -> side -> front -> off
    static bool down = false;
    const bool pressed = g_cfg.cameraKey > 0 && (GetAsyncKeyState(g_cfg.cameraKey) & 0x8000) != 0;
    if (pressed && !down && !DebugMenuVisible() && !CityMapOpen() && g_active) {
        g_camMode = (g_camMode + 1) % kCamModes;
        g_camToastAt = NowSec();
        if (g_camMode == 1) { g_shotClock = 0.0f; }
        Log("ad viz: camera %s", kShotNames[g_camMode]);
        if (g_camMode != 0 && CurrentViewMode() == ViewMode::Classic) SetViewMode(ViewMode::ThirdPerson);
    }
    down = pressed;
}

}  // namespace

// ---- the interface ----------------------------------------------------------------------------

bool AdVizActive() { return g_active; }

bool AdVizOwnsRoute() { return g_active && g_cfg.route && g_shapes.ribbon.size() >= 2; }

bool AdVizHudTakeover() { return g_active && g_cfg.hud && StreetPresentation(); }

void AdVizDrawWorld(IDirect3DDevice9* device, const gta2::Camera& camera, int frame, bool remix, bool street) {
    (void)camera;
    Tick(frame);
    if (!g_active || !device) return;
    // The classic view keeps its picture: the card only (viz_classic); the world shapes are the street views'.
    if (!street) return;
    g_lastRemix = remix;
    if (remix) {
        if (!g_cfg.screenFallback) DrawRemix();
    } else if (!g_cfg.screenFallback) {
        DrawPlain(device);
    }
}

namespace {
// UI colours (sRGB 0..255)
struct C8 { int r, g, b; };
constexpr C8 kPanel = {11, 14, 20}, kPanel2 = {17, 21, 31}, kBorder = {31, 38, 51}, kLabel = {124, 134, 150}, kWhite = {244, 246, 250};
ImU32 U8(C8 c, float a = 1.0f) { return UiCol(c.r, c.g, c.b, a); }

// Text with letter spacing (the panels' small capitals).
void Caps(ImDrawList* dl, float x, float y, const char* s, ImU32 col, int align = 0) {
    const float sp = 1.1f * g_u;
    float w = 0;
    for (const char* q = s; *q; ++q) { char b[2] = {*q, 0}; w += TextW(g_f.caps, g_f.capsPx, b) + sp; }
    if (align == 1) x -= w * 0.5f; else if (align == 2) x -= w;
    for (const char* q = s; *q; ++q) {
        char b[2] = {*q, 0};
        dl->AddText(g_f.caps, g_f.capsPx, ImVec2(x, y - g_f.capsPx * 0.5f), col, b);
        x += TextW(g_f.caps, g_f.capsPx, b) + sp;
    }
}

void Panel(ImDrawList* dl, ImVec2 a, ImVec2 b, float alpha) {
    const float r = 14 * g_u;
    dl->AddRectFilled(ImVec2(a.x, a.y + 2 * g_u), ImVec2(b.x, b.y + 4 * g_u), UiCol(0, 0, 0, 0.25f * alpha), r);
    dl->AddRectFilled(a, b, U8(kPanel, 0.86f * alpha), r);
    dl->AddRect(a, b, U8(kBorder, alpha), r, 0, 1.0f);
}

// A turn arrow: a stem up and a head turned left (dir -1), right (1) or straight (0), in a box of size s at c.
void TurnArrow(ImDrawList* dl, ImVec2 c, float s, int dir, ImU32 col, float th) {
    const ImVec2 base(c.x - dir * s * 0.18f, c.y + s * 0.5f), knee(c.x - dir * s * 0.18f, c.y);
    dl->AddLine(base, knee, col, th);
    ImVec2 tip;
    if (dir == 0) { tip = ImVec2(c.x, c.y - s * 0.5f); dl->AddLine(knee, tip, col, th); }
    else { tip = ImVec2(c.x + dir * s * 0.42f, c.y - s * 0.32f); dl->AddLine(knee, tip, col, th); }
    const float dx = tip.x - knee.x, dy = tip.y - knee.y, l = std::sqrt(dx * dx + dy * dy);
    const float ux = dx / l, uy = dy / l, vx = -uy, vy = ux, h = s * 0.26f;
    const ImVec2 p1(tip.x - ux * h + vx * h * 0.8f, tip.y - uy * h + vy * h * 0.8f), p2(tip.x - ux * h - vx * h * 0.8f, tip.y - uy * h - vy * h * 0.8f);
    dl->AddTriangleFilled(tip, p1, p2, col);
}

void Chevrons2(ImDrawList* dl, float x, float y, float s, bool up, ImU32 col) {
    for (int i = 0; i < 2; ++i) {
        const float yy = y + (up ? -1 : 1) * (i * s * 0.45f - s * 0.22f);
        const float d = up ? s * 0.3f : -s * 0.3f;
        dl->AddLine(ImVec2(x - s * 0.4f, yy + d), ImVec2(x, yy), col, 1.6f * g_u);
        dl->AddLine(ImVec2(x, yy), ImVec2(x + s * 0.4f, yy + d), col, 1.6f * g_u);
    }
}

std::string GameName(const std::string& key) {
    std::u16string t;
    if (key.empty() || !Hud3dGameText(key.c_str(), &t)) return std::string();
    std::string o;
    for (char16_t c : t) if (c >= 0x20 && c < 0x7F) o.push_back(static_cast<char>(c));
    while (!o.empty() && o[0] == ' ') o.erase(0, 1);
    return o;
}

std::string DistrictName(float renderX, float renderZ) {
    const citymap::Level* lv = CityMapLevel();
    if (!lv) return std::string();
    return GameName(lv->DistrictKeyAt(static_cast<int>(renderX), static_cast<int>(static_cast<float>(gta2::kMapHeight) - renderZ)));
}

std::string ClockText(float hours) {
    while (hours < 0) hours += 24; while (hours >= 24) hours -= 24;
    int h = static_cast<int>(hours), m = static_cast<int>((hours - h) * 60.0f);
    const bool pm = h >= 12;
    int h12 = h % 12; if (h12 == 0) h12 = 12;
    char b[24];
    snprintf(b, sizeof b, "%d:%02d %s", h12, m, pm ? "pm" : "am");
    return b;
}
}  // namespace

void AdVizDrawHud(IDirect3DDevice9* device, int width, int height) {
    if (!g_active || !device || width <= 0 || height <= 0 || DebugMenuVisible() || CityMapOpen()) return;
    const bool street = StreetPresentation();
    if (!g_cfg.classic && !street) return;
    if (!EnsureContext(device, height)) return;
    ImGuiContext* previous = ImGui::GetCurrentContext();
    ImGui::SetCurrentContext(g_ctx);
    if (g_fontHeight != height) BuildFonts(height);
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(static_cast<float>(width), static_cast<float>(height));
    io.DeltaTime = 1.0f / 30.0f;
    ImGui::NewFrame();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const float u = g_u, W = static_cast<float>(width), H = static_cast<float>(height);
    const double now = NowSec();
    const float t = static_cast<float>(g_gameT);
    const Rgb rc = RiskColour(g_riskShown);
    const float mpb = g_cur.valid ? g_cur.mpb : kCityMapMetresPerBlock;

    // The destination pin (the objective pin's form, in mint), its distance over it.
    if (street && g_cfg.route && g_ad.haveDest) {
        float px, py;
        const float dist = std::hypot(g_ad.destX - g_pose.x, g_ad.destZ - g_pose.z);
        if (dist > 1.5f && LiveWorldToScreen(g_ad.destX, g_shapes.by + 1.2f, g_ad.destZ, &px, &py) && px > 0.03f && px < 0.97f && py > 0.08f && py < 0.95f) {
            const float sz = u * (std::max)(12.0f, (std::min)(20.0f, 20.0f - (dist - 6.0f) * 0.12f));
            const ImVec2 tip(px * W, py * H + std::sin(t * 3.2f) * 0.18f * sz);
            Pin(dl, tip, sz, kMint, 0.95f);
            const std::string d = CityMapDistanceText(g_ad.remainingBlocks > 0 ? g_ad.remainingBlocks : dist);
            Txt(dl, g_f.label, g_f.labelPx, tip.x, tip.y - 2.05f * sz - 8 * u, d.c_str(), U8(kWhite, 0.95f), 1);
        }
    }

    // BRAKING: a pill at the top centre.
    if (g_cfg.hazard && g_brakeShown > 0.02f) {
        const float a = g_brakeShown;
        const char* s = "BRAKING";
        const float tw = TextW(g_f.label, g_f.labelPx * 1.15f, s);
        const float cx = W * 0.5f, cy = 30 * u, hw = tw * 0.5f + 30 * u, hh = 15 * u;
        dl->AddRectFilled(ImVec2(cx - hw, cy - hh), ImVec2(cx + hw, cy + hh), UiCol(239, 68, 68, 0.92f * a), hh);
        Chevrons2(dl, cx - hw + 16 * u, cy, 11 * u, false, U8(kWhite, a));
        Txt(dl, g_f.label, g_f.labelPx * 1.15f, cx + 6 * u, cy, s, U8(kWhite, a), 1, false);
        Caps(dl, cx, cy + hh + 10 * u, "BADAS COLLISION ALERT", UiCol(254, 202, 202, 0.9f * a), 1);
    }

    if (g_cfg.hud && street) {
        // Top left: the speed, km/h, the mode in mint, the MAX box.
        const float x0 = 26 * u, y0 = 18 * u;
        const float kmh = g_ad.speedMps >= 0.0f ? std::fabs(g_ad.speedMps) * 3.6f : (std::max)(0.0f, g_speedBps) * mpb * 3.6f;
        char sp[16];
        snprintf(sp, sizeof sp, "%.0f", kmh);
        Txt(dl, g_f.num, g_f.numPx, x0 - 2 * u, y0 + 28 * u, sp, U8(kWhite));
        Txt(dl, g_f.small, g_f.smallPx, x0, y0 + 62 * u, "km/h", U8(kWhite, 0.85f));
        Txt(dl, g_f.label, g_f.labelPx, x0, y0 + 82 * u, "Auto Drive", UiRgb(kMint));
        {
            const float bx = x0, by = y0 + 96 * u, bw = 34 * u, bh = 38 * u;
            dl->AddRectFilled(ImVec2(bx, by), ImVec2(bx + bw, by + bh), U8(kWhite, 0.92f), 7 * u);
            Caps(dl, bx + bw * 0.5f, by + 9 * u, "MAX", U8(kPanel), 1);
            char mx[8];
            const float lim = g_ad.maxMps > 0.5f ? g_ad.maxMps * 3.6f : 50.0f;
            snprintf(mx, sizeof mx, "%.0f", std::round(lim / 5.0f) * 5.0f);
            Txt(dl, g_f.mid, g_f.midPx, bx + bw * 0.5f, by + 25 * u, mx, U8(kPanel), 1, false);
        }
        // Next to it: the next turn, its distance, the district.
        {
            CityMapGuide guide;
            const bool have = CityMapGuideNow(&guide);
            int dir = 0;
            float dm = -1.0f;
            if (have && guide.turnBlocks >= 0.0f) { dir = guide.turnDir; dm = guide.turnBlocks * kCityMapMetresPerBlock; }
            else if (g_shapes.turn) { dir = g_shapes.turnDir; dm = g_shapes.turnAt.s * mpb; }
            const float ax = x0 + 112 * u, ay = y0 + 20 * u;
            TurnArrow(dl, ImVec2(ax + 12 * u, ay), 24 * u, dir, U8(kWhite), 3.0f * u);
            char dt[32];
            if (dm >= 0.0f) snprintf(dt, sizeof dt, "%.0f m", dm >= 100.0f ? std::round(dm / 10.0f) * 10.0f : std::round(dm));
            else snprintf(dt, sizeof dt, "%s", g_ad.remainingBlocks >= 0 ? CityMapDistanceText(g_ad.remainingBlocks).c_str() : "");
            for (char* q = dt; *q; ++q) *q = static_cast<char>(tolower(static_cast<unsigned char>(*q)));
            Txt(dl, g_f.big, g_f.bigPx * 0.85f, ax + 34 * u, ay - 2 * u, dt, U8(kWhite));
            const std::string where = DistrictName(g_pose.x + g_pose.nx * 6.0f, g_pose.z + g_pose.nz * 6.0f);
            Txt(dl, g_f.small, g_f.smallPx, ax + 34 * u, ay + 20 * u, where.empty() ? (dir < 0 ? "Turn left" : dir > 0 ? "Turn right" : "Continue") : where.c_str(),
                U8(kWhite, 0.8f));
        }
        // Top right: the game's clock.
        Txt(dl, g_f.mid, g_f.midPx, W - 26 * u, y0 + 6 * u, ClockText(TimeOfDayHour()).c_str(), U8(kWhite), 2);

        // Bottom right of centre: the trip card.
        {
            const float cx0 = W * 0.545f, cx1 = W * 0.835f, cy1 = H - 22 * u, cy0 = cy1 - 96 * u;
            dl->AddRectFilled(ImVec2(cx0, cy0), ImVec2(cx1, cy1), UiCol(0, 0, 0, 0.52f), 14 * u);
            const float px = cx0 + 14 * u, pr = cx1 - 14 * u;
            const float eta = g_ad.etaSeconds >= 0.0f ? g_ad.etaSeconds : -1.0f;
            const std::string arr = eta >= 0.0f ? ClockText(TimeOfDayHour() + eta / 3600.0f) : std::string("--");
            Txt(dl, g_f.label, g_f.labelPx, px, cy0 + 17 * u, arr.c_str(), U8(kWhite));
            char rt[48];
            const float km = g_ad.remainingBlocks >= 0.0f ? g_ad.remainingBlocks * kCityMapMetresPerBlock / 1000.0f : 0.0f;
            if (g_ad.state == AdState::Arrived) snprintf(rt, sizeof rt, "Arrived");
            else if (g_ad.state == AdState::HandBack) snprintf(rt, sizeof rt, "%s", g_ad.hold && g_ad.hold[0] ? g_ad.hold : "Take the wheel");
            else snprintf(rt, sizeof rt, "%d min   %.1f km", eta >= 0 ? static_cast<int>(std::ceil(eta / 60.0f)) : 0, km);
            Txt(dl, g_f.label, g_f.labelPx, pr, cy0 + 17 * u, rt, U8(kWhite), 2);
            std::string dest = g_ad.haveDest ? DistrictName(g_ad.destX, g_ad.destZ) : std::string();
            if (dest.empty() && g_ad.haveDest) { char b[40]; snprintf(b, sizeof b, "Destination %.0f, %.0f", g_ad.destX, static_cast<float>(gta2::kMapHeight) - g_ad.destZ); dest = b; }
            Txt(dl, g_f.small, g_f.smallPx, px, cy0 + 37 * u, dest.c_str(), U8(kWhite, 0.85f));
            // progress
            const float frac = g_tripStart > 0.0f && g_ad.remainingBlocks >= 0.0f ? Clamp01(1.0f - g_ad.remainingBlocks / g_tripStart) : 0.0f;
            const float ly = cy0 + 52 * u;
            dl->AddLine(ImVec2(px, ly), ImVec2(pr, ly), UiCol(255, 255, 255, 0.25f), 2.0f * u);
            dl->AddLine(ImVec2(px, ly), ImVec2(px + (pr - px) * frac, ly), UiRgb(kMint), 2.0f * u);
            dl->AddCircleFilled(ImVec2(px + (pr - px) * frac, ly), 3.5f * u, UiRgb(kMint), 12);
            dl->AddLine(ImVec2(cx0, ly + 10 * u), ImVec2(cx1, ly + 10 * u), UiCol(255, 255, 255, 0.10f), 1.0f);
            const float by = cy1 - 17 * u;
            Txt(dl, g_f.label, g_f.labelPx, (cx0 + cx1) * 0.5f - 8 * u, by, "End Trip", U8(kWhite), 1, false);
            const float kx = (cx0 + cx1) * 0.5f + TextW(g_f.label, g_f.labelPx, "End Trip") * 0.5f + 2 * u;
            dl->AddRect(ImVec2(kx, by - 8 * u), ImVec2(kx + 16 * u, by + 8 * u), UiCol(255, 255, 255, 0.6f), 4 * u, 0, 1.0f);
            Txt(dl, g_f.caps, g_f.capsPx * 1.1f, kx + 8 * u, by, "J", U8(kWhite, 0.85f), 1, false);
        }

        // Bottom left: the BADAS panel.
        {
            const float bw = 316 * u, bh = 124 * u;
            const ImVec2 a(22 * u, H - 22 * u - bh), b(a.x + bw, a.y + bh);
            Panel(dl, a, b, 1.0f);
            // the risk gauge
            const ImVec2 gc(a.x + 54 * u, a.y + 54 * u);
            const float R = 33 * u, a0 = kPi * 0.75f, span = kPi * 1.5f;
            dl->PathArcTo(gc, R, a0, a0 + span, 40);
            dl->PathStroke(U8(kBorder), 0, 5.0f * u);
            const float fr = g_badasOnline ? Clamp01(g_riskShown) : 0.0f;
            if (fr > 0.005f) { dl->PathArcTo(gc, R, a0, a0 + span * fr, 40); dl->PathStroke(UiRgb(rc), 0, 5.0f * u); }
            {   // the alert threshold tick
                const float ta = a0 + span * g_cfg.alertThreshold;
                dl->AddLine(ImVec2(gc.x + std::cos(ta) * (R - 6 * u), gc.y + std::sin(ta) * (R - 6 * u)), ImVec2(gc.x + std::cos(ta) * (R + 6 * u), gc.y + std::sin(ta) * (R + 6 * u)),
                            U8(kWhite, 0.85f), 1.5f * u);
            }
            char pc[16];
            snprintf(pc, sizeof pc, g_badasOnline ? "%.0f" : "--", fr * 100.0f);
            Txt(dl, g_f.big, g_f.bigPx * 0.9f, gc.x, gc.y - 2 * u, pc, UiRgb(g_badasOnline ? rc : Rgb{0.5f, 0.55f, 0.6f}), 1, false);
            Caps(dl, gc.x, gc.y + 17 * u, "RISK %", U8(kLabel), 1);
            // predicted intent
            const float ix = a.x + 106 * u;
            Caps(dl, ix, a.y + 18 * u, "PREDICTED INTENT", U8(kLabel));
            if (g_badasOnline) {
                const C8 violet = {167, 139, 250};
                TurnArrow(dl, ImVec2(ix + 8 * u, a.y + 42 * u), 15 * u, g_intentTurn, U8(violet), 2.2f * u);
                Txt(dl, g_f.mid, g_f.midPx, ix + 22 * u, a.y + 41 * u, g_intentTurn < 0 ? "Turn left" : g_intentTurn > 0 ? "Turn right" : "Straight", U8(violet));
                // What Auto Drive does for BADAS wins over the model's own speed intent: braking for it (red),
                // easing off under its caution cap (amber); otherwise the best mode's intent.
                const bool adBrake = g_ad.state == AdState::Braking || g_brakeShown > 0.5f || strcmp(g_ad.hold, "badas") == 0;
                const bool adCaution = !adBrake && strncmp(g_ad.hold, "badas caution", 13) == 0;
                const bool brake = adBrake || (!adCaution && g_intentSpeed < 0);
                const C8 sc = adBrake ? C8{239, 68, 68} : (adCaution || brake) ? C8{245, 158, 11} : (g_intentSpeed > 0 ? C8{52, 211, 153} : kLabel);
                const char* what = adBrake ? "Braking" : adCaution ? "Easing off" : brake ? "Braking" : g_intentSpeed > 0 ? "Accelerate" : "Cruise";
                if (g_intentSpeed != 0 || brake || adCaution) Chevrons2(dl, ix + 6 * u, a.y + 64 * u, 9 * u, !(brake || adCaution), U8(sc));
                Txt(dl, g_f.small, g_f.smallPx, ix + 16 * u, a.y + 64 * u, what, U8(sc));
                char ac[24];
                snprintf(ac, sizeof ac, "%+.1f m/s2", g_intentAccel);
                dl->AddText(g_f.mono, g_f.monoPx, ImVec2(ix + 16 * u, a.y + 74 * u), U8(kLabel), ac);
            } else {
                const float pa = 0.75f + 0.25f * std::sin(t * 3.0f);
                Txt(dl, g_f.label, g_f.labelPx, ix, a.y + 44 * u, "BADAS OFFLINE", UiCol(245, 158, 11, pa));
            }
            // collision risk: the last 10 s, the threshold line
            const float sx0 = a.x + 214 * u, sx1 = b.x - 16 * u, sy0 = a.y + 30 * u, sy1 = a.y + 84 * u;
            Caps(dl, sx0, a.y + 18 * u, "COLLISION RISK", U8(kLabel));
            dl->AddRectFilled(ImVec2(sx0, sy0), ImVec2(sx1, sy1), U8(kPanel2), 6 * u);
            const float ty = sy1 - (sy1 - sy0) * g_cfg.alertThreshold;
            for (float x = sx0 + 2 * u; x < sx1 - 2 * u; x += 6 * u) dl->AddLine(ImVec2(x, ty), ImVec2((std::min)(x + 3 * u, sx1 - 2 * u), ty), UiCol(239, 68, 68, 0.7f), 1.0f);
            ImVec2 pts[100];
            for (int i = 0; i < 100; ++i) {
                const float v = Clamp01(g_riskHist[(g_riskHistAt + i) % 100]);
                pts[i] = ImVec2(sx0 + (sx1 - sx0) * i / 99.0f, sy1 - 2 * u - (sy1 - sy0 - 4 * u) * v);
            }
            dl->AddPolyline(pts, 100, UiRgb(rc), 0, 1.6f * u);
            // footer
            dl->AddLine(ImVec2(a.x + 14 * u, b.y - 22 * u), ImVec2(b.x - 14 * u, b.y - 22 * u), U8(kBorder), 1.0f);
            dl->AddText(g_f.mono, g_f.monoPx, ImVec2(a.x + 14 * u, b.y - 16 * u), U8(kLabel), "BADAS - collision anticipation");
            const char* st = AdStateName(g_ad.state);
            dl->AddText(g_f.mono, g_f.monoPx, ImVec2(b.x - 14 * u - g_f.mono->CalcTextSizeA(g_f.monoPx, FLT_MAX, 0, st).x, b.y - 16 * u),
                        g_ad.state == AdState::Braking ? UiCol(239, 68, 68) : UiRgb(kMint), st);
        }
    } else if (g_cfg.hud) {
        // The classic view: a compact BADAS line, bottom right.
        char line[64];
        snprintf(line, sizeof line, "AUTO DRIVE  %s   RISK %s", AdStateName(g_ad.state), g_badasOnline ? "" : "OFFLINE");
        const float w = TextW(g_f.label, g_f.labelPx, line) + 60 * u;
        const ImVec2 a(W - 22 * u - w, H - 22 * u - 30 * u), b(W - 22 * u, H - 22 * u);
        Panel(dl, a, b, 1.0f);
        Txt(dl, g_f.label, g_f.labelPx, a.x + 14 * u, (a.y + b.y) * 0.5f, line, U8(kWhite));
        if (g_badasOnline) { char pc[8]; snprintf(pc, sizeof pc, "%.0f%%", g_riskShown * 100); Txt(dl, g_f.label, g_f.labelPx, b.x - 14 * u, (a.y + b.y) * 0.5f, pc, UiRgb(rc), 2); }
    }

    // The camera shot's name, for two seconds after a change.
    if (now - g_camToastAt < 2.2 && g_camMode >= 0) {
        const float a = Clamp01(static_cast<float>(2.2 - (now - g_camToastAt)) / 0.4f);
        char s[48];
        snprintf(s, sizeof s, "CAMERA  %s", kShotNames[g_camMode]);
        const float cx = W * 0.5f, cy = H * 0.62f;
        const float tw = TextW(g_f.caps, g_f.capsPx, s) + 30 * u;
        dl->AddRectFilled(ImVec2(cx - tw * 0.5f - 8 * u, cy - 12 * u), ImVec2(cx + tw * 0.5f + 8 * u, cy + 12 * u), U8(kPanel, 0.8f * a), 12 * u);
        Caps(dl, cx, cy, s, U8(kWhite, a), 1);
    }

    ImGui::EndFrame();
    ImGui::Render();
    RenderUi(g_device, ImGui::GetDrawData());
    ImGui::SetCurrentContext(previous);
}

bool AdVizCamera(const PlayerState& player, gta2::Camera* camera, float dt) {
    ReadConfig();
    if (g_camMode < 0) g_camMode = g_cfg.camera;
    if (dt <= 0.0f || dt > 0.25f) dt = kStep;
    const bool want = g_active && g_camMode > 0 && player.valid && player.inVehicle && CurrentViewMode() == ViewMode::ThirdPerson && g_pose.valid;
    g_camWeight += ((want ? 1.0f : 0.0f) - g_camWeight) * (1.0f - std::exp(-dt / 0.45f));
    if (!want && g_camWeight < 0.01f) { g_camWeight = 0.0f; g_camHeadingInit = false; return false; }

    // the car's frame, its heading smoothed (no shake from the game's step)
    const float hd = std::atan2(g_pose.nz, g_pose.nx);
    if (!g_camHeadingInit) { g_camHeading = hd; g_camHeadingInit = true; g_camDist = 1.0f; }
    g_camHeading += WrapPi(hd - g_camHeading) * (1.0f - std::exp(-dt / 0.55f));   // a gentle lag on turns
    // which shot
    int wantShot = g_camMode >= 2 ? g_camMode : g_shot;
    if (g_camMode == 1) {
        g_shotClock += dt;
        if (g_shotClock > g_cfg.shotSeconds) {
            g_shotClock = 0.0f;
            static const int kOrder[6] = {2, 5, 4, 3, 6, 4};
            static int at = 0;
            at = (at + 1) % 6;
            wantShot = kOrder[at];
            // a BADAS alert holds the low chase: the road ahead is the story
            if (g_alertShown > 0.5f) wantShot = 2;
        }
    }
    if (wantShot != g_shot) { g_shotPrev = g_shot; g_shot = wantShot; g_shotT = 0.0f; }
    g_shotT = (std::min)(1.0f, g_shotT + dt / 1.8f);
    g_orbit += dt * 0.16f;
    const ShotPose a = ShotOf(g_shotPrev), b = ShotOf(g_shot);
    const float e = Smooth(g_shotT);
    // eased in polar form round the car, so the move swings round it instead of through it
    const float az = a.az + WrapPi(b.az - a.az) * e;
    const float dist = Lerp(a.dist, b.dist, e), hgt = Lerp(a.height, b.height, e);
    const float look = Lerp(a.lookAhead, b.lookAhead, e), lookUp = Lerp(a.lookUp, b.lookUp, e), fov = Lerp(a.fovDeg, b.fovDeg, e);
    const float fx = std::cos(g_camHeading), fz = std::sin(g_camHeading);
    float lx, lz;
    LeftOf(fx, fz, &lx, &lz);
    // az measured from the nose toward the car's right (-left)
    const float ox = fx * std::cos(az) - lx * std::sin(az), oz = fz * std::cos(az) - lz * std::sin(az);
    const gta2::Vec3 pivot = {g_pose.x, g_pose.y + 0.35f, g_pose.z};
    // keep the lens out of walls: pull in along the line from the pivot (fast in, slow out), never closer than the
    // car's own half length plus a margin; a shot still walled in there hands the picture back to the chase solver
    // (which has its own wall rules) until it is clear again.
    const float minK = (std::min)(1.0f, (g_pose.halfL + 0.7f) / (std::max)(0.5f, dist));
    // Candidates: the full distance at the shot's height, then lower (an elevated railway or a deck over the street
    // above the lens), then pulled in. A wall (a side face) on the line, the lens in a block or in another car's body
    // rule a candidate out; a lid overhead does not (it is not between the lens and the car).
    float k = 1.0f, hk = 1.0f;
    bool clear = false;
    auto ok = [&](float kk, float hh) {
        const float dd = dist * kk;
        const float ex = pivot.x + ox * dd, ey = g_pose.y + hgt * hh, ez = pivot.z + oz * dd;
        return !ViewLineWalled(pivot.x, pivot.y + 0.2f, pivot.z, ex, ey, ez) && !ViewPointWalled(ex, ey, ez) && !EyeInCar(ex, ey, ez);
    };
    static const float kH[4] = {1.0f, 0.8f, 0.6f, 0.45f};
    for (int j = 0; j < 4 && !clear; ++j) if (ok(1.0f, kH[j])) { clear = true; hk = kH[j]; }
    for (int i = 0; i < 10 && !clear; ++i) {
        if (k <= minK) break;
        k = (std::max)(minK, k * 0.85f);
        for (int j = 0; j < 4 && !clear; ++j) if (ok(k, kH[j])) { clear = true; hk = kH[j]; }
    }
    if (!clear) { k = minK; hk = 0.45f; }
    g_camHk += (hk - g_camHk) * (1.0f - std::exp(-dt / (hk < g_camHk ? 0.15f : 0.8f)));
    g_camOcc += ((clear ? 0.0f : 1.0f) - g_camOcc) * (1.0f - std::exp(-dt / (clear ? 0.5f : 0.1f)));
    g_camDist += (k - g_camDist) * (1.0f - std::exp(-dt / (k < g_camDist ? 0.08f : 0.6f)));
    const float d = dist * g_camDist;
    gta2::Vec3 eye = {pivot.x + ox * d, g_pose.y + hgt * g_camHk, pivot.z + oz * d};
    float gy;
    if (GroundY(eye.x, eye.z, eye.y + 0.5f, &gy) && eye.y < gy + 0.25f) eye.y = gy + 0.25f;
    const gta2::Vec3 target = {g_pose.x + fx * look, g_pose.y + lookUp, g_pose.z + fz * look};
    const float vx = target.x - eye.x, vy = target.y - eye.y, vz = target.z - eye.z;
    const float vl = std::sqrt(vx * vx + vy * vy + vz * vz);
    if (vl < 1e-3f) return false;
    const float yaw = std::atan2(vx, vz), pitch = std::asin((std::max)(-1.0f, (std::min)(1.0f, vy / vl)));
    // over the solver's pose by the weight
    const float w = Smooth(g_camWeight) * (1.0f - Smooth(g_camOcc));
    static double camLog = 0.0;
    if (NowSec() - camLog > 2.0) {
        camLog = NowSec();
        Log("ad viz: camera %s shot %d weight %.2f, distance x%.2f height x%.2f, walled-in %.2f", kShotNames[g_camMode], g_shot, g_camWeight, g_camDist, g_camHk, g_camOcc);
    }
    const gta2::Vec3 sp = camera->Position();
    const gta2::Vec3 pos = {Lerp(sp.x, eye.x, w), Lerp(sp.y, eye.y, w), Lerp(sp.z, eye.z, w)};
    camera->SetPosition(pos);
    camera->SetOrientation(camera->Yaw() + WrapPi(yaw - camera->Yaw()) * w, Lerp(camera->Pitch(), pitch, w));
    camera->SetRoll(Lerp(camera->Roll(), 0.0f, w));
    camera->SetFovY(Lerp(camera->FovY(), fov * kPi / 180.0f, w));
    return true;
}

}  // namespace gta2dx9
