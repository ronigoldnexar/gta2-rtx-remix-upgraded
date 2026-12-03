// AUTO-DRIVE (core): route, speed plan and controls for the self-driving player's car.
// See auto_drive.h for the outline and docs/auto-drive.md for the behaviour and its measurements.
//
// Everything here runs once a frame on the game's thread (AutoDriveUpdate from world_view.cpp, right
// after CityMapUpdate). The car is driven only through the keys the game reads (ViewSetAutoDriveKeys):
// Up, Down, Left, Right and Space (handbrake). Nothing in the game is written.

#include "auto_drive.h"
#include "auto_drive_badas.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "beats.h"
#include "city_map.h"
#include "city_route.h"
#include "compat.h"
#include "game_access.h"
#include "log.h"
#include "view_modes.h"
#include "world_view.h"

namespace gta2dx9 {
namespace {

using citymap::Level;
using citymap::Node;

#ifndef GTA2DX9_HAVE_BADAS_LINK
bool BadasLatest(BadasOutput*) { return false; }   // no BADAS module in this build: always offline
#endif

constexpr float kPi = 3.14159265f;

// ---- settings ---------------------------------------------------------------------------

struct Config {
    bool loaded = false;
    bool enabled = false;      // [auto_drive] enabled
    int key = 'J';             // [auto_drive] key: toggles Auto Drive; on the open map, the waypoint at the cursor and go
    float cruise = 3.8f;       // blocks a second ([auto_drive] cruise_kmh)
    float turn = 1.7f;         // blocks a second through a square corner ([auto_drive] turn_kmh)
    float decel = 2.6f;        // blocks a second squared, the planned braking
    float look0 = 1.1f, lookK = 0.32f;   // pure-pursuit lookahead: look0 + lookK * speed, blocks
    float steerLead = 0.22f;   // seconds of measured yaw rate taken off the heading error (damping)
    float steerBand = 0.04f;   // radians of heading error left alone
    float badasRisk = 0.75f;   // [auto_drive] badas_brake_risk (the alert level when a raw risk is read)
    float badasCautionRisk = 0.5f;   // [auto_drive] badas_caution_risk: ease off from here
    float badasCautionCap = 0.5f;    // [auto_drive] badas_caution_cap_pct / 100: the cap, a share of the cruise
    float badasBrakeMps = 2.0f;      // [auto_drive] badas_brake_min_mps: no BADAS full brake below this
    bool lights = true;        // [auto_drive] traffic_lights
    bool yield = true;         // [auto_drive] give_way
    float metres = 4.0f;       // metres a block ([citymap] metres_per_block)
};
Config g_cfg;

const char* IniPath() { return ViewModes().devIniPath; }

int ParseKey(const char* name) {
    if (!name || !name[0]) return 0;
    if ((name[0] == 'F' || name[0] == 'f') && name[1]) { const int n = atoi(name + 1); if (n >= 1 && n <= 24) return VK_F1 + n - 1; }
    if (!name[1]) return toupper(static_cast<unsigned char>(name[0]));
    if (name[0] == '0' && (name[1] == 'x' || name[1] == 'X')) return static_cast<int>(strtol(name, nullptr, 16));
    return 0;
}

float IniFloat(const char* ini, const char* sec, const char* key, float def) {
    char b[32] = {};
    GetPrivateProfileStringA(sec, key, "", b, sizeof b, ini);
    return b[0] ? static_cast<float>(atof(b)) : def;
}

void LoadConfig() {
    if (g_cfg.loaded) return;
    g_cfg.loaded = true;
    const char* ini = IniPath();
    if (ini && ini[0]) {
        g_cfg.enabled = GetPrivateProfileIntA("auto_drive", "enabled", 0, ini) != 0;
        char key[16] = {};
        GetPrivateProfileStringA("auto_drive", "key", "J", key, sizeof key, ini);
        g_cfg.key = ParseKey(key) ? ParseKey(key) : 'J';
        const float m = IniFloat(ini, "citymap", "metres_per_block", 4.0f);
        if (m > 0.1f) g_cfg.metres = m;
        const float toBlocks = 1.0f / 3.6f / g_cfg.metres;
        g_cfg.cruise = (std::max)(1.0f, IniFloat(ini, "auto_drive", "cruise_kmh", 55.0f) * toBlocks);
        g_cfg.turn = (std::max)(0.6f, IniFloat(ini, "auto_drive", "turn_kmh", 25.0f) * toBlocks);
        g_cfg.decel = (std::max)(0.5f, IniFloat(ini, "auto_drive", "decel", 2.6f));
        g_cfg.look0 = IniFloat(ini, "auto_drive", "look0", g_cfg.look0);
        g_cfg.lookK = IniFloat(ini, "auto_drive", "look_k", g_cfg.lookK);
        g_cfg.steerLead = IniFloat(ini, "auto_drive", "steer_lead", g_cfg.steerLead);
        g_cfg.steerBand = IniFloat(ini, "auto_drive", "steer_band", g_cfg.steerBand);
        g_cfg.badasRisk = IniFloat(ini, "auto_drive", "badas_brake_risk", 0.75f);
        g_cfg.badasCautionRisk = IniFloat(ini, "auto_drive", "badas_caution_risk", 0.5f);
        g_cfg.badasCautionCap = (std::max)(0.1f, (std::min)(1.0f, IniFloat(ini, "auto_drive", "badas_caution_cap_pct", 50.0f) / 100.0f));
        g_cfg.badasBrakeMps = IniFloat(ini, "auto_drive", "badas_brake_min_mps", 2.0f);
        g_cfg.lights = GetPrivateProfileIntA("auto_drive", "traffic_lights", 1, ini) != 0;
        g_cfg.yield = GetPrivateProfileIntA("auto_drive", "give_way", 1, ini) != 0;
    }
    Log("autodrive: %s, key 0x%02X, cruise %.2f blocks/s (%.0f km/h), corner %.2f blocks/s, decel %.1f, lights %d, give way %d, BADAS brake at %.2f%s",
        g_cfg.enabled ? "on" : "off", g_cfg.key, g_cfg.cruise, g_cfg.cruise * g_cfg.metres * 3.6f, g_cfg.turn, g_cfg.decel, g_cfg.lights,
        g_cfg.yield, g_cfg.badasRisk,
#ifdef GTA2DX9_HAVE_BADAS_LINK
        ""
#else
        " (no BADAS module in this build)"
#endif
    );
}

// ---- time, keys -------------------------------------------------------------------------

double Now() {
    static LARGE_INTEGER f = {};
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) / static_cast<double>(f.QuadPart);
}

bool g_keyDown = false;
bool KeyEdge(int vk) {
    if (vk <= 0 || vk >= 256) return false;
    const SHORT st = GetAsyncKeyState(vk);
    const bool now = (st & 0x8000) != 0;
    const bool hit = (now && !g_keyDown) || (!now && !g_keyDown && (st & 0x0001) != 0);
    g_keyDown = now;
    return hit;
}

float Wrap(float a) {
    while (a > kPi) a -= 2 * kPi;
    while (a < -kPi) a += 2 * kPi;
    return a;
}

// ---- game reads -------------------------------------------------------------------------

constexpr uintptr_t kPedPoolPtr = 0x005E5BBC;    // PedPool*: +4 live head, chained by +0x160 (city_ai.cpp)
constexpr uintptr_t kPedNext = 0x160;
constexpr uintptr_t kPedCar = 0x16C;
constexpr int kPedStateDead = 9;
constexpr uintptr_t kVehicleDamage = 0x74;       // int16 (city_ai.cpp)
// The traffic lights (gta2_re TrafficLights, 10.5 0x705958; here the 9.6 global read off its only caller,
// the game loop at 0x45C2BC: mov ecx,[0x6721CC]; call 0x4C4A60, whose body is byte for byte 10.5's
// TrafficLightsService_5C2950). One phase for every light in the level: +0x192 the phase (1 north-south
// green, 2 amber, 3 red, 4 east-west green, 5 amber, 6 red, 7 pedestrians, 8 all red), +0x193 its
// timer in frames. The lights stand on the map's zones of type 2 (CreateFromMapZones_5C2AC0).
constexpr uintptr_t kTrafficLightsPtr = 0x006721CC;
constexpr int kZoneTrafficLight = 2;

int LightPhase() {
    int phase = -1;
    GTA2_TRY {
        const uint8_t* tl = *reinterpret_cast<const uint8_t* const*>(kTrafficLightsPtr);
        if (game::PlausiblePointer(tl)) {
            const int ph = tl[0x192];
            if (ph >= 1 && ph <= 8) phase = ph;
        }
    } GTA2_EXCEPT { phase = -1; }
    return phase;
}

struct Other { float x, y, z, vx, vy, speed, hx, hy; bool ped; };

struct Track { float x = 0, y = 0, vx = 0, vy = 0; double t = 0; };
std::unordered_map<uintptr_t, Track> g_tracks;

void Velocity(uintptr_t key, float x, float y, double now, float* vx, float* vy) {
    Track& t = g_tracks[key];
    const double dt = now - t.t;
    if (t.t > 0 && dt > 1e-3 && dt < 0.3) {
        const float ix = static_cast<float>((x - t.x) / dt), iy = static_cast<float>((y - t.y) / dt);
        if (std::fabs(ix) < 30 && std::fabs(iy) < 30) {
            const float k = static_cast<float>((std::min)(1.0, dt / 0.15));
            t.vx += (ix - t.vx) * k; t.vy += (iy - t.vy) * k;
        } else { t.vx = t.vy = 0; }
    } else if (dt >= 0.3) { t.vx = t.vy = 0; }
    t.x = x; t.y = y; t.t = now;
    *vx = t.vx; *vy = t.vy;
}

// The cars (driven or parked, not his own) and the people on foot within `radius` of him.
void ReadOthers(const void* ownCar, const void* ownPed, float px, float py, float radius, double now, std::vector<Other>* out) {
    out->clear();
    GTA2_TRY {
        int guard = 0;
        for (const uint8_t* v = game::VehicleListHead(); v && guard < 400; v = game::NextInList(v, game::kVehicleNext), ++guard) {
            if (v == ownCar) continue;
            float x, y, z;
            if (!game::ReadPlacement(v, game::kVehiclePlacementPtr, &x, &y, &z)) continue;
            if (std::fabs(x - px) > radius || std::fabs(y - py) > radius) continue;
            Other o = {x, y, z, 0, 0, 0, 0, 1, false};
            Velocity(reinterpret_cast<uintptr_t>(v), x, y, now, &o.vx, &o.vy);
            o.speed = std::hypot(o.vx, o.vy);
            game::ReadFacing(v, game::kVehiclePlacementPtr, &o.hx, &o.hy);
            out->push_back(o);
        }
        const uintptr_t pool = *reinterpret_cast<const uintptr_t*>(kPedPoolPtr);
        if (game::PlausiblePointer(reinterpret_cast<const void*>(pool))) {
            const uint8_t* p = *reinterpret_cast<const uint8_t* const*>(pool + 4);
            for (int live = 0; game::PlausiblePointer(p) && live < 300; p = *reinterpret_cast<const uint8_t* const*>(p + kPedNext), ++live) {
                if (p == ownPed) continue;
                if (game::PlausiblePointer(*reinterpret_cast<const void* const*>(p + kPedCar))) continue;   // in a car: counted as the car
                if (*reinterpret_cast<const int32_t*>(p + game::kPedState) == kPedStateDead) continue;
                const float x = *reinterpret_cast<const int32_t*>(p + game::kPedX) * game::kFixedScale;
                const float y = *reinterpret_cast<const int32_t*>(p + game::kPedY) * game::kFixedScale;
                const float z = *reinterpret_cast<const int32_t*>(p + game::kPedZ) * game::kFixedScale;
                if (std::fabs(x - px) > radius || std::fabs(y - py) > radius) continue;
                Other o = {x, y, z, 0, 0, 0, 0, 1, true};
                Velocity(reinterpret_cast<uintptr_t>(p) | 1u, x, y, now, &o.vx, &o.vy);
                o.speed = std::hypot(o.vx, o.vy);
                out->push_back(o);
            }
        }
    } GTA2_EXCEPT {
    }
    static double lastPrune = 0;
    if (now - lastPrune > 5.0) {
        lastPrune = now;
        for (auto it = g_tracks.begin(); it != g_tracks.end();) it = (now - it->second.t > 3.0) ? g_tracks.erase(it) : std::next(it);
    }
}

int OwnDamage(const void* car) {
    int d = -1;
    GTA2_TRY { if (game::PlausiblePointer(car)) d = *reinterpret_cast<const int16_t*>(static_cast<const uint8_t*>(car) + kVehicleDamage); }
    GTA2_EXCEPT { d = -1; }
    return d;
}

// The mission's place target: the HUD's arrow slots (hud3d.cpp: [0x672F40]+0x1F18, 17 of 0x7C; type +0x20,
// kind +0x40, target +0x44/+0x48/+0x4C 16.14). Kind 5 is a place; types 1-4 are phones. The place nearest
// him, else the nearest non-phone target.
bool ObjectiveTarget(float px, float py, float* ox, float* oy) {
    bool found = false;
    GTA2_TRY {
        const uintptr_t hud = *reinterpret_cast<const uintptr_t*>(0x00672F40);
        if (hud > 0x10000) {
            float bestPlace = 1e9f, bestOther = 1e9f, plx = 0, ply = 0, otx = 0, oty = 0;
            for (int i = 0; i < 17; ++i) {
                const uint8_t* slot = reinterpret_cast<const uint8_t*>(hud + 0x1F18 + i * 0x7C);
                const int32_t type = *reinterpret_cast<const int32_t*>(slot + 0x20);
                const int32_t kind = *reinterpret_cast<const int32_t*>(slot + 0x40);
                const int32_t fx = *reinterpret_cast<const int32_t*>(slot + 0x44);
                const int32_t fy = *reinterpret_cast<const int32_t*>(slot + 0x48);
                if ((type == 0 && kind == 0) || (fx == 0 && fy == 0)) continue;
                const float x = fx / 16384.0f, y = fy / 16384.0f, d = std::hypot(x - px, y - py);
                if (kind == 5) { if (d < bestPlace) { bestPlace = d; plx = x; ply = y; } }
                else if (type > 4 && d < bestOther) { bestOther = d; otx = x; oty = y; }
            }
            if (bestPlace < 1e8f) { *ox = plx; *oy = ply; found = true; }
            else if (bestOther < 1e8f) { *ox = otx; *oy = oty; found = true; }
        }
    } GTA2_EXCEPT { found = false; }
    return found;
}

// ---- the route --------------------------------------------------------------------------

// A stretch of the route to stop before: a junction to give way at or a traffic light.
struct Gate {
    float s0 = 0, s1 = 0;      // where the route enters and leaves it
    float cx = 0, cy = 0;      // its middle
    float tx = 0, ty = 1;      // the route's direction as it enters
    bool light = false;        // a traffic-light junction (else a give-way junction)
    bool ns = false;           // entered travelling north or south
};

struct Corner { float s, angle; };

struct Route {
    bool valid = false;
    std::vector<float> x, y, z, cum;   // the lane line, filleted; cumulative length
    std::vector<Corner> corners;       // the lane's turns (before filleting): where and how sharp
    std::vector<Gate> gates;
    int seg = 1;                       // the segment he was last matched to
    float s = 0, off = 0;              // his distance along it and off it
    float length = 0;
    int goal = -1;
    std::vector<float> dist;
    std::vector<int> next;
};
Route g_route;

// AUTO-DRIVE: lane cells blocked for good (a wreck, a car that never moves): node -> until when (s, Now()). The search
// passes round them (a lane change onto a parallel lane, else another way) until they expire.
std::unordered_map<int, double> g_blocked;
constexpr double kBlockSeconds = 180.0;
bool BlockedAvoid(size_t nodes, std::vector<uint8_t>* avoid, int keep) {
    const double now = Now();
    avoid->assign(nodes, 0);
    bool any = false;
    for (auto it = g_blocked.begin(); it != g_blocked.end();) {
        if (now > it->second) { it = g_blocked.erase(it); continue; }
        if (it->first != keep && static_cast<size_t>(it->first) < nodes) { (*avoid)[it->first] = 1; any = true; }
        ++it;
    }
    return any;
}

void PointAt(const Route& r, float s, float* x, float* y) {
    if (r.x.empty()) { *x = *y = 0; return; }
    if (s <= 0) { *x = r.x[0]; *y = r.y[0]; return; }
    if (s >= r.length) { *x = r.x.back(); *y = r.y.back(); return; }
    const size_t k = std::upper_bound(r.cum.begin(), r.cum.end(), s) - r.cum.begin();
    const size_t a = k - 1;
    const float L = r.cum[k] - r.cum[a], t = L > 1e-6f ? (s - r.cum[a]) / L : 0.0f;
    *x = r.x[a] + (r.x[k] - r.x[a]) * t;
    *y = r.y[a] + (r.y[k] - r.y[a]) * t;
}

// The nearest point of the line to (px, py) between s0 and s1: its s and the distance to it.
bool Project(const Route& r, float px, float py, float s0, float s1, float* sOut, float* dOut) {
    if (r.x.size() < 2) return false;
    size_t a = std::upper_bound(r.cum.begin(), r.cum.end(), (std::max)(0.0f, s0)) - r.cum.begin();
    a = a > 0 ? a - 1 : 0;
    float bd = 1e30f, bs = 0;
    for (size_t k = a + 1; k < r.x.size() && r.cum[k - 1] <= s1; ++k) {
        const float ax = r.x[k - 1], ay = r.y[k - 1], dx = r.x[k] - ax, dy = r.y[k] - ay, L2 = dx * dx + dy * dy;
        float t = L2 > 1e-9f ? ((px - ax) * dx + (py - ay) * dy) / L2 : 0.0f;
        t = (std::max)(0.0f, (std::min)(1.0f, t));
        const float d = std::hypot(ax + dx * t - px, ay + dy * t - py);
        if (d < bd) { bd = d; bs = r.cum[k - 1] + (r.cum[k] - r.cum[k - 1]) * t; }
    }
    if (bd > 1e29f) return false;
    *sOut = bs; *dOut = bd;
    return true;
}

// Marks the route's own lane cells from s0 to s1 blocked for kBlockSeconds.
int BlockRoute(const Level& L, float s0, float s1, const char* why) {
    const Route& r = g_route;
    int n = 0;
    for (float s = (std::max)(0.0f, s0); s <= s1 && s <= r.length; s += 0.4f) {
        float x, y; PointAt(r, s, &x, &y);
        const size_t k = (std::min)(r.z.size() - 1, static_cast<size_t>(std::upper_bound(r.cum.begin(), r.cum.end(), s) - r.cum.begin()));
        const int node = L.Snap(x, y, r.z[k], citymap::kCar, 0, false);
        if (node < 0 || node == r.goal) continue;
        if (!g_blocked.count(node)) ++n;
        g_blocked[node] = Now() + kBlockSeconds;
    }
    Log("autodrive: lane marked blocked for %.0f s (%s): %d cells, s %.1f-%.1f", kBlockSeconds, why, n, s0, s1);
    return n;
}

bool Inside(const citymap::Zone& z, float x, float y) { return x >= z.x && x < z.x + z.w && y >= z.y && y < z.y + z.h; }

// The route from (px, py, pz, heading) to the goal node over the graph; false when none.
bool BuildRoute(const Level& L, float px, float py, float pz, float heading, const char* why) {
    Route& r = g_route;
    int start = L.StartNode(px, py, pz, heading, citymap::kCar, r.dist);
    if (start < 0) { float hop = 0; start = L.NearestReaching(px, py, pz, r.dist, &hop); }
    // A start whose lane runs against his heading means a U-turn on the spot (backing round, blind). If a start a
    // few blocks ahead of him leads there for not much more (round the block), take that one instead.
    if (start >= 0) {
        const std::vector<int> p0 = L.Path(start, r.next);
        const float hx = std::sin(heading), hy = -std::cos(heading);
        auto firstDot = [&](const std::vector<int>& p) {
            const Node& a = L.Nodes()[p[0]];
            for (size_t k = 1; k < p.size() && k < 6; ++k) {
                const Node& b = L.Nodes()[p[k]];
                const float dx = b.x - a.x, dy = b.y - a.y, n = std::hypot(dx, dy);
                if (n >= 1.5f || k == 5 || k + 1 == p.size()) return n > 0 ? (dx * hx + dy * hy) / n : 1.0f;
            }
            return 1.0f;
        };
        if (p0.size() > 2 && firstDot(p0) < -0.3f) {
            int best = -1; float bestCost = r.dist[start] + 150.0f;   // turning round across traffic is the riskier way
            for (float ahead = 2.0f; ahead <= 6.0f; ahead += 2.0f) {
                const int s2 = L.StartNode(px + hx * ahead, py + hy * ahead, pz, heading, citymap::kCar, r.dist);
                if (s2 < 0 || s2 == start) continue;
                const std::vector<int> p2 = L.Path(s2, r.next);
                if (p2.size() < 2 || firstDot(p2) < 0.3f) continue;
                const Node& n2 = L.Nodes()[s2];
                if ((n2.x + 0.5f - px) * hx + (n2.y + 0.5f - py) * hy < 0.5f) continue;   // it must lie ahead of him
                const float c = r.dist[s2] + std::hypot(n2.x + 0.5f - px, n2.y + 0.5f - py);
                if (c < bestCost) { bestCost = c; best = s2; }
            }
            // (QA r131/2 Dec: most hits and hand-backs came from turning round across traffic) the lane he is on, or one
            // straight ahead, running his way: drive on along it and round, up to 400 blocks more, before any turn round
            if (best < 0) {
                static const float kAdx[4] = {-1, 1, 0, 0}, kAdy[4] = {0, 0, -1, 1};   // arrow bits W, E, N, S
                for (float ahead = 0.0f; ahead <= 6.0f && best < 0; ahead += 1.0f) {
                    const float qx = px + hx * ahead, qy = py + hy * ahead;
                    const int n2 = L.Snap(qx, qy, pz, citymap::kCar, 0, true);
                    if (n2 < 0 || r.dist[n2] > r.dist[start] + 400.0f || r.dist[n2] >= 1e29f) continue;
                    const Node& nd = L.Nodes()[n2];
                    if (std::fabs(nd.z + 1 - pz) > 0.9f) continue;
                    bool along = false;
                    for (int b2 = 0; b2 < 4; ++b2)
                        if ((nd.arrows & (1 << b2)) && kAdx[b2] * hx + kAdy[b2] * hy > 0.7f) along = true;
                    if (!along) continue;
                    const std::vector<int> p2 = L.Path(n2, r.next);
                    if (p2.size() >= 2 && firstDot(p2) < -0.1f) continue;
                    best = n2; bestCost = r.dist[n2];
                }
            }
            if (best >= 0) {
                Log("autodrive: the nearest start runs against him (cost %.0f): round the block instead (cost %.0f)", r.dist[start], bestCost);
                start = best;
            }
        }
    }
    if (start < 0) { r.valid = false; Log("autodrive: no route from %.1f,%.1f (%s)", px, py, why); return false; }
    const std::vector<int> path = L.Path(start, r.next);
    std::vector<float> lx, ly, lz;
    L.Polyline(path, false, citymap::kCar, &lx, &ly, &lz);
    if (lx.empty()) { r.valid = false; return false; }
    if (lx.size() == 1) { lx.push_back(lx[0] + 0.01f); ly.push_back(ly[0]); lz.push_back(lz[0]); }
    // the corners, from the unrounded lane line
    std::vector<float> lc(lx.size(), 0.0f);
    for (size_t k = 1; k < lx.size(); ++k) lc[k] = lc[k - 1] + std::hypot(lx[k] - lx[k - 1], ly[k] - ly[k - 1]);
    r.corners.clear();
    for (size_t k = 1; k + 1 < lx.size(); ++k) {
        const float a0 = std::atan2(lx[k] - lx[k - 1], ly[k] - ly[k - 1]), a1 = std::atan2(lx[k + 1] - lx[k], ly[k + 1] - ly[k]);
        const float da = std::fabs(Wrap(a1 - a0));
        if (da > 0.2f) r.corners.push_back({lc[k], da});
    }
    // rounded corners (radius 1 block), heights carried over from the nearest unrounded segment
    citymap::Fillet(lx, ly, 0.9f, 4, &r.x, &r.y);
    r.z.assign(r.x.size(), lz.empty() ? 0.0f : lz[0]);
    size_t seg = 1;
    for (size_t i = 0; i < r.x.size(); ++i) {
        float bd = 1e30f; size_t bk = seg;
        for (size_t k = (std::max<size_t>)(1, seg > 2 ? seg - 2 : 1); k < lx.size() && k < seg + 6; ++k) {
            const float ax = lx[k - 1], ay = ly[k - 1], dx = lx[k] - ax, dy = ly[k] - ay, L2 = dx * dx + dy * dy;
            float t = L2 > 1e-9f ? ((r.x[i] - ax) * dx + (r.y[i] - ay) * dy) / L2 : 0.0f;
            t = (std::max)(0.0f, (std::min)(1.0f, t));
            const float d = std::hypot(ax + dx * t - r.x[i], ay + dy * t - r.y[i]);
            if (d < bd) { bd = d; bk = k; r.z[i] = lz[k - 1] + (lz[k] - lz[k - 1]) * t; }
        }
        seg = bk;
    }
    r.cum.assign(r.x.size(), 0.0f);
    for (size_t k = 1; k < r.x.size(); ++k) r.cum[k] = r.cum[k - 1] + std::hypot(r.x[k] - r.x[k - 1], r.y[k] - r.y[k - 1]);
    r.length = r.cum.back();
    // the corners' s on the rounded line (close enough: the fillet shortens each corner by a fraction of a block)
    for (Corner& c : r.corners) c.s = (std::min)(c.s, r.length);
    // gates: give-way junctions (a cell with lane arrows on both axes, or where the route turns) and lit junctions
    r.gates.clear();
    const std::vector<Node>& nodes = L.Nodes();
    auto junctionCell = [&](size_t i) {
        const Node& n = nodes[path[i]];
        const bool both = (n.arrows & 3) && (n.arrows & 12);
        return both;
    };
    float lastS = -1.0f;
    for (size_t i = 0; i < path.size(); ++i) {
        if (!junctionCell(i)) continue;
        size_t j = i;
        while (j + 1 < path.size() && junctionCell(j + 1)) ++j;
        float sa = 0, sb = 0, da = 0, db = 0;
        const Node& na = nodes[path[i]];
        const Node& nb = nodes[path[j]];
        if (Project(r, na.x + 0.5f, na.y + 0.5f, lastS, lastS + 60.0f + (j - i), &sa, &da) &&
            Project(r, nb.x + 0.5f, nb.y + 0.5f, sa, sa + 4.0f + (j - i) * 1.5f, &sb, &db) && sa > 0.5f) {
            Gate g;
            g.s0 = (std::max)(0.0f, sa - 0.5f);
            g.s1 = sb + 0.5f;
            float mx = 0, my = 0;
            for (size_t k = i; k <= j; ++k) { mx += nodes[path[k]].x + 0.5f; my += nodes[path[k]].y + 0.5f; }
            g.cx = mx / (j - i + 1); g.cy = my / (j - i + 1);
            float ax, ay, bx, by;
            PointAt(r, g.s0 - 0.5f, &ax, &ay); PointAt(r, g.s0 + 0.2f, &bx, &by);
            const float n = (std::max)(1e-4f, std::hypot(bx - ax, by - ay));
            g.tx = (bx - ax) / n; g.ty = (by - ay) / n;
            g.ns = std::fabs(g.ty) > std::fabs(g.tx);
            r.gates.push_back(g);
            lastS = sb;
        }
        i = j;
    }
    // traffic-light zones the route passes through: the junctions with lights
    for (const citymap::Zone& z : L.Zones()) {
        if (z.type != kZoneTrafficLight) continue;
        for (float s = 0.5f; s < r.length; s += 0.25f) {
            float x, y; PointAt(r, s, &x, &y);
            if (!Inside(z, x, y)) continue;
            float s1 = s;
            for (; s1 < r.length; s1 += 0.25f) { float qx, qy; PointAt(r, s1, &qx, &qy); if (!Inside(z, qx, qy)) break; }
            bool merged = false;
            for (Gate& g : r.gates) if (g.s0 < s1 && g.s1 > s - 0.5f) {
                g.light = true; g.s0 = (std::max)(0.0f, s - 0.4f); g.s1 = (std::max)(g.s1, s1);
                g.cx = z.x + z.w * 0.5f; g.cy = z.y + z.h * 0.5f; merged = true;
            }
            if (!merged) {
                Gate g;
                g.light = true; g.s0 = (std::max)(0.0f, s - 0.4f); g.s1 = s1; g.cx = z.x + z.w * 0.5f; g.cy = z.y + z.h * 0.5f;
                float ax, ay, bx, by;
                PointAt(r, s - 0.6f, &ax, &ay); PointAt(r, s + 0.2f, &bx, &by);
                const float n = (std::max)(1e-4f, std::hypot(bx - ax, by - ay));
                g.tx = (bx - ax) / n; g.ty = (by - ay) / n;
                r.gates.push_back(g);
            }
            for (Gate& g : r.gates) if (g.light) { g.ns = std::fabs(g.ty) > std::fabs(g.tx); }
            s = s1;
        }
    }
    std::sort(r.gates.begin(), r.gates.end(), [](const Gate& a, const Gate& b) { return a.s0 < b.s0; });
    r.seg = 1; r.s = 0; r.off = 0;
    r.valid = true;
    int lights = 0;
    for (const Gate& g : r.gates) lights += g.light;
    Log("autodrive: goal lane %.1f,%.1f", L.Nodes()[r.goal].x + 0.5f, L.Nodes()[r.goal].y + 0.5f);
    Log("autodrive: route (%s) from %.1f,%.1f,%.1f: %zu nodes, %.1f blocks, %zu corners, %zu junctions (%d with lights)", why, px, py, pz,
        path.size(), r.length, r.corners.size(), r.gates.size(), lights);
    std::string pts;
    for (size_t k = 0; k < lx.size() && k < 60; ++k) { char c[32]; snprintf(c, sizeof c, "%s%.1f,%.1f", k ? " " : "", lx[k], ly[k]); pts += c; }
    Log("autodrive: route lane %s", pts.c_str());
    return true;
}

// He is matched to the line a little behind to well ahead of where he was (a route that comes back near
// itself never jumps ahead), heights apart by more than a level count as far.
void TrackRoute(float px, float py, float pz) {
    Route& r = g_route;
    const int n = static_cast<int>(r.x.size());
    if (n < 2) return;
    const int k0 = (std::max)(1, r.seg - 3), k1 = (std::min)(n - 1, r.seg + 30);
    float bd = 1e30f, bt = 0; int bk = r.seg;
    for (int k = k0; k <= k1; ++k) {
        const float ax = r.x[k - 1], ay = r.y[k - 1], dx = r.x[k] - ax, dy = r.y[k] - ay, L2 = dx * dx + dy * dy;
        float t = L2 > 1e-9f ? ((px - ax) * dx + (py - ay) * dy) / L2 : 0.0f;
        t = (std::max)(0.0f, (std::min)(1.0f, t));
        const float h = r.z[k - 1] + (r.z[k] - r.z[k - 1]) * t;
        const float d = std::hypot(ax + dx * t - px, ay + dy * t - py) + (std::fabs(h - pz) > 1.5f ? 10.0f : 0.0f);
        if (d < bd) { bd = d; bk = k; bt = t; }
    }
    r.seg = bk;
    r.s = r.cum[bk - 1] + (r.cum[bk] - r.cum[bk - 1]) * bt;
    r.off = bd;
}

// ---- the drive --------------------------------------------------------------------------

enum Key : unsigned { kUp = 1, kDown = 2, kLeft = 4, kRight = 8, kSpace = 16 };

struct Drive {
    bool active = false;
    float destX = 0, destY = 0;
    const char* source = "";
    double t0 = 0, lastFrame = 0;
    // the car
    const void* car = nullptr;
    float x = 0, y = 0, z = 0, heading = 0, vx = 0, vy = 0, vf = 0, yawRate = 0;
    bool haveLast = false;
    float lx = 0, ly = 0, lheading = 0;
    double lt = 0;
    float travelled = 0;
    // control
    float steerAcc = 0;
    unsigned keys = 0;
    unsigned physAtStart = 0;
    // progress, recovery
    float anchorX = 0, anchorY = 0;
    double anchorT = 0;
    double reverseUntil = 0;
    int reverseSteer = 0;
    double forwardTurnUntil = 0;
    double awaySince = -1;
    float offAtPlan = 0;
    bool blockerCrossing = false;
    float blockerSpeed = 0;
    double carHoldSince = -1;
    float lastAlpha = 0;
    double reverseRefusedAt = -10;
    int recoveries = 0;              // failed recoveries (stuck, deadlock) near recoverX/Y
    float recoverX = -99, recoverY = -99;
    float progressX = 0, progressY = 0;
    double progressT = 0, boxedSince = -1;
    int hitsOurs = 0;
    bool wallAhead = false;
    double wallSince = -1;
    bool offSurfaceTurn = false;
    int forceSteer = 0;
    double forceSteerUntil = 0;
    bool manoeuvre = false;
    int laneGoal = -1;
    float laneGoalX = -1, laneGoalY = -1;
    double mergeSince = -1, mergeLastAt = -10, exitSwitchAt = -100;
    float exitSwitchX = -99, exitSwitchY = -99;
    char closeWhat[128] = {};
    float passX = 0, passY = 0;
    double passUntil = 0;          // turning round, backing, a hard lock or off the line at a walk
    float blockerS = 0;              // where along the route the car that holds him stands
    bool blockAfterReverse = false;  // the lane ahead is to be marked blocked before the next route
    float lastStuckX = -99, lastStuckY = -99;
    // BADAS policy (the orchestrator's, 1 Dec): what the model says and what the rules see
    bool badasAlert = false;         // a fresh alert (or the devtools stand-in)
    bool badasCaution = false;       // alert or risk_smoothed >= 0.5: ease off, cap the speed
    float badasRisk = 0;
    bool obstacle = false;           // the rules' own check: a car or a person in the path within the stopping distance
    float obstacleGap = 0;
    const char* obstacleKind = "";
    const char* badasDecision = "none";
    double brakeSince = -1, cautionUntil = 0;   // the decisions' hysteresis (the model's 8 Hz outputs flicker)
    double reverseStart = 0;
    bool uturnReverse = false;
    int stuckRun = 0;
    double offSince = -1, lastPlan = 0, lastGoalCheck = 0;
    // holds
    const char* hold = "";
    const char* lastHold = "";
    const char* pendingHold = "";
    double pendingSince = 0;
    double holdSince = 0;
    double yieldSince = -1, yieldIgnoreUntil = 0;
    int yieldGateIdx = -1;
    // BADAS
    bool badasBraking = false;
    double badasLastFresh = -10;
    uint32_t badasSeq = 0;
    double badasSimUntil = 0;
    // stats
    int lastDamage = -1;
    double lastHitAt = -10;
    float movingSum = 0;
    int movingN = 0;
    double arrivedAt = -1;
    double lastStatus = 0;
    int frames = 0;
    float speedSum = 0;
    int speedN = 0;
};
Drive g_d;
AutoDriveState g_state;
std::vector<Other> g_others;

// devtools
float g_devDestX = 0, g_devDestY = 0;
bool g_devDestSet = false, g_devEngage = false, g_devDisengage = false;
float g_devBlockAhead = 0;

void PollDevtools() {
    static unsigned polls = 0;
    const char* ini = IniPath();
    if (!ini || !ini[0] || (polls++ % 15u) != 0) return;
    static char lastDest[64] = "\x01", lastOn[16] = "\x01", lastSim[16] = "\x01", lastBlock[16] = "\x01";
    char b[64] = {};
    GetPrivateProfileStringA("devtools", "auto_drive_dest", "", b, sizeof b, ini);
    if (strcmp(b, lastDest) != 0) {
        const bool first = lastDest[0] == '\x01';
        strncpy(lastDest, b, sizeof lastDest - 1);
        float x, y;
        if (!first && sscanf(b, "%f,%f", &x, &y) == 2) {
            Log("devtools: auto_drive_dest %s", b);
            g_devDestX = x; g_devDestY = y; g_devDestSet = true; g_devEngage = true;
        }
    }
    GetPrivateProfileStringA("devtools", "auto_drive", "", b, sizeof b, ini);
    if (strcmp(b, lastOn) != 0) {
        const bool first = lastOn[0] == '\x01';
        strncpy(lastOn, b, sizeof lastOn - 1);
        if (!first && b[0] == '1') { Log("devtools: auto_drive 1"); g_devEngage = true; }
        if (!first && b[0] == '0') { Log("devtools: auto_drive 0"); g_devDisengage = true; }
    }
    // auto_drive_badas_sim=<seconds>: a stand-in BADAS alert for that long (tests the brake override without the model)
    GetPrivateProfileStringA("devtools", "auto_drive_badas_sim", "", b, sizeof b, ini);
    if (strcmp(b, lastSim) != 0) {
        const bool first = lastSim[0] == '\x01';
        strncpy(lastSim, b, sizeof lastSim - 1);
        if (!first && atof(b) > 0) { g_d.badasSimUntil = Now() + atof(b); Log("devtools: auto_drive_badas_sim %s s", b); }
    }
    // auto_drive_block_ahead=<blocks>: the route's lane that far ahead marked blocked (as for a car that never moves) and
    // a new route at once: tests the way round
    GetPrivateProfileStringA("devtools", "auto_drive_block_ahead", "", b, sizeof b, ini);
    if (strcmp(b, lastBlock) != 0) {
        const bool first = lastBlock[0] == '\x01';
        strncpy(lastBlock, b, sizeof lastBlock - 1);
        if (!first && atof(b) > 0) { g_devBlockAhead = static_cast<float>(atof(b)); Log("devtools: auto_drive_block_ahead %s", b); }
    }
}

void Release() {
    ViewSetAutoDriveKeys(false, 0);
    g_d.keys = 0;
}

void Summary(const char* how) {
    const double t = Now() - g_d.t0;
    const float avg = g_d.speedN ? g_d.speedSum / g_d.speedN : 0.0f;
    const float mov = g_d.movingN ? g_d.movingSum / g_d.movingN : 0.0f;
    Log("autodrive: summary %s: %.1f s, travelled %.1f blocks (%.0f m), average speed %.2f blocks/s (%.1f km/h; %.1f km/h while moving), route %.1f blocks, "
        "hits %d (%d while moving), stuck %d, replans %d, BADAS brakes %d, at %.1f,%.1f, %.1f blocks from the destination",
        how, t, g_d.travelled, g_d.travelled * g_cfg.metres, avg, avg * g_cfg.metres * 3.6f, mov * g_cfg.metres * 3.6f, g_route.length, g_state.hits, g_d.hitsOurs, g_state.stuckEvents,
        g_state.replans, g_state.badasInterventions, g_d.x, g_d.y, std::hypot(g_d.x - g_d.destX, g_d.y - g_d.destY));
}

// QA r131: a sane give-up. Stopped, the keys handed back, the reason on the HUD (mode HandedBack, the reason as
// the hold) for a few seconds: boxed in (recoveries that get nowhere, or blocked in front and behind), no progress,
// under attack while holding for a person.
const char* g_handBackReason = "";
double g_handBackAt = -10;
void HandBack(const char* why) {
    if (!g_d.active) return;
    Summary(why);
    Log("autodrive: handed back to the player (%s)", why);
    g_d.active = false;
    g_handBackReason = why;
    g_handBackAt = Now();
    g_state.mode = AutoDriveMode::HandedBack;
    g_state.hold = why;
    Release();
}

void Disengage(const char* why) {
    if (!g_d.active) return;
    Summary(why);
    Log("autodrive: off (%s)", why);
    g_d.active = false;
    g_state.mode = AutoDriveMode::Off;
    g_state.hold = "";
    Release();
}

// The destination on a lane (QA r131: arrivals in a yard, a bay or a raised forecourt left the next start boxed in):
// the road cells near the asked point that carry lane arrows on one axis only (not a junction, not a car park), in
// the main network; of the nearest few, one per direction of travel, the one his route reaches cheapest (so the
// side of the road he arrives on needs no turn round where either side would do). Falls back to the plain snap.
int SnapLane(const Level& L, float dx, float dy, float px, float py, float pz, float heading) {
    struct Cand { int node; float d; };
    std::vector<Cand> cands;
    for (int R = 2; R <= 16 && cands.size() < 2; R *= 2) {
        cands.clear();
        for (int y = static_cast<int>(dy) - R; y <= static_cast<int>(dy) + R; ++y)
            for (int x = static_cast<int>(dx) - R; x <= static_cast<int>(dx) + R; ++x) {
                const int n = L.Snap(x + 0.5f, y + 0.5f, -1.0f, citymap::kCar, 0, true);
                if (n < 0) continue;
                const Node& nd = L.Nodes()[n];
                if (nd.x != x || nd.y != y) continue;
                const int a = nd.arrows & 15;
                if (!a || ((a & 3) && (a & 12))) continue;   // no arrows (a yard, a car park) or a junction
                cands.push_back({n, std::hypot(x + 0.5f - dx, y + 0.5f - dy)});
            }
    }
    if (cands.empty()) return L.Snap(dx, dy, -1.0f, citymap::kCar, 40, true);
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.d < b.d; });
    std::vector<Cand> pick;
    for (const Cand& c : cands) {   // the nearest of each direction of travel, within 3 blocks of the nearest
        if (c.d > cands[0].d + 3.0f || pick.size() >= 3) break;
        const int a = L.Nodes()[c.node].arrows & 15;
        bool dup = false;
        for (const Cand& q : pick) dup |= (L.Nodes()[q.node].arrows & 15) == a;
        if (!dup) pick.push_back(c);
    }
    int best = pick[0].node;
    float bc = 1e30f;
    std::vector<float> dist; std::vector<int> next;
    for (const Cand& c : pick) {
        L.CostTo(c.node, citymap::kCar, &dist, &next);
        const int st = L.StartNode(px, py, pz, heading, citymap::kCar, dist);
        if (st < 0) continue;
        const float cost = dist[st] + 2.0f * c.d;
        if (cost < bc) { bc = cost; best = c.node; }
    }
    const Node& b = L.Nodes()[best];
    Log("autodrive: destination %.1f,%.1f on the lane at %d,%d (arrows %x, %zu candidates)", dx, dy, b.x, b.y, b.arrows & 15, pick.size());
    return best;
}

bool PlanFromHere(const char* why) {
    const Level* L = CityMapLevel();
    if (!L) return false;
    Route& r = g_route;
    if (g_d.laneGoal < 0 || g_d.laneGoalX != g_d.destX || g_d.laneGoalY != g_d.destY) {
        g_d.laneGoal = SnapLane(*L, g_d.destX, g_d.destY, g_d.x, g_d.y, g_d.z, g_d.heading);
        g_d.laneGoalX = g_d.destX; g_d.laneGoalY = g_d.destY;
    }
    const int goal = g_d.laneGoal;
    if (goal < 0) { Log("autodrive: no road near the destination %.1f,%.1f", g_d.destX, g_d.destY); r.valid = false; return false; }
    static size_t lastBlocked = static_cast<size_t>(-1);
    std::vector<uint8_t> avoid;
    const bool anyBlocked = BlockedAvoid(L->Nodes().size(), &avoid, goal);
    if (goal != r.goal || r.dist.empty() || anyBlocked || lastBlocked != 0) {
        r.goal = goal;
        L->CostTo(goal, citymap::kCar, &r.dist, &r.next, anyBlocked ? &avoid : nullptr);
        lastBlocked = anyBlocked ? g_blocked.size() : 0;
    }
    bool ok = BuildRoute(*L, g_d.x, g_d.y, g_d.z, g_d.heading, why);
    if (!ok && anyBlocked) {   // nothing round the blocked lane: through it after all
        Log("autodrive: no way round the blocked lane: the route goes through it");
        L->CostTo(goal, citymap::kCar, &r.dist, &r.next);
        lastBlocked = 0;
        ok = BuildRoute(*L, g_d.x, g_d.y, g_d.z, g_d.heading, why);
    }
    if (ok) { ++g_state.replans; ++g_state.serial; TrackRoute(g_d.x, g_d.y, g_d.z); g_d.offAtPlan = r.off; }
    g_d.lastPlan = Now();
    return ok;
}

double g_atWheelSince = -1;     // since when he has sat at the wheel of this car (an entry is still going on before)
const void* g_atWheelCar = nullptr;
const char* g_pendingVia = nullptr;   // a start asked for while he was still getting in
double g_pendingAt = 0;

void Engage(const char* via) {
    const PlayerState& p = ViewPlayer();
    if (!p.valid || !p.inVehicle || !p.vehicle || p.train) { Log("autodrive: not engaged (%s): not at the wheel of a car", via); return; }
    if (g_atWheelSince < 0 || Now() - g_atWheelSince < 1.5) {   // the door is still busy: start once he is seated
        if (!g_pendingVia) Log("autodrive: start (%s) waits until he is seated", via);
        g_pendingVia = via; g_pendingAt = Now();
        return;
    }
    g_pendingVia = nullptr;
    if (!CityMapLevel()) { Log("autodrive: not engaged (%s): no road graph ([citymap] enabled=0, or the level is not ready)", via); return; }
    float dx = 0, dy = 0;
    const char* src = nullptr;
    if (g_devDestSet) { dx = g_devDestX; dy = g_devDestY; src = "devtools"; g_devDestSet = false; }
    else if (CityMapWaypoint(&dx, &dy)) src = "map";
    else if (ObjectiveTarget(p.x, p.y, &dx, &dy)) src = "objective";
    if (!src) { Log("autodrive: not engaged (%s): no destination (no map waypoint, no mission target)", via); return; }
    g_d = Drive();
    g_d.active = true;
    g_d.destX = dx; g_d.destY = dy; g_d.source = src;
    g_d.t0 = Now();
    g_d.holdSince = g_d.t0;
    g_d.x = p.x; g_d.y = p.y; g_d.z = p.z;
    g_d.heading = p.facingKnown ? std::atan2(p.dirX, -p.dirY) : 0.0f;
    g_d.car = p.vehicle;
    g_d.anchorX = p.x; g_d.anchorY = p.y; g_d.anchorT = g_d.t0;
    g_d.physAtStart = ViewPhysicalArrows();
    g_d.lastDamage = OwnDamage(p.vehicle);
    const uint32_t serial = g_state.serial;
    g_state = AutoDriveState();
    g_state.serial = serial;
    g_state.destX = dx; g_state.destY = dy; g_state.destSource = src;
    g_state.metresPerBlock = g_cfg.metres;
    g_state.cruiseMps = g_cfg.cruise * g_cfg.metres;
    g_route = Route();
    Log("autodrive: on (%s) to %.1f,%.1f (%s) from %.1f,%.1f,%.1f", via, dx, dy, src, p.x, p.y, p.z);
    if (!PlanFromHere("start")) { Log("autodrive: no route to %.1f,%.1f", dx, dy); g_d.active = false; Release(); return; }
    g_state.replans = 0;
    g_state.mode = AutoDriveMode::Driving;
}

// The speed allowed at distance `gap` ahead of a stop point, braking at `decel`, ending at `vEnd`.
float StopSpeed(float gap, float vEnd, float decel) { return std::sqrt(vEnd * vEnd + 2.0f * decel * (std::max)(0.0f, gap)); }

// The car's own things: where, which way, how fast.
void Sense(const PlayerState& p, double now, float dt) {
    Drive& d = g_d;
    d.x = p.x; d.y = p.y; d.z = p.z;
    if (p.facingKnown) d.heading = std::atan2(p.dirX, -p.dirY);
    if (d.haveLast && now - d.lt > 1e-3) {
        const float ddt = static_cast<float>(now - d.lt);
        const float ix = (d.x - d.lx) / ddt, iy = (d.y - d.ly) / ddt;
        if (std::fabs(ix) < 40 && std::fabs(iy) < 40) {
            const float k = (std::min)(1.0f, ddt / 0.12f);
            d.vx += (ix - d.vx) * k; d.vy += (iy - d.vy) * k;
            const float ir = Wrap(d.heading - d.lheading) / ddt;
            d.yawRate += (ir - d.yawRate) * (std::min)(1.0f, ddt / 0.1f);
            d.travelled += std::hypot(d.x - d.lx, d.y - d.ly);
        }
    }
    d.lx = d.x; d.ly = d.y; d.lheading = d.heading; d.lt = now; d.haveLast = true;
    const float hx = std::sin(d.heading), hy = -std::cos(d.heading);
    d.vf = d.vx * hx + d.vy * hy;
    (void)dt;
}

// ---- footprints (QA r131: no contact caused by Auto Drive itself) ------------------------------------------------
// Oriented boxes in the game's frame (blocks): centre, unit axis along (u) and half extents along u / across it.
struct Box { float cx, cy, ux, uy, hl, hw; };
bool Overlap(const Box& a, const Box& b) {
    const float ax[2][2] = {{a.ux, a.uy}, {-a.uy, a.ux}}, bx[2][2] = {{b.ux, b.uy}, {-b.uy, b.ux}};
    const float dx = b.cx - a.cx, dy = b.cy - a.cy;
    for (int k = 0; k < 4; ++k) {
        const float* n = k < 2 ? ax[k] : bx[k - 2];
        const float ra = a.hl * std::fabs(ax[0][0] * n[0] + ax[0][1] * n[1]) + a.hw * std::fabs(ax[1][0] * n[0] + ax[1][1] * n[1]);
        const float rb = b.hl * std::fabs(bx[0][0] * n[0] + bx[0][1] * n[1]) + b.hw * std::fabs(bx[1][0] * n[0] + bx[1][1] * n[1]);
        if (std::fabs(dx * n[0] + dy * n[1]) > ra + rb) return false;
    }
    return true;
}
// The boxes' separation along the best separating axis (< 0: overlapping by that much).
float Separation(const Box& a, const Box& b) {
    const float ax[2][2] = {{a.ux, a.uy}, {-a.uy, a.ux}}, bx[2][2] = {{b.ux, b.uy}, {-b.uy, b.ux}};
    const float dx = b.cx - a.cx, dy = b.cy - a.cy;
    float best = -1e9f;
    for (int k = 0; k < 4; ++k) {
        const float* n = k < 2 ? ax[k] : bx[k - 2];
        const float ra = a.hl * std::fabs(ax[0][0] * n[0] + ax[0][1] * n[1]) + a.hw * std::fabs(ax[1][0] * n[0] + ax[1][1] * n[1]);
        const float rb = b.hl * std::fabs(bx[0][0] * n[0] + bx[0][1] * n[1]) + b.hw * std::fabs(bx[1][0] * n[0] + bx[1][1] * n[1]);
        best = (std::max)(best, std::fabs(dx * n[0] + dy * n[1]) - (ra + rb));
    }
    return best;
}
constexpr float kOwnHalfLen = 0.58f, kOwnHalfWid = 0.30f;     // a GTA2 car: about a block long, half a block wide
constexpr float kCarHalfLen = 0.62f, kCarHalfWid = 0.30f;     // the others' (unknown model)
constexpr float kPedHalf = 0.22f;
Box OtherBox(const Other& o) {
    if (o.ped) return {o.x, o.y, 1.0f, 0.0f, kPedHalf, kPedHalf};
    const float n = std::hypot(o.hx, o.hy);
    return {o.x, o.y, n > 1e-3f ? o.hx / n : 0.0f, n > 1e-3f ? o.hy / n : 1.0f, kCarHalfLen, kCarHalfWid};
}
// The space the car sweeps moving `ext` blocks forward (> 0) or back (< 0), `swing` blocks wider each side (a turning
// car's ends swing out). The nearest thing in it, or nullptr.
const Other* InSweep(float ext, float swing, bool pedsOnly = false) {
    const Drive& d = g_d;
    const float hx = std::sin(d.heading), hy = -std::cos(d.heading);
    const Box me = {d.x + hx * ext * 0.5f, d.y + hy * ext * 0.5f, hx, hy, kOwnHalfLen + std::fabs(ext) * 0.5f, kOwnHalfWid + swing};
    const Other* best = nullptr;
    float bd = 1e9f;
    for (const Other& o : g_others) {
        if (std::fabs(o.z - d.z) > 0.9f || (pedsOnly && !o.ped)) continue;
        const float dd = std::hypot(o.x - d.x, o.y - d.y);
        if (dd > std::fabs(ext) + 2.5f || dd < 0.05f) continue;
        if (o.ped && dd < 0.45f) continue;   // himself at the door, someone getting out of his car
        if (Overlap(me, OtherBox(o)) && dd < bd) { bd = dd; best = &o; }
    }
    return best;
}

// Does the car's box, driven `dist` blocks (< 0: backing) on an arc with the wheel at `steer` (-1 left, 0 straight,
// 1 right; GTA2's full lock turns about a 1.5-block radius), touch `o` (its box grown by `margin`)? The poses every
// 0.15 block. (QA r131: a straight sweep missed the nose or the tail swinging into a car beside him.)
bool ArcHits(const Other& o, float dist, int steer, float margin, bool centre = true) {
    const Drive& d = g_d;
    const Box tight = OtherBox(o);
    Box ob = tight;
    ob.hl += margin; ob.hw += margin;
    const Box here = {d.x, d.y, std::sin(d.heading), -std::cos(d.heading), kOwnHalfLen, kOwnHalfWid};
    // already inside the margin where he stands (parked tight beside him): a pose inside it counts only if it comes
    // closer (the nose swinging into a car parked at his front corner while backing: ad_f_wil_night)
    const bool touching = Overlap(here, ob);
    const float sep0 = Separation(here, tight);
    const float d0 = std::hypot(o.x - d.x, o.y - d.y);
    float x = d.x, y = d.y, th = d.heading;
    const int n = (std::max)(1, static_cast<int>(std::ceil(std::fabs(dist) / 0.15f)));
    const float ds = dist / n;
    for (int k = 1; k <= n; ++k) {
        x += std::sin(th) * ds; y -= std::cos(th) * ds;
        th += ds / 1.5f * static_cast<float>(steer);
        const Box me = {x, y, std::sin(th), -std::cos(th), kOwnHalfLen, kOwnHalfWid};
        if (Overlap(me, ob) && (!touching || Separation(me, tight) < sep0 - 0.01f)) return true;   // (closer box to box)
        // manoeuvring (a turn round, backing, a hard lock): centre to centre as well, whatever the boxes say (the
        // others' headings and sizes are guesses: r131 replays still touched with the boxes alone), only coming closer
        if (g_d.manoeuvre && centre) {
            const float need = o.ped ? 0.55f : 1.3f, dn = std::hypot(o.x - x, o.y - y);   // (a person is small: his box does most)
            if (dn < need && dn < d0 - 0.02f) return true;
        }
    }
    return false;
}
const Other* ArcBlocked(float dist, int steer, float margin) {
    const Drive& d = g_d;
    const Other* best = nullptr;
    float bd = 1e9f;
    for (const Other& o : g_others) {
        if (std::fabs(o.z - d.z) > 0.9f) continue;
        const float dd = std::hypot(o.x - d.x, o.y - d.y);
        if (dd > std::fabs(dist) + 2.5f || dd < 0.05f || (o.ped && dd < 0.45f)) continue;
        bool hit = ArcHits(o, dist, steer, margin);
        for (float t = 0.5f; !hit && !o.ped && o.speed > 0.3f && t <= 1.51f; t += 0.5f) {   // a moving one where it will be
            Other f = o; f.x += o.vx * t; f.y += o.vy * t;                                    // (ad_k_ste: backed into a passing car)
            hit = ArcHits(f, dist, steer, margin);
        }
        if (dd < bd && hit) { bd = dd; best = &o; }
    }
    return best;
}

// He stands where the map has no road or pavement on his level.
bool OffSurface() {
    const Level* L = CityMapLevel();
    if (!L) return false;
    const Drive& d = g_d;
    auto level = [&](int n) { return n >= 0 && std::fabs(L->Nodes()[n].z + 1 - d.z) < 0.9f; };
    return !level(L->Snap(d.x, d.y, d.z, citymap::kCar, 0, false)) && !level(L->Snap(d.x, d.y, d.z, citymap::kWalk, 0, false));
}

// No surface a car or a person can stand on (a building, the water) under the leading corners of the car's box
// driven `dist` blocks (< 0: backing) on the arc of `steer` (as ArcHits).
const char* WallOnArc(float dist, int steer) {
    const Level* L = CityMapLevel();
    if (!L) return nullptr;
    const Drive& d = g_d;
    auto level = [&](int n) { return n >= 0 && std::fabs(L->Nodes()[n].z + 1 - d.z) < 0.9f; };   // not a roof over him
    auto ground = [&](float x, float y) {
        return level(L->Snap(x, y, d.z, citymap::kCar, 0, false)) || level(L->Snap(x, y, d.z, citymap::kWalk, 0, false));
    };
    // standing somewhere the map's surfaces do not describe (a raised yard, a ramp's edge: 154.5,93.4 in Downtown),
    // the cells say nothing useful: no wall check (the car would stand held for good)
    if (!ground(d.x, d.y)) return nullptr;
    float x = d.x, y = d.y, th = d.heading;
    const int n = (std::max)(1, static_cast<int>(std::ceil(std::fabs(dist) / 0.2f)));
    const float ds = dist / n, lead = dist > 0 ? kOwnHalfLen + 0.2f : -(kOwnHalfLen + 0.2f);   // (a cell test: a little ahead of the bumper)
    for (int k = 1; k <= n; ++k) {
        x += std::sin(th) * ds; y -= std::cos(th) * ds;
        th += ds / 1.5f * static_cast<float>(steer);
        const float hx = std::sin(th), hy = -std::cos(th), px = -hy, py = hx;
        for (float side = -kOwnHalfWid; side <= kOwnHalfWid + 0.01f; side += kOwnHalfWid)
            if (!ground(x + hx * lead + px * side, y + hy * lead + py * side)) return "a wall";
    }
    return nullptr;
}

// The hold as logged: a change is written once it has lasted 0.3 s (two limits trading places frame by frame
// at a queue under a light would otherwise fill the log).
void SetHold(const char* why, double now) {
    g_d.hold = why;
    if (strcmp(why, g_d.pendingHold) != 0) { g_d.pendingHold = why; g_d.pendingSince = now; }
    if (strcmp(why, g_d.lastHold) != 0 && now - g_d.pendingSince >= 0.3) {
        Log("autodrive: hold %s -> %s at %.1f,%.1f (%.2f blocks/s, %.1f s)", g_d.lastHold[0] ? g_d.lastHold : "none", why[0] ? why : "none", g_d.x,
            g_d.y, g_d.vf, g_d.pendingSince - g_d.holdSince);
        g_d.lastHold = why;
        g_d.holdSince = g_d.pendingSince;
    }
}

// The speed plan: the lowest of every limit, and what set it.
float PlanSpeed(double now) {
    Drive& d = g_d;
    Route& r = g_route;
    const float v = (std::max)(0.0f, d.vf);
    float vt = g_cfg.cruise;
    const char* why = "";
    auto limit = [&](float lim, const char* w) { if (lim < vt) { vt = lim; why = w; } };
    // corners ahead
    const float horizon = v * v / (2.0f * g_cfg.decel) + 4.0f;
    for (const Corner& c : r.corners) {
        if (c.s < r.s - 0.6f) continue;
        if (c.s > r.s + horizon) break;
        const float sharp = (std::min)(1.0f, c.angle / (kPi * 0.5f));
        const float vc = g_cfg.cruise - (g_cfg.cruise - g_cfg.turn) * sharp;
        limit(StopSpeed(c.s - r.s - 0.7f, vc, g_cfg.decel), "corner");
    }
    // the destination
    const float left = r.length - r.s;
    limit(StopSpeed(left - 0.6f, 0.0f, g_cfg.decel * 0.8f), "destination");
    // cars and people in the lane ahead
    const float hx = std::sin(d.heading), hy = -std::cos(d.heading);
    d.blockerCrossing = false; d.blockerSpeed = 9.0f;
    d.obstacle = false; d.obstacleGap = 99.0f; d.obstacleKind = "";
    const float stopDist = v * v / (2.0f * g_cfg.decel) + 1.0f;   // blocks: braking from here, and a block to spare
    if (!d.wallAhead) d.wallSince = -1;
    d.wallAhead = false;
    d.manoeuvre = now < d.reverseUntil || std::fabs(d.lastAlpha) > 0.6f || (r.off > 1.0f && v < 1.5f);
    for (const Other& o : g_others) {
        if (std::fabs(o.z - d.z) > 0.9f) continue;
        const float rx = o.x - d.x, ry = o.y - d.y;
        const float dd = std::hypot(rx, ry);
        if (dd > 12.0f) continue;
        if (rx * hx + ry * hy < -0.3f && dd > 0.9f) continue;   // behind him
        float so, off;
        if (!Project(r, o.x, o.y, r.s - 0.2f, r.s + 12.0f, &so, &off)) continue;
        if (o.ped && dd < 0.55f) continue;   // at his own car: himself at the door, or someone getting out
        const float halfWidth = o.ped ? 0.62f : 0.68f;
        if (o.ped && off > halfWidth && o.speed > 0.3f) {
            // a person walking towards the lane: where he will be in 0.8 s counts too (stepping off the kerb)
            float s2, off2;
            if (Project(r, o.x + o.vx * 0.8f, o.y + o.vy * 0.8f, r.s - 0.2f, r.s + 12.0f, &s2, &off2) && off2 < off && off2 <= halfWidth) { so = s2; off = off2; }
        }
        if (off > halfWidth || so < r.s - 0.2f) continue;
        {   // the rules' own obstacle check for the BADAS policy: in the path within the stopping distance
            const float gapNow = so - r.s - (o.ped ? 0.75f : 1.15f);
            if (gapNow < stopDist && gapNow < d.obstacleGap) { d.obstacle = true; d.obstacleGap = gapNow; d.obstacleKind = o.ped ? "person" : "car"; }
        }
        // the route's direction there, for the other's speed along it
        float ax, ay, bx, by;
        PointAt(r, so - 0.2f, &ax, &ay); PointAt(r, so + 0.2f, &bx, &by);
        const float tn = (std::max)(1e-4f, std::hypot(bx - ax, by - ay));
        const float along = (std::max)(0.0f, (o.vx * (bx - ax) + o.vy * (by - ay)) / tn);
        const float reach = o.ped ? 0.80f : 1.35f;   // centre to centre at contact, along the lane (long vans and buses too)
        const float gap = so - r.s - reach;
        const float minGap = (o.ped ? 0.6f : 0.5f) + 0.3f * v;
        const float lim = StopSpeed(gap - minGap, o.ped ? 0.0f : along, g_cfg.decel);
        if (!o.ped && lim < vt) {   // the car that holds him: does it cross his way (a car stuck across a junction with him)?
            const float tx = (bx - ax) / tn, ty = (by - ay) / tn;
            d.blockerCrossing = std::fabs(o.hx * ty - o.hy * tx) > 0.7f;
            d.blockerSpeed = o.speed;
            d.blockerS = so;
        }
        limit(lim, o.ped ? "pedestrian" : "car ahead");
    }
    // junctions: traffic lights, then giving way to crossing traffic
    const int phase = g_cfg.lights ? LightPhase() : -1;
    for (size_t gi = 0; gi < r.gates.size(); ++gi) {
        const Gate& g = r.gates[gi];
        const float toGate = g.s0 - r.s;
        if (toGate < -0.1f) continue;          // already in it (or past): carry on through
        if (toGate > horizon + 2.0f) break;
        if (g.light && phase > 0) {
            const bool green = g.ns ? phase == 1 : phase == 4;
            const bool amber = g.ns ? phase == 2 : phase == 5;
            // amber: stop if it can be done comfortably, else go through
            const bool canStop = toGate > v * v / (2.0f * g_cfg.decel * 1.4f) + 0.2f;
            if (!green && (!amber || canStop)) limit(StopSpeed(toGate - 0.25f, 0.0f, g_cfg.decel), "red light");
            if (!green && (!amber || canStop)) continue;
        }
        if (!g_cfg.yield || now < d.yieldIgnoreUntil || toGate > (std::max)(3.5f, v * 1.5f + 1.5f)) continue;
        bool crossing = false;
        for (const Other& o : g_others) {
            if (o.ped || std::fabs(o.z - d.z) > 0.9f || o.speed < 0.7f) continue;
            const float qx = g.cx - o.x, qy = g.cy - o.y, qd = std::hypot(qx, qy);
            if (qd > 6.0f) continue;
            const float ux = o.vx / o.speed, uy = o.vy / o.speed;
            const float across = std::fabs(ux * g.ty - uy * g.tx);   // 1 square to his way in, 0 along it
            if (across < 0.55f) continue;
            const float closing = (qx * ux + qy * uy);
            const bool inside = qd < 1.3f;
            if (!inside && closing <= 0) continue;           // going away from it
            if (inside || qd / o.speed < 2.6f) { crossing = true; break; }
        }
        if (crossing) {
            if (d.yieldGateIdx != static_cast<int>(gi) || d.yieldSince < 0) { d.yieldGateIdx = static_cast<int>(gi); d.yieldSince = now; }
            if (now - d.yieldSince > 6.0) {   // never wait for ever: creep on, and the gap rule keeps him off the car itself
                Log("autodrive: gave way 6 s at %.1f,%.1f: going", g.cx, g.cy);
                d.yieldIgnoreUntil = now + 3.0; d.yieldSince = -1;
            } else {
                limit(StopSpeed(toGate - 0.3f, 0.0f, g_cfg.decel), "give way");
            }
        } else if (d.yieldGateIdx == static_cast<int>(gi)) {
            d.yieldSince = -1;
        }
        break;   // only the next junction
    }
    // QA r131: the route's lane is not all he sweeps. Starting, turning hard or off the line his own box reaches past
    // it: anything inside the space he would cover before he can stop (his own frame, the ends swinging out on a turn)
    // stops him. People always; cars unless they are pulling away faster than he comes.
    {
        // (at a crawl the space to keep shrinks: a car parked tight in front still lets him creep out of a bay)
        const float ext = (std::max)(0.3f, (std::min)(3.0f, v * v / (2.0f * g_cfg.decel) + 0.3f + 0.3f * v));
        const float swing = (std::min)(0.15f, 0.05f + 0.1f * v);   // the margin round the others' boxes
        const Drive& dd = d;
        const float hx2 = std::sin(dd.heading), hy2 = -std::cos(dd.heading);
        for (const Other& o : g_others) {
            if (std::fabs(o.z - d.z) > 0.9f) continue;
            const float rx = o.x - d.x, ry = o.y - d.y, along = rx * hx2 + ry * hy2;
            // close quarters (a car within 1.7 blocks beside or ahead: pulling out, a three-point turn): a walking pace,
            // so the clearance below sees it in time
            if (!o.ped && o.speed < 1.0f && (v < 1.2f || std::fabs(d.lastAlpha) > 0.6f) && along > -0.4f && std::hypot(rx, ry) < 1.7f)
                limit(0.6f, "close quarters");
            // merging (off the lane line or manoeuvring): a car coming up from behind on the side he moves to, where it
            // will be in 0.5-1.5 s (ad_v_wil_day: pulling off the start into the lane, swiped by a car doing 3.4 blocks/s)
            if (!o.ped && o.speed > 0.5f && (r.off > 0.4f || d.manoeuvre) && std::fabs(-rx * hy2 + ry * hx2) > 0.35f &&
                (o.vx * -rx + o.vy * -ry) > 0.0f && std::hypot(rx, ry) < 6.0f) {
                const int steerM = now < d.forceSteerUntil ? d.forceSteer : std::fabs(d.lastAlpha) > 0.3f ? (d.lastAlpha > 0 ? 1 : -1) : 0;
                bool merge = false;
                for (float t = 0.5f; !merge && t <= 1.01f; t += 0.5f) {   // (1.5 s waited for ever at a busy road: ad_k)
                    Other f = o; f.x += o.vx * t; f.y += o.vy * t;
                    merge = ArcHits(f, (std::max)(ext, v * t + 0.6f), steerM, 0.15f);
                }
                // waited 3 s to merge: a car still 3 blocks or more off can brake for him (GTA2's traffic stops for an
                // obstacle in its lane): only the near ones count
                if (merge && d.mergeSince > 0 && now - d.mergeSince > 3.0 && std::hypot(rx, ry) > 3.0f) merge = false;
                if (merge) {
                    limit(0.0f, "giving way to a car");
                    d.obstacle = true; if (!d.obstacleKind[0]) d.obstacleKind = "car";
                    continue;
                }
            }
            if (along < -kOwnHalfLen - 0.4f) continue;   // well behind (the swinging tail is the arc's business)
            const float across = -rx * hy2 + ry * hx2;   // > 0: on his right
            // a car beside him (moving or not) on the side he is turning to (ad_y: two cars pulling away beside him were
            // turned into at a walk, the "drawing away" rule had dropped them): only if the turn's arc, at least a
            // block of it, would come within 0.25 of it, now or where it will be in 0.5-1 s (a car queued in the next
            // lane at a corner is left alone)
            if (!o.ped && std::fabs(d.lastAlpha) > 0.25f && across * d.lastAlpha > 0.0f && std::fabs(across) < 1.6f &&
                along > -1.3f && along < 1.6f) {
                const int st = d.lastAlpha > 0 ? 1 : -1;
                bool closeBy = ArcHits(o, (std::max)(ext, 1.0f), st, 0.25f, false);
                for (float t = 0.5f; !closeBy && o.speed > 0.3f && t <= 1.01f; t += 0.5f) {
                    Other f = o; f.x += o.vx * t; f.y += o.vy * t;
                    closeBy = ArcHits(f, (std::max)(ext, 1.0f), st, 0.25f, false);
                }
                if (closeBy) {
                    if (o.speed < 0.3f && !ArcHits(o, 1.2f, 0, 0.05f, false)) {   // straight on clears it: edge out straight
                        d.forceSteer = 0; d.forceSteerUntil = now + 0.5;
                        limit(0.6f, "edging past a car");
                    } else {
                        limit(0.0f, "car beside");
                        d.obstacle = true; if (!d.obstacleKind[0]) d.obstacleKind = "car";
                    }
                    continue;
                }
            }
            if (!o.ped && std::fabs(across) < 0.45f && (o.vx * hx2 + o.vy * hy2) > v + 0.5f) continue;   // drawing away, dead ahead
            if (o.ped && std::hypot(rx, ry) < 0.45f) continue;
            // the arc he is about to drive (the wheel as the steering will hold it), and straight on
            const int steer = now < d.forceSteerUntil ? d.forceSteer : std::fabs(d.lastAlpha) > 0.3f ? (d.lastAlpha > 0 ? 1 : -1) : 0;
            // the car that never moved, the new route going round it: passed with the boxes alone, no margin
            const bool passing = !o.ped && o.speed < 0.2f && now < d.passUntil && std::hypot(o.x - d.passX, o.y - d.passY) < 0.6f;
            bool hit = passing ? ArcHits(o, ext, steer, 0.0f, false)
                               : ArcHits(o, ext, steer, swing) || (steer != 0 && ArcHits(o, ext, 0, 0.06f));
            for (float t = 0.5f; !hit && o.speed > 0.3f && t <= 1.01f; t += 0.5f) {   // a moving one where it will be
                Other f = o; f.x += o.vx * t; f.y += o.vy * t;
                hit = ArcHits(f, ext, steer, swing);
            }
            if (!hit) continue;
            if (!o.ped && 0.0f < vt) { d.blockerS = r.s + along; d.blockerSpeed = o.speed; d.blockerCrossing = std::fabs(o.hx * hy2 - o.hy * hx2) > 0.7f; }
            limit(0.0f, o.ped ? "pedestrian" : "too close");
            snprintf(d.closeWhat, sizeof d.closeWhat, "%s at %.2f,%.2f along %.2f across %.2f heading %.2f,%.2f speed %.2f", o.ped ? "person" : "car",
                     o.x, o.y, along, across, o.hx, o.hy, o.speed);
            d.obstacle = true;
            d.obstacleGap = (std::min)(d.obstacleGap, (std::max)(0.0f, along - kOwnHalfLen - (o.ped ? kPedHalf : kCarHalfLen)));
            if (!d.obstacleKind[0]) d.obstacleKind = o.ped ? "person" : "car";
        }
    }
    // the merge wait: since when; after 3 s he creeps out (0.3 blocks/s, showing intent) whenever nothing is in his way
    // right now (the near-car and clearance checks above still hold him)
    if (!strcmp(why, "giving way to a car")) {
        if (d.mergeSince < 0) d.mergeSince = now;
        d.mergeLastAt = now;
    } else if (now - d.mergeLastAt > 1.5) {
        d.mergeSince = -1;
    }
    if (d.mergeSince > 0 && now - d.mergeSince > 3.0 && strcmp(why, "giving way to a car") != 0 && vt > 0.6f) { vt = 0.6f; why = "creeping out"; }
    // turning round (facing well off the route): a walk, whatever the plan says
    if (std::fabs(d.lastAlpha) > 1.0f && vt > 0.9f) { vt = 0.9f; why = "turning round"; }
    // turning round only in a quiet moment: no moving car within 3.5 blocks (the last hits of 2 Dec were all turns
    // round across traffic at the QA arrival points)
    if (std::fabs(d.lastAlpha) > 1.0f && v < 1.2f && vt > 0.0f) {
        for (const Other& o : g_others)
            if (!o.ped && o.speed > 0.3f && std::fabs(o.z - d.z) < 0.9f && std::hypot(o.x - d.x, o.y - d.y) < 3.5f) {
                vt = 0.0f; why = "waiting to turn round"; break;
            }
    }
    // manoeuvring (a hard turn, off the lane line): the leading corners must stay over road or pavement (QA: a
    // three-point turn's forward leg drove into a wall)
    // (not a corner of the route: the car follows the rounded lane there, tighter than full lock's circle, and a
    // corner's kerb cells read as walls to the arc - a false 'wall' held a car at a corner in ad_u_wil_day)
    // (turning round at a walk counts from 57 degrees: ad_p_ste touched a wall at 79 with the 80-degree threshold)
    if (vt > 0.0f && (std::fabs(d.lastAlpha) > 1.4f || (std::fabs(d.lastAlpha) > 1.0f && v < 1.2f) || now < d.forwardTurnUntil || r.off > 1.5f)) {
        const int steer = std::fabs(d.lastAlpha) > 0.3f ? (d.lastAlpha > 0 ? 1 : -1) : 0;
        const float dist = (std::max)(0.8f, v * v / (2.0f * g_cfg.decel) + 0.5f);
        if (WallOnArc(dist, now < d.forceSteerUntil ? d.forceSteer : steer)) {
            // another lock (or straight) that keeps over the ground and off the others: that one for a moment
            int alt = 2;
            for (int c : {0, -steer, steer})
                if (c != steer && !WallOnArc(dist + 0.3f, c) && !ArcBlocked(dist + 0.3f, c, 0.15f)) { alt = c; break; }
            if (alt != 2) { d.forceSteer = alt; d.forceSteerUntil = now + 0.8; if (vt > 0.8f) vt = 0.8f; why = "wall: other lock"; }
            else { vt = 0.0f; why = "wall"; d.wallAhead = true; if (d.wallSince < 0) d.wallSince = now; }
        }
    }
    g_d.hold = why;   // logged once the frame's override is known (SetHold in AutoDriveUpdate)
    return (std::max)(0.0f, vt);
}

unsigned Steer(float vt, double now, float dt, float* alphaOut) {
    Drive& d = g_d;
    Route& r = g_route;
    unsigned keys = 0;
    const float v = std::fabs(d.vf);
    const float look = (std::max)(1.0f, (std::min)(3.6f, g_cfg.look0 + g_cfg.lookK * v));
    float tx, ty;
    PointAt(r, r.s + look, &tx, &ty);
    // off the line: aim at the line ahead rather than far down it
    const float want = std::atan2(tx - d.x, -(ty - d.y));
    const float alpha = Wrap(want - d.heading);   // > 0: the target is to his right
    *alphaOut = alpha;
    d.lastAlpha = alpha;
    if (std::hypot(tx - d.x, ty - d.y) < 0.05f) return 0;
    // facing well away from the route (a start the wrong way round, a spin): back round towards it
    // (or a wall ahead with no lock clear of it for 1.5 s: back out the same way)
    const bool walled = d.wallAhead && d.wallSince > 0 && now - d.wallSince > 1.5;
    // facing away somewhere the map's surfaces do not describe (a raised yard: 154.5,93.4 in Downtown backed into its
    // walls blind): no turning round there
    if (std::fabs(alpha) > 1.9f && OffSurface()) { d.offSurfaceTurn = true; return 0; }
    if ((std::fabs(alpha) > 1.9f || walled) && v < 2.0f && now > d.reverseUntil && now > d.forwardTurnUntil) {
        d.wallSince = -1;
        // reversing with the wheel the other way swings the nose to the target; that lock, else straight, else the other
        // lock, whichever backs clear of cars, people and walls
        const int pref = alpha > 0 ? -1 : 1;
        d.manoeuvre = true;
        int pick = 2;
        for (int c : {pref, 0, -pref})
            if (!WallOnArc(-1.4f, c) && !ArcBlocked(-1.4f, c, 0.3f)) { pick = c; break; }
        d.reverseUntil = pick == 2 ? now : now + 1.8;
        if (pick == 2) d.forwardTurnUntil = now + 1.5;
        d.reverseStart = now;
        d.uturnReverse = pick != 2;
        d.reverseSteer = pick == 2 ? pref : pick;
        Log("autodrive: facing %.0f deg off the route at %.1f,%.1f: %s", alpha * 180 / kPi, d.x, d.y,
            pick == 2 ? "no clear way back: forward" : pick == pref ? "backing round" : pick == 0 ? "backing straight" : "backing on the other lock");
    }
    if (now < d.reverseUntil) {
        d.manoeuvre = true;
        // only with nothing in the space he would back through (QA r131: the old test, 2.2 blocks straight behind and
        // 0.9 across from his centre, missed a car 1.1 blocks behind on the side the rear swings to): his own box
        // swept 1.4 blocks back, 0.4 wider each side
        const float ext = 1.4f + 0.6f * std::fabs((std::min)(0.0f, d.vf));
        if (const char* wall = WallOnArc(-ext, d.reverseSteer)) {
            d.reverseUntil = now;
            d.forwardTurnUntil = now + 1.5;
            d.reverseRefusedAt = now;
            if (!d.uturnReverse && d.recoveries > 0) --d.recoveries;   // a recovery that never started is not a failed one
            Log("autodrive: %s behind at %.1f,%.1f: not backing up", wall, d.x, d.y);
        } else if (const Other* o = ArcBlocked(-ext, d.reverseSteer, 0.3f)) {
            d.reverseUntil = now;
            d.forwardTurnUntil = now + 1.5;
            d.reverseRefusedAt = now;
            if (!d.uturnReverse && d.recoveries > 0) --d.recoveries;   // a recovery that never started is not a failed one
            Log("autodrive: %s behind at %.1f,%.1f (%.2f blocks): not backing up", o->ped ? "a person" : "a car", o->x, o->y,
                std::hypot(o->x - d.x, o->y - d.y));
        }
    }
    // the backing leg of the three-point turn ends as soon as the nose points within 65 degrees of the route
    if (now < d.reverseUntil && d.uturnReverse && now - d.reverseStart > 0.4 && std::fabs(alpha) < 1.13f) {
        Log("autodrive: three-point turn: lined up after %.1f s backing (%.0f deg off), forward", now - d.reverseStart, alpha * 180 / kPi);
        d.reverseUntil = now; d.uturnReverse = false;
        d.forwardTurnUntil = now + 1.0;
    }
    if (now < d.reverseUntil) {
        if (d.vf > -0.9f) keys |= kDown;   // backing at a walk (QA r131: 2.2 blocks/s into a wall)
        else if (d.vf < -1.3f) keys |= kUp;
        keys |= d.reverseSteer < 0 ? kLeft : kRight;
        return keys;
    }
    if (v < 0.15f && vt < 0.2f) return 0;   // standing: no use turning the wheel
    if (now < d.forceSteerUntil) return d.forceSteer > 0 ? kRight : d.forceSteer < 0 ? kLeft : 0;   // the lock the wall check chose
    // pure pursuit through the game's on/off wheel: the heading error less the turn already under way,
    // as a duty cycle (sigma-delta over frames)
    const float e = alpha - g_cfg.steerLead * d.yawRate;
    float u = 0.0f;
    if (std::fabs(e) > g_cfg.steerBand) u = (std::max)(-1.0f, (std::min)(1.0f, (e - (e > 0 ? g_cfg.steerBand : -g_cfg.steerBand)) / 0.22f));
    if (d.vf < -0.3f) u = -u;   // rolling back: the wheel works the other way
    d.steerAcc += std::fabs(u);
    if (d.steerAcc >= 1.0f) {
        d.steerAcc -= 1.0f;
        keys |= u > 0 ? kRight : kLeft;
    }
    if (std::fabs(u) < 1e-3f) d.steerAcc = 0;
    (void)dt;
    return keys;
}

unsigned Throttle(float vt, float alpha) {
    const Drive& d = g_d;
    const float vf = d.vf;
    if (vt < 0.15f) {
        if (vf > 0.35f) return kDown;          // brake
        if (vf < -0.35f) return kUp;           // stop a roll back
        return kSpace;                          // hold it
    }
    // in a tight turn at low speed keep some way on so the wheel bites
    const float err = vt - vf;
    if (err > 0.08f) return std::fabs(alpha) > 1.2f && vf > g_cfg.turn ? 0 : kUp;
    if (err < -0.9f && vf > 0.6f) return kDown;
    return 0;
}

void Status(double now, float vt, float alpha) {
    if (now - g_d.lastStatus < 1.0) return;
    g_d.lastStatus = now;
    if (!strcmp(g_d.hold, "too close") || !strcmp(g_d.hold, "pedestrian")) Log("autodrive: held by %s", g_d.closeWhat);
    Log("autodrive: status %s at %.2f,%.2f,%.2f s %.1f/%.1f off %.2f v %.2f target %.2f hold '%s' alpha %.0f yaw %.2f keys %c%c%c%c%c badas %s",
        AutoDriveModeName(g_state.mode), g_d.x, g_d.y, g_d.z, g_route.s, g_route.length, g_route.off, g_d.vf, vt, g_d.hold, alpha * 180 / kPi,
        g_d.yawRate, (g_d.keys & kUp) ? 'U' : '-', (g_d.keys & kDown) ? 'D' : '-', (g_d.keys & kLeft) ? 'L' : '-', (g_d.keys & kRight) ? 'R' : '-',
        (g_d.keys & kSpace) ? 'S' : '-', g_state.badasOnline ? "online" : "offline");
}

void UpdateBadas(double now) {
    Drive& d = g_d;
    BadasOutput o;
    memset(&o, 0, sizeof o);
    const bool fresh = BadasLatest(&o);
    if (fresh) { d.badasLastFresh = now; d.badasSeq = o.seq; }
    const bool sim = now < d.badasSimUntil;
    const bool online = fresh || now - d.badasLastFresh < 0.5;
    if (online != g_state.badasOnline) Log("autodrive: BADAS %s", online ? "online" : "offline (driving on the rules alone)");
    g_state.badasOnline = online;
    // what the model says; held until a fresh output says otherwise (a stale one changes nothing)
    if (fresh || sim || !online) {
        d.badasAlert = sim || (fresh && (o.alert != 0 || o.risk_smoothed >= g_cfg.badasRisk));
        d.badasCaution = d.badasAlert || (fresh && o.risk_smoothed >= g_cfg.badasCautionRisk);
        d.badasRisk = sim ? 1.0f : o.risk_smoothed;
        if (!online && !sim) { d.badasAlert = d.badasCaution = false; }
    }
    d.badasSeq = o.seq;
}

// The BADAS policy (1 Dec, from the in-game evaluation: the shipped 5 % point catches ~24 % of collisions and
// alerts ~1.1 times a minute in normal driving): the rules stay primary. A full brake only when the model's alert
// and the rules' own obstacle check agree (a car or a person in the path within the stopping distance) and he is
// faster than 2 m/s (kept, once begun, while both hold); the model alone (an alert, or risk_smoothed >= 0.5) eases
// off to a speed cap, half the cruise, until it clears. Every change of decision is logged with its reason.
const char* BadasDecide(double now, float* vt) {
    Drive& d = g_d;
    const float mps = d.vf * g_cfg.metres;
    const char* dec = "none";
    char why[160];
    why[0] = 0;
    // hysteresis: a full brake, once begun, holds at least 0.5 s while the obstacle is still there; the caution cap
    // holds 1.5 s past the model's last word for it
    const bool brakeNow = d.badasAlert && d.obstacle && (mps > g_cfg.badasBrakeMps || (d.badasBraking && d.vf > 0.05f));
    const bool brakeHeld = d.badasBraking && d.obstacle && d.vf > 0.05f && now - d.brakeSince < 0.5;
    if (d.badasCaution) d.cautionUntil = now + 1.5;
    if (brakeNow || brakeHeld) {
        if (!d.badasBraking) d.brakeSince = now;
        dec = "full brake";
        snprintf(why, sizeof why, "alert (risk %.2f) and a %s %.1f m ahead in the path, inside the stopping distance, at %.1f m/s", d.badasRisk,
                 d.obstacleKind, (std::max)(0.0f, d.obstacleGap) * g_cfg.metres, mps);
    } else if (d.badasCaution || now < d.cautionUntil) {
        dec = "caution";
        const float cap = g_cfg.cruise * g_cfg.badasCautionCap;
        if (*vt > cap) { *vt = cap; d.hold = "badas caution"; }
        if (d.badasAlert && d.obstacle) snprintf(why, sizeof why, "alert and a %s in the path, but only %.1f m/s: the rules handle it; speed cap %.0f km/h", d.obstacleKind, mps, cap * g_cfg.metres * 3.6f);
        else if (d.badasAlert) snprintf(why, sizeof why, "alert (risk %.2f) with nothing in the path within the stopping distance: ease off, cap %.0f km/h", d.badasRisk, cap * g_cfg.metres * 3.6f);
        else if (d.badasCaution) snprintf(why, sizeof why, "risk %.2f >= %.2f: ease off, cap %.0f km/h", d.badasRisk, g_cfg.badasCautionRisk, cap * g_cfg.metres * 3.6f);
        else snprintf(why, sizeof why, "the model has cleared: the cap held 1.5 s more (cap %.0f km/h)", cap * g_cfg.metres * 3.6f);
    }
    if (strcmp(dec, d.badasDecision) != 0) {
        if (!strcmp(dec, "full brake")) ++g_state.badasInterventions;
        if (!strcmp(dec, "caution")) ++g_state.badasCautions;
        Log("autodrive: BADAS decision %s -> %s at %.2f,%.2f: %s (risk %.2f, seq %u)", d.badasDecision, dec, d.x, d.y,
            why[0] ? why : "cleared", d.badasRisk, d.badasSeq);
        d.badasDecision = dec;
    }
    d.badasBraking = !strcmp(dec, "full brake");
    g_state.badasCaution = !strcmp(dec, "caution");
    return dec;
}

}  // namespace

const char* AutoDriveModeName(AutoDriveMode mode) {
    switch (mode) {
        case AutoDriveMode::Off: return "off";
        case AutoDriveMode::Driving: return "driving";
        case AutoDriveMode::Arrived: return "arrived";
        case AutoDriveMode::BadasBrake: return "badas-brake";
        case AutoDriveMode::Stuck: return "stuck";
        case AutoDriveMode::HandedBack: return "handed-back";
    }
    return "?";
}

const AutoDriveState& AutoDrive() { return g_state; }

bool AutoDriveRoute(std::vector<float>* xs, std::vector<float>* ys, std::vector<float>* zs) {
    const Route& r = g_route;
    if (!g_d.active || !r.valid || r.x.size() < 2) return false;
    xs->clear(); ys->clear(); if (zs) zs->clear();
    float x, y;
    PointAt(r, r.s, &x, &y);
    xs->push_back(x); ys->push_back(y);
    const int k0 = (std::max)(1, r.seg);
    if (zs) zs->push_back(r.z[k0 - 1]);
    for (size_t k = static_cast<size_t>(k0); k < r.x.size(); ++k) {
        xs->push_back(r.x[k]); ys->push_back(r.y[k]);
        if (zs) zs->push_back(r.z[k]);
    }
    return true;
}

namespace {
void AutoDriveStep(bool worldLoaded);
// The module's own cost on the game's thread (the route, the plan, the reads of the car and people lists), logged
// every 10 s while Auto Drive drives: `autodrive: cost`.
struct Cost { double sum = 0, max = 0, t0 = 0; int n = 0; } g_cost;
}  // namespace

void AutoDriveUpdate(bool worldLoaded) {
    const double t0 = Now();
    AutoDriveStep(worldLoaded);
    if (!g_d.active) { g_cost = Cost(); return; }
    const double ms = (Now() - t0) * 1000.0;
    g_cost.sum += ms; g_cost.max = (std::max)(g_cost.max, ms); ++g_cost.n;
    if (g_cost.t0 <= 0) g_cost.t0 = t0;
    if (t0 - g_cost.t0 >= 10.0 && g_cost.n > 0) {
        Log("autodrive: cost %.3f ms avg, %.3f ms max over %d frames (%d others in reach)", g_cost.sum / g_cost.n, g_cost.max, g_cost.n,
            static_cast<int>(g_others.size()));
        g_cost = Cost();
        g_cost.t0 = t0;
    }
}

namespace {
void AutoDriveStep(bool worldLoaded) {
    LoadConfig();
    if (!g_cfg.enabled) return;
    const double now = Now();
    const float dt = g_d.lastFrame > 0 ? static_cast<float>((std::min)(0.1, now - g_d.lastFrame)) : 1.0f / 30.0f;
    g_d.lastFrame = now;
    PollDevtools();
    const PlayerState& p = ViewPlayer();
    const bool atWheel = worldLoaded && p.valid && p.inVehicle && p.vehicle && !p.train;
    if (!atWheel || p.vehicle != g_atWheelCar) { g_atWheelSince = atWheel ? now : -1; g_atWheelCar = atWheel ? p.vehicle : nullptr; }
    if (g_pendingVia && !g_d.active) {
        if (now - g_pendingAt > 8.0) { Log("autodrive: start (%s) dropped: he never sat at the wheel", g_pendingVia); g_pendingVia = nullptr; g_devDestSet = false; }
        else if (atWheel && now - g_atWheelSince >= 1.5) Engage(g_pendingVia);
    }

    // the toggle: the key (not while the map is open: there it sets the waypoint and starts, city_map.cpp), devtools
    const bool mapRequest = CityMapTakeAutoDriveRequest();
    const bool key = KeyEdge(g_cfg.key) && !CityMapOpen() && !mapRequest;
    if (mapRequest) { if (g_d.active) Disengage("new waypoint"); Engage("map key"); }
    else if (key) { if (g_d.active) Disengage("key"); else Engage("key"); }
    if (g_devDisengage) { g_devDisengage = false; Disengage("devtools"); }
    if (g_devEngage) { g_devEngage = false; if (g_d.active) Disengage("devtools: new destination"); Engage("devtools"); }

    if (!g_d.active) {
        if (g_state.mode == AutoDriveMode::Arrived && now - g_d.arrivedAt > 5.0) g_state.mode = AutoDriveMode::Off;
        if (g_state.mode == AutoDriveMode::HandedBack && now - g_handBackAt > 6.0) { g_state.mode = AutoDriveMode::Off; g_state.hold = ""; }
        if (g_d.keys) Release();
        return;
    }
    if (!atWheel) {   // a frame or two without him (the player search, a door) is not leaving
        if (g_d.awaySince < 0) g_d.awaySince = now;
        if (now - g_d.awaySince > 0.6) { Disengage(p.valid && !p.inVehicle ? "he left the car" : "not at the wheel"); return; }
        ViewSetAutoDriveKeys(true, 0); g_d.keys = 0;
        return;
    }
    g_d.awaySince = -1;
    if (p.vehicle != g_d.car) { Disengage("a different car"); return; }
    if (BeatActive()) { Disengage("wasted or busted"); return; }
    if (CityMapOpen()) { ViewSetAutoDriveKeys(true, 0); g_d.keys = 0; return; }   // the map holds every key anyway
    // the player takes over: any arrow pressed that was not already down when Auto Drive started
    const unsigned phys = ViewPhysicalArrows();
    g_d.physAtStart &= phys;
    if (phys & ~g_d.physAtStart) { Disengage("the player steered"); return; }

    Sense(p, now, dt);
    // a jump (respawn, warp): plan again
    ReadOthers(p.vehicle, p.ped, g_d.x, g_d.y, 14.0f, now, &g_others);
    UpdateBadas(now);
    // hits: the car's damage word going up
    const int dmg = OwnDamage(p.vehicle);
    if (dmg >= 0 && g_d.lastDamage >= 0 && dmg > g_d.lastDamage && now - g_d.lastHitAt > 1.0) {   // one hit per contact (the word climbs over frames)
        ++g_state.hits;
        float nd = 1e9f; bool ped = false; const Other* no = nullptr;
        for (const Other& o : g_others) { const float dd = std::hypot(o.x - g_d.x, o.y - g_d.y); if (dd < nd) { nd = dd; ped = o.ped; no = &o; } }
        if (no) {
            const float hx = std::sin(g_d.heading), hy = -std::cos(g_d.heading), rx = no->x - g_d.x, ry = no->y - g_d.y;
            Log("autodrive: hit detail: nearest at along %.2f across %.2f, its heading %.2f,%.2f (ours %.2f,%.2f), its speed %.2f, keys %02x, alpha %.0f",
                rx * hx + ry * hy, -rx * hy + ry * hx, no->hx, no->hy, hx, hy, no->speed, g_d.keys, g_d.lastAlpha * 180 / kPi);
        }
        // his own doing when he was moving (QA r131 counts those); struck while standing is someone else's
        const int delta = dmg - g_d.lastDamage;
        const bool gunfire = delta >= 500 && delta % 100 == 0;   // bullets and fire: round steps (800 a pistol round, 1000...)
        bool ours = !gunfire && std::fabs(g_d.vf) > 0.25f;
        if (ours && no) {   // moving away from the nearest thing (backing while a car hits his nose): not his doing
            const float hx = std::sin(g_d.heading), hy = -std::cos(g_d.heading);
            const float al = (no->x - g_d.x) * hx + (no->y - g_d.y) * hy;
            const bool steering = (g_d.keys & (kLeft | kRight)) != 0;
            if (al * g_d.vf < -0.3f && nd < 2.0f && !(steering && nd < 1.2f)) ours = false;   // (a swinging end is his)
            // the other closing faster than he does (a car driving into his side): theirs
            if (ours && !no->ped && nd > 0.05f) {
                const float ux = (no->x - g_d.x) / nd, uy = (no->y - g_d.y) / nd;
                const float mine = g_d.vf * (hx * ux + hy * uy), theirs = -(no->vx * ux + no->vy * uy);
                if (theirs > mine + 0.1f) ours = false;
            }
        }
        if (ours) ++g_d.hitsOurs;
        Log("autodrive: hit #%d (%s) at %.2f,%.2f v %.2f: damage %d -> %d (nearest %s %.2f blocks, hold '%s')", g_state.hits,
            gunfire ? "gunfire" : ours ? "moving: ours" : "struck while standing", g_d.x, g_d.y, g_d.vf,
            g_d.lastDamage, dmg, ped ? "person" : "car", nd, g_d.hold);
        // hurt while standing for someone in the lane: under attack (a gang shooting at the car): drive on
        if (!strncmp(g_d.hold, "pedestrian", 10)) { HandBack("under attack: take the wheel"); return; }
    }
    if (dmg >= 0 && g_d.lastDamage >= 0 && dmg > g_d.lastDamage) g_d.lastHitAt = now;
    if (dmg >= 0) g_d.lastDamage = dmg;

    Route& r = g_route;
    if (!r.valid && now - g_d.lastPlan > 1.0) PlanFromHere("no route");
    if (!r.valid) { ViewSetAutoDriveKeys(true, kSpace); g_d.keys = kSpace; return; }
    TrackRoute(g_d.x, g_d.y, g_d.z);
    g_d.offAtPlan = (std::min)(g_d.offAtPlan, r.off);
    // off the line for a second: a new route from here
    // (a route that starts a few blocks away, he off the network at a dead end or a yard: only if he gets further off)
    if (r.off > (std::max)(2.2f, g_d.offAtPlan + 1.0f)) {
        if (g_d.offSince < 0) g_d.offSince = now;
        if (now - g_d.offSince > 1.0 && now - g_d.lastPlan > 1.0) {
            char why[48]; snprintf(why, sizeof why, "off the route by %.1f", r.off);
            PlanFromHere(why); g_d.offSince = -1;
        }
    } else {
        g_d.offSince = -1;
    }
    if (g_devBlockAhead > 0 && CityMapLevel()) {
        BlockRoute(*CityMapLevel(), r.s + g_devBlockAhead, r.s + g_devBlockAhead + 1.0f, "devtools");
        g_devBlockAhead = 0;
        PlanFromHere("round a blocked lane");
    }
    // a moving target (a mission's car): follow it
    if (!strcmp(g_d.source, "objective") && now - g_d.lastGoalCheck > 2.0) {
        g_d.lastGoalCheck = now;
        float ox, oy;
        if (ObjectiveTarget(g_d.x, g_d.y, &ox, &oy) && std::hypot(ox - g_d.destX, oy - g_d.destY) > 3.0f) {
            g_d.destX = ox; g_d.destY = oy; g_state.destX = ox; g_state.destY = oy;
            PlanFromHere("the target moved");
        }
    }

    // arrived
    const float left = r.length - r.s;
    if ((left < 1.2f || std::hypot(r.x.back() - g_d.x, r.y.back() - g_d.y) < 1.3f) && std::fabs(g_d.vf) < 0.6f) {
        Summary("arrived");
        Log("autodrive: arrived at %.1f,%.1f (destination %.1f,%.1f)", g_d.x, g_d.y, g_d.destX, g_d.destY);
        g_d.active = false;
        g_d.arrivedAt = now;
        g_state.mode = AutoDriveMode::Arrived;
        g_state.hold = "";
        g_state.distanceM = 0;
        Release();
        return;
    }

    float vt = PlanSpeed(now);
    float alpha = 0.0f;
    unsigned keys = Steer(vt, now, dt, &alpha);
    const bool reversing = now < g_d.reverseUntil;
    AutoDriveMode mode = reversing && g_d.stuckRun > 0 ? AutoDriveMode::Stuck : AutoDriveMode::Driving;
    BadasDecide(now, &vt);   // may cap vt (caution) or call for a full brake
    if (!reversing) keys |= Throttle(vt, alpha);
    if (g_d.badasBraking) {
        // full brake, overriding the planner (and a back-up manoeuvre)
        keys &= ~(kUp | kDown);
        if (g_d.vf > 0.3f) keys |= kDown;
        else if (g_d.vf < -0.3f) keys |= kUp;
        else keys = kSpace;
        vt = 0.0f;
        g_d.hold = "badas";
        mode = AutoDriveMode::BadasBrake;
        g_d.anchorT = now;   // braking for BADAS is not being stuck
    }
    if (g_d.offSurfaceTurn) { HandBack("off the road, facing away: take the wheel"); return; }
    // the yield timeout (QA r131 at 241,213): 20 s held at the same spot waiting to merge or for room: that way out is
    // marked blocked and another exit or route is taken, once per spot, before any hand-back
    {
        const char* h = g_d.hold;
        const bool waiting = !strcmp(h, "giving way to a car") || !strcmp(h, "too close") || !strcmp(h, "car beside") || !strcmp(h, "close quarters") ||
                             !strcmp(h, "waiting to turn round");
        if (waiting && g_d.progressT > 0 && now - g_d.progressT > 20.0 && std::hypot(g_d.x - g_d.exitSwitchX, g_d.y - g_d.exitSwitchY) > 3.0f && CityMapLevel()) {
            Log("autodrive: waited %.0f s to get out at %.1f,%.1f ('%s'): another exit", now - g_d.progressT, g_d.x, g_d.y, h);
            BlockRoute(*CityMapLevel(), r.s + 0.3f, r.s + 3.0f, "yield timeout");
            g_d.exitSwitchX = g_d.x; g_d.exitSwitchY = g_d.y;
            PlanFromHere("another exit");
            g_d.progressT = now;   // the new way out gets its own time
        }
    }
    // give-ups (QA r131): boxed in (held in front by a car or a person at a standstill while backing up was refused),
    // or no progress for a minute that is not a red light or a give-way
    {
        const bool frontHeld = !strcmp(g_d.hold, "too close") || !strcmp(g_d.hold, "car ahead") || !strcmp(g_d.hold, "pedestrian") ||
                               !strcmp(g_d.hold, "wall");
        if (frontHeld && !strcmp(g_d.hold, "wall") && std::fabs(g_d.vf) < 0.2f) g_d.reverseRefusedAt = (std::max)(g_d.reverseRefusedAt, now - 1.0);
        if (frontHeld && std::fabs(g_d.vf) < 0.2f && now - g_d.reverseRefusedAt < 3.0) {
            if (g_d.boxedSince < 0) g_d.boxedSince = now;
            if (now - g_d.boxedSince > 20.0) { HandBack("boxed in: take the wheel"); return; }
        } else if (!frontHeld || std::fabs(g_d.vf) > 0.5f) {
            g_d.boxedSince = -1;
        }
        if (g_d.progressT <= 0 || std::hypot(g_d.x - g_d.progressX, g_d.y - g_d.progressY) > 3.0f ||
            !strcmp(g_d.hold, "red light") || !strcmp(g_d.hold, "give way")) {
            g_d.progressX = g_d.x; g_d.progressY = g_d.y; g_d.progressT = now;
        } else if (now - g_d.progressT > ((!strcmp(g_d.hold, "car ahead") || !strcmp(g_d.hold, "giving way to a car") ||
                                            !strcmp(g_d.hold, "waiting to turn round") || !strcmp(g_d.hold, "too close")) ? 150.0 : 60.0)) {
            // (in a queue or waiting for a gap in the traffic: two and a half minutes before giving up)
            HandBack("no progress: take the wheel"); return;
        }
    }
    // a deadlock with a car: held by a car standing across his way for 6 s (both waiting for the other at a corner),
    // or by any car that has not moved for 25 s: back up and plan again, as when stuck
    bool deadlock = false;
    if ((!strcmp(g_d.hold, "car ahead") || !strcmp(g_d.hold, "too close")) && std::fabs(g_d.vf) < 0.2f && g_d.blockerSpeed < 0.2f && !reversing) {
        if (g_d.carHoldSince < 0) g_d.carHoldSince = now;
        const double held = now - g_d.carHoldSince;
        if ((g_d.blockerCrossing && held > 12.0) || held > 25.0) {
            deadlock = true;
            g_d.carHoldSince = -1;
            Log("autodrive: held %.0f s by a car that does not move (%s): backing up", held, g_d.blockerCrossing ? "standing across his way" : "in his lane");
            // a car standing in his lane for good: mark that stretch blocked and plan round it from here (a lane change
            // the clearance checks keep safe), no backing up
            if (!g_d.blockerCrossing && CityMapLevel()) {
                BlockRoute(*CityMapLevel(), g_d.blockerS - 0.6f, g_d.blockerS + 0.8f, "a car that never moves");
                {   // which car: the nearest standing one ahead
                    const float hx = std::sin(g_d.heading), hy = -std::cos(g_d.heading);
                    float bd = 9.0f;
                    for (const Other& o : g_others) {
                        if (o.ped || o.speed > 0.2f) continue;
                        const float rx = o.x - g_d.x, ry = o.y - g_d.y, dd = std::hypot(rx, ry);
                        if (rx * hx + ry * hy > 0.0f && dd < bd) { bd = dd; g_d.passX = o.x; g_d.passY = o.y; }
                    }
                    if (bd < 3.0f) g_d.passUntil = now + 30.0;
                }
                PlanFromHere("round a car that never moves");
                deadlock = false;
                if (std::hypot(g_d.x - g_d.recoverX, g_d.y - g_d.recoverY) < 4.0f) ++g_d.recoveries;
                else { g_d.recoveries = 1; g_d.recoverX = g_d.x; g_d.recoverY = g_d.y; }
                if (g_d.recoveries >= 3) { HandBack("boxed in: take the wheel"); return; }
            }
        }
    } else if (strcmp(g_d.hold, "car ahead") != 0 || std::fabs(g_d.vf) > 0.5f) {
        g_d.carHoldSince = -1;
    }
    // stuck: wanting to move and not getting anywhere for 3 s
    if (deadlock) g_d.anchorT = now - 10.0;   // through the stuck path below
    if (!deadlock && (std::hypot(g_d.x - g_d.anchorX, g_d.y - g_d.anchorY) > 0.4f || vt < 0.3f || reversing)) {
        g_d.anchorX = g_d.x; g_d.anchorY = g_d.y; g_d.anchorT = now;
        if (!reversing && std::fabs(g_d.vf) > 1.0f) g_d.stuckRun = 0;
    } else if (now - g_d.anchorT > 3.0) {
        ++g_state.stuckEvents;
        ++g_d.stuckRun;
        // recoveries that get nowhere: three within 4 blocks of the first and it hands back (r131 night leg 4: twelve,
        // three hits and a burning van)
        if (std::hypot(g_d.x - g_d.recoverX, g_d.y - g_d.recoverY) < 4.0f) ++g_d.recoveries;
        else { g_d.recoveries = 1; g_d.recoverX = g_d.x; g_d.recoverY = g_d.y; }
        if (g_d.recoveries >= 3) { HandBack("boxed in: take the wheel"); return; }
        // stuck again at the same spot: the lane just ahead is not passable (a wreck, a jam that never clears): blocked
        if (!deadlock && g_d.stuckRun >= 2 && std::hypot(g_d.x - g_d.lastStuckX, g_d.y - g_d.lastStuckY) < 3.0f && CityMapLevel())
            BlockRoute(*CityMapLevel(), r.s + 0.4f, r.s + 2.0f, "stuck twice at the same spot");
        g_d.lastStuckX = g_d.x; g_d.lastStuckY = g_d.y;
        g_d.reverseUntil = now + 1.3;
        g_d.uturnReverse = false;
        g_d.reverseSteer = alpha > 0 ? -1 : 1;
        Log("autodrive: stuck #%d at %.2f,%.2f (hold '%s', alpha %.0f): backing up, then a new route", g_state.stuckEvents, g_d.x, g_d.y, g_d.hold,
            alpha * 180 / kPi);
        g_d.anchorT = now;
        g_d.lastPlan = 0;   // re-planned below once the back-up ends
        mode = AutoDriveMode::Stuck;
    }
    static bool replanAfterReverse = false;
    if (reversing && g_d.stuckRun > 0) replanAfterReverse = true;
    if (!reversing && replanAfterReverse) { replanAfterReverse = false; PlanFromHere("after backing up"); }

    if (reversing) g_d.hold = "reversing";
    SetHold(g_d.hold, now);
    g_d.keys = keys;
    ViewSetAutoDriveKeys(true, keys);
    g_state.mode = mode;
    g_state.hold = g_d.hold;
    g_state.distanceM = (std::max)(0.0f, r.length - r.s) * g_cfg.metres;
    g_state.speedMps = g_d.vf * g_cfg.metres;
    g_state.speedLimitMps = vt * g_cfg.metres;
    g_d.speedSum += std::fabs(g_d.vf);
    ++g_d.speedN;
    if (std::fabs(g_d.vf) > 0.3f) { g_d.movingSum += std::fabs(g_d.vf); ++g_d.movingN; }
    Status(now, vt, alpha);
}

}  // namespace

}  // namespace gta2dx9
