// AUTO-DRIVE / BADAS: see badas_link.h and docs/auto-drive.md ("BADAS").
//
// Three parts, all off until Auto Drive (or [auto_drive] badas=1) asks:
//   capture  render thread. Every 1/8 game second the dashcam is drawn into a 256x256 target (world_view), box-filtered
//            to 128x128 (StretchRect, linear: an exact 2x2 mean) and copied to system memory once an event query says
//            the GPU is done with it, so the copy never waits on the frame in flight (3 slots in a ring).
//   client   its own thread: a TCP connection to the server (127.0.0.1:badas_port), retried once a second; sends the
//            newest frame (an older unsent one is dropped), reads the answers, keeps the newest.
//   mock     render thread: plausible outputs from the game state, no capture, no socket (GTA2DX9_BADAS_MOCK=1).
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <d3d9.h>

#include "badas_link.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "../../src/gta2_map.h"
#include "compat.h"
#include "game_access.h"
#include "log.h"

namespace gta2dx9 {
namespace {

// ------------------------------------------------------------------ wire format (little-endian, packed)
#pragma pack(push, 1)
struct WireFrame {                  // client -> server, followed by w * h * 3 bytes of RGB (rows top to bottom)
    uint32_t magic;                 // 'BDF1'
    uint32_t headerBytes;           // sizeof(WireFrame) = 64
    uint32_t seq;                   // dashcam frame counter (gaps: frames not sent)
    uint32_t flags;                 // kFlag*
    double tGame;                   // game seconds (rendered frames / 30, paused time excluded)
    uint16_t w, h;
    float x, y, z;                  // the car, blocks, game frame: x east, y south, z the level
    float heading;                  // radians, atan2(dirY, dirX) in the game frame (0 east, +pi/2 south)
    float speed;                    // blocks a second, from the positions 1/8 s apart
    float metresPerBlock;
    int32_t damage;                 // the car's damage counter (+0x74; a rise is a hit)
    uint32_t reserved[2];
};
struct WireOutput {                 // server -> client
    uint32_t magic;                 // 'BDO1'
    uint32_t bytes;                 // sizeof(WireOutput) = 4196
    uint32_t seq;
    uint32_t flags;
    double tGame;
    float riskQ, riskSmoothed;
    uint32_t alert;
    float speedMps;
    int32_t nModes, nSteps;
    float dt;
    float modeProb[6];
    int32_t bestMode;
    float traj[6 * 64 * 2];
    int32_t nLong;
    float longPath[128 * 2];
    float metresPerBlock;
    float serverMs;                 // the server's time from frame received to answer sent
    float riskLogit;                // raw, before the offset
    uint32_t reserved;
};
#pragma pack(pop)
static_assert(sizeof(WireFrame) == 64, "wire frame header");
static_assert(sizeof(WireOutput) == 4196, "wire output");
constexpr uint32_t kMagicFrame = 0x31464442u;    // "BDF1"
constexpr uint32_t kMagicOutput = 0x314F4442u;   // "BDO1"
constexpr uint32_t kFlagInVehicle = 1u, kFlagCut = 2u, kFlagRemix = 4u, kFlagMainView = 8u;

constexpr int kBig = 256, kSmall = 128, kSlots = 8;
constexpr double kGameFps = 30.0, kRate = 8.0;

// ------------------------------------------------------------------ settings
struct Settings {
    bool ini = false;               // [auto_drive] badas
    bool mock = false;
    int port = 47820;
    char host[64] = "127.0.0.1";
    int capture = 0;                // 0 auto (offscreen; Remix: main view), 1 offscreen, 2 main view, 3 off
    float mpb = kBadasMetresPerBlock;
    float camHeightM = 1.40f;       // above the car's ground, metres (BADAS's dashcams: 1.3-1.5 m)
    float camAhead = 0.03f;         // ahead of the drawn body's nose, blocks (outside the player's own car)
    float camPitchDeg = -3.0f;
    float hfovDeg = 90.0f;          // across, squashed to a square (in-game eval: 90 beat 75 on recall and false alarms)
    int mount = 1;                  // 1 windscreen (the player's own car left out of the pass), 0 just ahead of the nose
} g_set;

// GTA2DX9_BADAS_EVAL_CAMS=nose:75,windscreen:75,windscreen:90 (evaluation recordings only): every tick draws each of
// these dashcams and sends them all, tagged by their index (WireFrame.reserved[0]); the first is the link's own.
struct CamVariant { int mount; float hfov; };
std::vector<CamVariant> g_vars;
int g_curVar = 0;

std::atomic<bool> g_autoDrive{false};
std::atomic<bool> g_runReal{false};   // capture + socket wanted (the client thread watches it)
bool g_loaded = false;

// ------------------------------------------------------------------ shared state (lock)
std::mutex g_lock;
BadasOutput g_latest = {};
bool g_haveLatest = false;
ULONGLONG g_latestTick = 0;
double g_tGameNow = 0.0;              // the game clock, for BadasLatest
std::deque<std::vector<uint8_t>> g_pending;   // frame messages to send (header + RGB), oldest first
constexpr size_t kPendingMax = 8;
HANDLE g_wake = nullptr;
struct SentStamp { uint32_t seq; LARGE_INTEGER at; };
SentStamp g_sent[32] = {};
// counters (lock)
struct Stats {
    int captured = 0, sent = 0, droppedUnsent = 0, droppedNoSlot = 0, replies = 0, connects = 0, connectFails = 0;
    double rttSum = 0, rttMax = 0, serverSum = 0;
    double captureMsSum = 0, captureMsMax = 0, readMsSum = 0, readMsMax = 0;
    int captureN = 0, readN = 0;
    int tickNoCar = 0, tickNoView = 0, tickPaused = 0;   // dashcam ticks skipped, and why
} g_stats;

// ------------------------------------------------------------------ render-thread state
uint64_t g_frames = 0;                // rendered, unpaused frames in a level
long long g_lastTick = -1;            // floor(frames * 8 / 30) of the last dashcam tick
uint32_t g_seq = 0;
bool g_pendingCut = true;             // the next frame starts a new stream
bool g_lastValid = false;
float g_lastX = 0, g_lastY = 0, g_lastZ = 0;
double g_lastT = -1.0;
float g_speed = 0.0f;                 // blocks a second
int g_lastMode = -1;
BadasCar g_car;                       // the car of the tick being captured
bool g_wantMain = false;
LARGE_INTEGER g_qpf = {};

struct Pose { float x, y, z, heading, speed; int32_t damage; double t; uint32_t seq; uint32_t flags; uint32_t variant; };
Pose g_tickPose = {};

// D3D resources
IDirect3DDevice9* g_dev = nullptr;
IDirect3DSurface9* g_big = nullptr;
IDirect3DSurface9* g_bigDepth = nullptr;
IDirect3DStateBlock9* g_state = nullptr;
IDirect3DSurface9* g_savedRt = nullptr;
IDirect3DSurface9* g_savedDepth = nullptr;
bool g_resFailed = false;
struct Slot {
    IDirect3DSurface9* rt = nullptr;     // 128x128 render target
    IDirect3DSurface9* sys = nullptr;    // 128x128 system memory
    IDirect3DQuery9* query = nullptr;
    int state = 0;                       // 0 free, 1 waiting for the GPU
    int age = 0;                         // frames waited (no query: read after 2)
    Pose pose = {};
} g_slots[kSlots];
LARGE_INTEGER g_captureStart = {};

double MsSince(const LARGE_INTEGER& a) {
    LARGE_INTEGER b;
    QueryPerformanceCounter(&b);
    return 1000.0 * static_cast<double>(b.QuadPart - a.QuadPart) / static_cast<double>(g_qpf.QuadPart);
}

bool EnvOn(const char* name) {
    char b[8] = {};
    return GetEnvironmentVariableA(name, b, sizeof b) > 0 && b[0] == '1';
}

// ------------------------------------------------------------------ the shipped smoother (badas3.smoothing.RiskSmoother at 8 Hz)
struct Smoother {
    struct H { float raw, sm; };
    H hist[10];
    int n = 0;
    void Reset() { n = 0; }
    float Step(float raw) {
        if (n == 0) { Push(raw, raw); return raw; }
        const int look = (std::min)(3, n);
        float avg = 0;
        for (int i = n - look; i < n; ++i) avg += hist[i].raw;
        avg /= look;
        const bool spike = (raw - avg > 0.4f) && avg < 0.3f;
        const float base = spike ? avg + 0.15f : raw;
        const float prev = hist[n - 1].sm;
        const float a = (base > prev && base > 0.5f) ? 0.85f : ((prev > 0.5f && base < prev) ? 0.5f : 0.2f);
        float s = a * base + (1 - a) * prev;
        s = (std::max)(prev - 1.0f, (std::min)(s, prev + 1.0f));
        Push(raw, s);
        return s;
    }
    void Push(float raw, float sm) {
        if (n == 10) { memmove(hist, hist + 1, sizeof(H) * 9); n = 9; }
        hist[n++] = {raw, sm};
    }
} g_mockSmoother;

// ------------------------------------------------------------------ mock
struct PathPoint { float x, y; double t; };
std::vector<PathPoint> g_mockPath;    // the car's positions every 0.5 s (newest last)

// The nearest car ahead in the car's lane, blocks along its heading (1e9 when none). No C++ objects here: MSVC's
// __try cannot share a function with unwinding.
float NearestAhead(const Pose& p, const BadasCar& car, float fx, float fy, float lx, float ly) {
    float nearest = 1e9f;
    int guard = 0;
    GTA2_TRY {
        for (const uint8_t* v = game::VehicleListHead(); v && guard < 400; v = game::NextInList(v, game::kVehicleNext), ++guard) {
            if (v == car.vehicle) continue;
            float vx, vy, vz;
            if (!game::ReadPlacement(v, game::kVehiclePlacementPtr, &vx, &vy, &vz)) continue;
            if (std::fabs(vz - p.z) > 0.8f) continue;
            const float rx = vx - p.x, ry = vy - p.y;
            const float ahead = rx * fx + ry * fy, side = rx * lx + ry * ly;
            if (ahead < 0.3f || ahead > 15.0f || std::fabs(side) > 0.55f) continue;
            nearest = (std::min)(nearest, ahead);
        }
    } GTA2_EXCEPT { nearest = 1e9f; }
    return nearest;
}

int VehicleDamage(const void* vehicle) {
    int damage = 0;
    GTA2_TRY {
        if (game::PlausiblePointer(vehicle)) damage = *reinterpret_cast<const int16_t*>(static_cast<const uint8_t*>(vehicle) + 0x74);
    } GTA2_EXCEPT { damage = 0; }
    return damage;
}

void MockOutput(const Pose& p, const BadasCar& car) {
    const float fx = car.dirX, fy = car.dirY;           // forward, game frame
    const float lx = fy, ly = -fx;                      // left (y is south)
    const float nearest = NearestAhead(p, car, fx, fy, lx, ly);
    const float mpb = g_set.mpb;
    const float v = p.speed * mpb;                      // metres a second
    float q = 0.02f;
    if (nearest < 1e8f) {
        const float gap = (std::max)(0.0f, nearest - 1.0f) * mpb;   // bumper to bumper, one car length taken off
        const float ttc = v > 0.3f ? gap / v : 99.0f;
        q = 1.0f / (1.0f + std::exp(-(1.6f - ttc) * 3.0f));
        if (gap < 0.5f && v > 1.0f) q = 1.0f;
        q = (std::max)(q, 0.02f);
    }
    BadasOutput o = {};
    o.seq = p.seq;
    o.t_game = p.t;
    o.risk_q = q;
    o.risk_smoothed = g_mockSmoother.Step(q);
    o.alert = o.risk_smoothed >= 0.75f ? 1 : 0;
    o.speed_mps = v;
    o.n_modes = 6;
    o.n_steps = 64;
    o.dt = 0.1f;
    static const float kCurv[6] = {0.0f, 0.015f, -0.015f, 0.05f, -0.05f, 0.0f};
    static const float kProb[6] = {0.55f, 0.12f, 0.12f, 0.06f, 0.06f, 0.09f};
    for (int m = 0; m < 6; ++m) {
        o.mode_prob[m] = kProb[m];
        float x = 0, y = 0, h = 0, vv = v;
        for (int i = 0; i < 64; ++i) {
            if (m == 5) vv = (std::max)(0.0f, vv - 4.0f * 0.1f);   // the braking mode
            const float ds = vv * 0.1f;
            h += kCurv[m] * ds;
            x += ds * std::cos(h);
            y += ds * std::sin(h);
            o.traj[m][i][0] = x;
            o.traj[m][i][1] = y;
        }
    }
    o.best_mode = 0;
    // the past path, in the ego frame (metres), newest first
    if (g_mockPath.empty() || p.t - g_mockPath.back().t >= 0.5) {
        g_mockPath.push_back({p.x, p.y, p.t});
        if (g_mockPath.size() > 128) g_mockPath.erase(g_mockPath.begin());
    }
    int n = 0;
    o.long_path[n][0] = 0; o.long_path[n][1] = 0; ++n;
    for (int i = static_cast<int>(g_mockPath.size()) - 1; i >= 0 && n < 128; --i) {
        const float rx = g_mockPath[i].x - p.x, ry = g_mockPath[i].y - p.y;
        if (rx == 0 && ry == 0 && n == 1) continue;
        o.long_path[n][0] = (rx * fx + ry * fy) * mpb;
        o.long_path[n][1] = (rx * lx + ry * ly) * mpb;
        ++n;
    }
    o.n_long = n;
    o.metres_per_block = mpb;
    std::lock_guard<std::mutex> lock(g_lock);
    g_latest = o;
    g_haveLatest = true;
    g_latestTick = GetTickCount64();
}

// ------------------------------------------------------------------ D3D resources
void ReleaseAll() {
    auto rel = [](auto*& p) { if (p) { p->Release(); p = nullptr; } };
    rel(g_big); rel(g_bigDepth); rel(g_state); rel(g_savedRt); rel(g_savedDepth);
    for (Slot& s : g_slots) { rel(s.rt); rel(s.sys); rel(s.query); s.state = 0; }
    g_dev = nullptr;
}

bool EnsureResources(IDirect3DDevice9* device) {
    if (g_dev == device && g_big && g_slots[0].rt) return true;
    if (g_resFailed) return false;
    if (g_dev && g_dev != device) {     // a new device: the old one's resources are gone with it
        g_big = g_bigDepth = nullptr; g_state = nullptr; g_savedRt = g_savedDepth = nullptr;
        for (Slot& s : g_slots) { s.rt = s.sys = nullptr; s.query = nullptr; s.state = 0; }
    }
    g_dev = device;
    bool ok = SUCCEEDED(device->CreateRenderTarget(kBig, kBig, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &g_big, nullptr)) &&
              SUCCEEDED(device->CreateDepthStencilSurface(kBig, kBig, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, TRUE, &g_bigDepth, nullptr)) &&
              SUCCEEDED(device->CreateStateBlock(D3DSBT_ALL, &g_state));
    for (Slot& s : g_slots) {
        if (!ok) break;
        ok = SUCCEEDED(device->CreateRenderTarget(kSmall, kSmall, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &s.rt, nullptr)) &&
             SUCCEEDED(device->CreateOffscreenPlainSurface(kSmall, kSmall, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &s.sys, nullptr));
        if (ok && FAILED(device->CreateQuery(D3DQUERYTYPE_EVENT, &s.query))) s.query = nullptr;   // then: read after 2 frames
    }
    if (!ok) {
        Log("badas: the dashcam targets could not be made (256/128 A8R8G8B8): no capture");
        ReleaseAll();
        g_resFailed = true;
        return false;
    }
    Log("badas: dashcam targets ready (%dx%d -> %dx%d, %d readback slots, event queries %s)", kBig, kBig, kSmall, kSmall, kSlots,
        g_slots[0].query ? "yes" : "no (fixed 2-frame delay)");
    return true;
}

// Queue a frame message (newest wins).
void Enqueue(const Pose& p, const uint8_t* bgra, int pitch) {
    std::vector<uint8_t> msg(sizeof(WireFrame) + kSmall * kSmall * 3);
    WireFrame h = {};
    h.magic = kMagicFrame;
    h.headerBytes = sizeof(WireFrame);
    h.seq = p.seq;
    h.flags = p.flags;
    h.tGame = p.t;
    h.w = kSmall; h.h = kSmall;
    h.x = p.x; h.y = p.y; h.z = p.z;
    h.heading = p.heading;
    h.speed = p.speed;
    h.metresPerBlock = g_set.mpb;
    h.damage = p.damage;
    h.reserved[0] = p.variant;
    memcpy(msg.data(), &h, sizeof h);
    uint8_t* d = msg.data() + sizeof h;
    for (int y = 0; y < kSmall; ++y) {
        const uint8_t* s = bgra + y * pitch;
        for (int x = 0; x < kSmall; ++x, s += 4, d += 3) { d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; }
    }
    std::lock_guard<std::mutex> lock(g_lock);
    const size_t keep = g_vars.empty() ? 1 : kPendingMax;   // the link: the newest frame only; evaluation: every camera's
    if (g_pending.size() >= keep) {
        ++g_stats.droppedUnsent;
        g_pending.pop_front();
        // the dropped frame breaks the 8 Hz series: the server restarts at this one
        reinterpret_cast<WireFrame*>(msg.data())->flags |= kFlagCut;
    }
    g_pending.push_back(std::move(msg));
    ++g_stats.captured;
    if (g_wake) SetEvent(g_wake);
}

void PollSlots(IDirect3DDevice9* device) {
    for (Slot& s : g_slots) {
        if (s.state != 1) continue;
        ++s.age;
        bool done;
        // no flush, just ask; and never in the frame after the draw (wined3d's copy then waited on the frame in flight)
        if (s.query) done = s.age >= 2 && s.query->GetData(nullptr, 0, 0) == S_OK;
        else done = s.age >= 2;
        if (!done && s.age > 30) done = true;                         // never hold a slot for ever
        if (!done) continue;
        LARGE_INTEGER a;
        QueryPerformanceCounter(&a);
        D3DLOCKED_RECT lr = {};
        if (SUCCEEDED(device->GetRenderTargetData(s.rt, s.sys)) && SUCCEEDED(s.sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
            Enqueue(s.pose, static_cast<const uint8_t*>(lr.pBits), lr.Pitch);
            s.sys->UnlockRect();
        }
        s.state = 0;
        const double ms = MsSince(a);
        std::lock_guard<std::mutex> lock(g_lock);
        g_stats.readMsSum += ms; g_stats.readMsMax = (std::max)(g_stats.readMsMax, ms); ++g_stats.readN;
    }
}

Slot* FreeSlot() {
    for (Slot& s : g_slots) if (s.state == 0) return &s;
    return nullptr;
}

void QueueSlot(IDirect3DDevice9* device, IDirect3DSurface9* src, const RECT* srcRect) {
    Slot* s = FreeSlot();
    if (!s) { std::lock_guard<std::mutex> lock(g_lock); ++g_stats.droppedNoSlot; g_pendingCut = true; return; }
    if (FAILED(device->StretchRect(src, srcRect, s->rt, nullptr, D3DTEXF_LINEAR))) return;
    if (s->query) s->query->Issue(D3DISSUE_END);
    s->state = 1;
    s->age = 0;
    s->pose = g_tickPose;
    s->pose.variant = static_cast<uint32_t>(g_curVar);
}

// ------------------------------------------------------------------ client thread
bool SendAll(SOCKET s, const uint8_t* p, size_t n) {
    while (n > 0) {
        const int k = send(s, reinterpret_cast<const char*>(p), static_cast<int>((std::min)(n, size_t(1) << 20)), 0);
        if (k <= 0) return false;
        p += k; n -= static_cast<size_t>(k);
    }
    return true;
}

SOCKET Connect() {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return s;
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<u_short>(g_set.port));
    a.sin_addr.s_addr = inet_addr(g_set.host);
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a);
    fd_set w, e;
    FD_ZERO(&w); FD_SET(s, &w); FD_ZERO(&e); FD_SET(s, &e);
    timeval tv = {0, 300000};
    if (select(0, nullptr, &w, &e, &tv) <= 0 || FD_ISSET(s, &e) || !FD_ISSET(s, &w)) { closesocket(s); return INVALID_SOCKET; }
    int err = 0, len = sizeof err;
    getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len);
    if (err) { closesocket(s); return INVALID_SOCKET; }
    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
    BOOL one = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
    DWORD to = 500;
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&to), sizeof to);
    return s;
}

void TakeOutput(const WireOutput& w) {
    BadasOutput o = {};
    o.seq = w.seq;
    o.t_game = w.tGame;
    o.risk_q = w.riskQ;
    o.risk_smoothed = w.riskSmoothed;
    o.alert = w.alert ? 1 : 0;
    o.speed_mps = w.speedMps;
    o.n_modes = (std::max)(0, (std::min)(6, static_cast<int>(w.nModes)));
    o.n_steps = (std::max)(0, (std::min)(64, static_cast<int>(w.nSteps)));
    o.dt = w.dt;
    memcpy(o.mode_prob, w.modeProb, sizeof o.mode_prob);
    o.best_mode = (std::max)(0, (std::min)(5, static_cast<int>(w.bestMode)));
    memcpy(o.traj, w.traj, sizeof o.traj);
    o.n_long = (std::max)(0, (std::min)(128, static_cast<int>(w.nLong)));
    memcpy(o.long_path, w.longPath, sizeof o.long_path);
    o.metres_per_block = w.metresPerBlock > 0 ? w.metresPerBlock : g_set.mpb;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    std::lock_guard<std::mutex> lock(g_lock);
    g_latest = o;
    g_haveLatest = true;
    g_latestTick = GetTickCount64();
    ++g_stats.replies;
    g_stats.serverSum += w.serverMs;
    const SentStamp& st = g_sent[w.seq % 32];
    if (st.seq == w.seq && st.at.QuadPart) {
        const double rtt = 1000.0 * static_cast<double>(now.QuadPart - st.at.QuadPart) / static_cast<double>(g_qpf.QuadPart);
        g_stats.rttSum += rtt;
        g_stats.rttMax = (std::max)(g_stats.rttMax, rtt);
    }
}

void ClientThread() {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { Log("badas: WSAStartup failed: no link"); return; }
    SOCKET s = INVALID_SOCKET;
    ULONGLONG nextTry = 0, connectedAt = 0;
    int failLogs = 0, refusedLogs = 0, answersThisLink = 0;
    std::vector<uint8_t> rx, msg;
    rx.reserve(sizeof(WireOutput) * 4);
    for (;;) {
        if (!g_runReal.load()) {
            if (s != INVALID_SOCKET) { closesocket(s); s = INVALID_SOCKET; Log("badas: link closed (off)"); }
            WaitForSingleObject(g_wake, 200);
            continue;
        }
        if (s == INVALID_SOCKET) {
            const ULONGLONG now = GetTickCount64();
            if (now < nextTry) { WaitForSingleObject(g_wake, 100); continue; }
            s = Connect();
            if (s == INVALID_SOCKET) {
                nextTry = now + 1000;
                std::lock_guard<std::mutex> lock(g_lock);
                ++g_stats.connectFails;
                if (failLogs < 5 || (failLogs % 60) == 0)
                    Log("badas: no server at %s:%d yet (tools/badas_drive/server.py); retrying every second", g_set.host, g_set.port);
                ++failLogs;
                continue;
            }
            rx.clear();
            failLogs = 0;
            connectedAt = GetTickCount64();
            answersThisLink = 0;
            {
                std::lock_guard<std::mutex> lock(g_lock);
                ++g_stats.connects;
                g_pendingCut = true;
            }
            if (refusedLogs == 0) Log("badas: connected to %s:%d", g_set.host, g_set.port);
        }
        bool have = false;
        {
            std::lock_guard<std::mutex> lock(g_lock);
            if (!g_pending.empty()) { msg.swap(g_pending.front()); g_pending.pop_front(); have = true; }
        }
        if (have) {
            const WireFrame* h = reinterpret_cast<const WireFrame*>(msg.data());
            LARGE_INTEGER at;
            QueryPerformanceCounter(&at);
            if (!SendAll(s, msg.data(), msg.size())) {
                Log("badas: send failed (%d): reconnecting", WSAGetLastError());
                closesocket(s); s = INVALID_SOCKET; nextTry = GetTickCount64() + 500;
                continue;
            }
            std::lock_guard<std::mutex> lock(g_lock);
            g_sent[h->seq % 32] = {h->seq, at};
            ++g_stats.sent;
        }
        // answers
        fd_set r;
        FD_ZERO(&r); FD_SET(s, &r);
        timeval tv = {0, have ? 0 : 5000};
        const int ready = select(0, &r, nullptr, nullptr, &tv);
        if (ready > 0) {
            char buf[16384];
            const int k = recv(s, buf, sizeof buf, 0);
            if (k <= 0) {
                closesocket(s); s = INVALID_SOCKET;
                if (answersThisLink == 0 && GetTickCount64() - connectedAt < 2000) {
                    // closed at once with nothing said: the server refuses us (server.py --single with another game on it)
                    nextTry = GetTickCount64() + 5000;
                    if (refusedLogs++ % 12 == 0)
                        Log("badas: the server at %s:%d closed the link at once (another game on this port with --single?): "
                            "retrying every 5 s; give this game its own server and badas_port", g_set.host, g_set.port);
                } else {
                    Log("badas: server closed the link: reconnecting");
                    nextTry = GetTickCount64() + 500;
                }
                continue;
            }
            rx.insert(rx.end(), buf, buf + k);
            while (rx.size() >= 8) {
                uint32_t magic, bytes;
                memcpy(&magic, rx.data(), 4);
                memcpy(&bytes, rx.data() + 4, 4);
                if (magic != kMagicOutput || bytes < sizeof(WireOutput) || bytes > (1u << 20)) {
                    Log("badas: bad answer (magic %08X, %u bytes): reconnecting", magic, bytes);
                    closesocket(s); s = INVALID_SOCKET; rx.clear();
                    break;
                }
                if (rx.size() < bytes) break;
                WireOutput w;
                memcpy(&w, rx.data(), sizeof w);
                TakeOutput(w);
                ++answersThisLink;
                refusedLogs = 0;
                rx.erase(rx.begin(), rx.begin() + bytes);
            }
        } else if (!have) {
            WaitForSingleObject(g_wake, 5);
        }
    }
}

void StartClient() {
    static bool started = false;
    if (started) return;
    started = true;
    g_wake = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    std::thread(ClientThread).detach();
}

void LogStats() {
    Stats s;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        s = g_stats;
        g_stats = Stats{};
    }
    BadasOutput o;
    if (BadasLatest(&o)) {
        const int b = o.best_mode;
        const int last = (std::max)(0, o.n_steps - 1);
        Log("badas: latest%s: frame %u t %.2f risk q %.3f smoothed %.3f alert %d | speed %.1f m/s | mode %d (p %.2f) ends at "
            "%.1f m ahead %.1f m left | long path %d points", g_set.mock ? " (mock)" : "", o.seq, o.t_game, o.risk_q, o.risk_smoothed,
            o.alert, o.speed_mps, b, o.mode_prob[b], o.traj[b][last][0], o.traj[b][last][1], o.n_long);
    }
    if (g_set.mock) return;
    Log("badas: 10 s: captured %d sent %d answers %d | skipped: not driving %d, no 3D view %d | dropped unsent %d no-slot %d | "
        "capture %.2f ms avg %.2f max | readback %.2f ms avg %.2f max | round trip %.1f ms avg %.1f max (server %.1f) | "
        "connects %d fails %d",
        s.captured, s.sent, s.replies, s.tickNoCar, s.tickNoView, s.droppedUnsent, s.droppedNoSlot,
        s.captureN ? s.captureMsSum / s.captureN : 0.0,
        s.captureMsMax, s.readN ? s.readMsSum / s.readN : 0.0, s.readMsMax, s.replies ? s.rttSum / s.replies : 0.0, s.rttMax,
        s.replies ? s.serverSum / s.replies : 0.0, s.connects, s.connectFails);
}

}  // namespace

// ------------------------------------------------------------------ public
void BadasLoad(const char* ini) {
    QueryPerformanceFrequency(&g_qpf);
    g_set.ini = GetPrivateProfileIntA("auto_drive", "badas", 0, ini) != 0 || EnvOn("GTA2DX9_BADAS");
    g_set.mock = GetPrivateProfileIntA("auto_drive", "badas_mock", 0, ini) != 0 || EnvOn("GTA2DX9_BADAS_MOCK");
    g_set.port = GetPrivateProfileIntA("auto_drive", "badas_port", 47820, ini);
    char b[64] = {};
    if (GetEnvironmentVariableA("GTA2DX9_BADAS_PORT", b, sizeof b) > 0) g_set.port = atoi(b);
    GetPrivateProfileStringA("auto_drive", "badas_host", "127.0.0.1", g_set.host, sizeof g_set.host, ini);
    GetPrivateProfileStringA("auto_drive", "badas_capture", "auto", b, sizeof b, ini);
    GetEnvironmentVariableA("GTA2DX9_BADAS_CAPTURE", b, sizeof b);   // overrides the ini when set
    g_set.capture = !_stricmp(b, "offscreen") ? 1 : (!_stricmp(b, "mainview") ? 2 : (!_stricmp(b, "off") ? 3 : 0));
    auto readF = [&](const char* key, float def) {
        char v[32] = {};
        GetPrivateProfileStringA("auto_drive", key, "", v, sizeof v, ini);
        return v[0] ? static_cast<float>(atof(v)) : def;
    };
    g_set.mpb = (std::max)(1.0f, (std::min)(10.0f, readF("metres_per_block", kBadasMetresPerBlock)));
    g_set.camHeightM = (std::max)(0.5f, (std::min)(3.0f, readF("badas_cam_height_m", 1.40f)));
    g_set.camAhead = (std::max)(-0.5f, (std::min)(1.0f, readF("badas_cam_ahead", 0.03f)));
    g_set.camPitchDeg = (std::max)(-30.0f, (std::min)(30.0f, readF("badas_cam_pitch", -3.0f)));
    g_set.hfovDeg = (std::max)(30.0f, (std::min)(120.0f, readF("badas_hfov", 90.0f)));
    GetPrivateProfileStringA("auto_drive", "badas_cam_mount", "windscreen", b, sizeof b, ini);
    g_set.mount = !_stricmp(b, "nose") ? 0 : 1;
    char ev[256] = {};
    if (GetEnvironmentVariableA("GTA2DX9_BADAS_EVAL_CAMS", ev, sizeof ev) > 0) {
        for (char* tok = strtok(ev, ","); tok && g_vars.size() < 4; tok = strtok(nullptr, ",")) {
            CamVariant v = {_strnicmp(tok, "nose", 4) ? 1 : 0, g_set.hfovDeg};
            if (const char* c = strchr(tok, ':')) v.hfov = (std::max)(30.0f, (std::min)(120.0f, static_cast<float>(atof(c + 1))));
            g_vars.push_back(v);
        }
        for (size_t i = 0; i < g_vars.size(); ++i)
            Log("badas: evaluation camera %zu: %s, %.0f deg across", i, g_vars[i].mount ? "windscreen" : "nose", g_vars[i].hfov);
    }
    if (g_set.port <= 0 || g_set.port > 65535) g_set.port = 47820;
    g_loaded = true;
    static const char* kCap[] = {"auto", "offscreen", "mainview", "off"};
    Log("badas: [auto_drive] badas=%d mock=%d port %d capture %s | dashcam on the %s, %.2f m up (%.2f block ahead with the nose mount), "
        "pitch %.1f, %.0f deg across | %.2f m a block", g_set.ini ? 1 : 0, g_set.mock ? 1 : 0, g_set.port, kCap[g_set.capture],
        g_set.mount ? "windscreen (own car hidden)" : "nose", g_set.camHeightM, g_set.camAhead,
        g_set.camPitchDeg, g_set.hfovDeg, g_set.mpb);
}

void BadasSetAutoDrive(bool on) {
    if (g_autoDrive.exchange(on) != on) Log("badas: Auto Drive %s", on ? "on: the safety link runs" : "off");
}

bool BadasActive() { return g_loaded && (g_set.ini || g_autoDrive.load()); }
bool BadasMockMode() { return g_set.mock; }
float BadasMetresPerBlock() { return g_set.mpb; }

bool BadasFrame(IDirect3DDevice9* device, bool inLevel, bool paused, bool street, bool remix, bool firstPerson,
                const BadasCar& car) {
    g_wantMain = false;
    const bool active = BadasActive();
    g_runReal.store(active && !g_set.mock && g_set.capture != 3);
    if (active && !g_set.mock) StartClient();
    {
        static ULONGLONG lastStats = 0;
        const ULONGLONG now = GetTickCount64();
        if (active && now - lastStats >= 10000) { if (lastStats) LogStats(); lastStats = now; }
    }
    if (!active || !inLevel) {
        g_pendingCut = true;
        g_lastValid = false;
        return false;
    }
    if (paused) { g_pendingCut = true; return false; }
    ++g_frames;
    const double t = static_cast<double>(g_frames) / kGameFps;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_tGameNow = t;
    }
    const long long tick = static_cast<long long>(std::floor(static_cast<double>(g_frames) * kRate / kGameFps));
    if (tick == g_lastTick) return false;
    g_lastTick = tick;
    if (!car.valid) {
        g_pendingCut = true; g_lastValid = false;
        std::lock_guard<std::mutex> lock(g_lock);
        ++g_stats.tickNoCar;
        return false;
    }

    // the car's speed from its positions a tick apart; a jump (warp, respawn) or a gap cuts the stream
    float speed = g_speed;
    if (g_lastValid && g_lastT > 0) {
        const double dt = t - g_lastT;
        const float dx = car.x - g_lastX, dy = car.y - g_lastY, dz = car.z - g_lastZ;
        const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (dt > 0.2 || d > 2.5f) g_pendingCut = true;
        else if (dt > 0) speed = static_cast<float>(d / dt);
    } else {
        g_pendingCut = true;
        speed = 0.0f;
    }
    g_speed = speed;
    g_lastValid = true;
    g_lastX = car.x; g_lastY = car.y; g_lastZ = car.z; g_lastT = t;
    g_car = car;

    const int damage = VehicleDamage(car.vehicle);

    // which capture
    int mode = 0;   // 0 none, 1 offscreen, 2 main view
    if (!g_set.mock) {
        const int want = g_set.capture == 0 ? (remix ? 2 : 1) : g_set.capture;
        if (want == 1 && street && !remix) mode = 1;
        else if (want == 2 && firstPerson) mode = 2;
        else if (want == 1 && street && remix) mode = 2 * (firstPerson ? 1 : 0);   // never a second world pass under Remix
    }
    if (mode != g_lastMode) { g_pendingCut = true; g_lastMode = mode; }

    Pose p = {};
    p.x = car.x; p.y = car.y; p.z = car.z;
    p.heading = std::atan2(car.dirY, car.dirX);
    p.speed = speed;
    p.damage = damage;
    p.t = t;
    p.seq = ++g_seq;
    p.flags = kFlagInVehicle | (remix ? kFlagRemix : 0u) | (mode == 2 ? kFlagMainView : 0u);

    if (g_set.mock) {
        MockOutput(p, car);
        return false;
    }
    if (mode == 0 || !device || !EnsureResources(device)) {
        g_pendingCut = true;
        std::lock_guard<std::mutex> lock(g_lock);
        ++g_stats.tickNoView;
        return false;
    }
    if (g_pendingCut) { p.flags |= kFlagCut; g_pendingCut = false; }
    g_tickPose = p;
    if (mode == 2) { g_wantMain = true; return false; }
    return true;
}

int BadasCameraCount() { return g_vars.empty() ? 1 : static_cast<int>(g_vars.size()); }
void BadasSelectCamera(int i) { g_curVar = g_vars.empty() ? 0 : (std::max)(0, (std::min)(static_cast<int>(g_vars.size()) - 1, i)); }
bool BadasHideOwnCar() { return (g_vars.empty() ? g_set.mount : g_vars[g_curVar].mount) == 1 && g_car.haveCabin; }

void BadasDashcamCamera(float eye[3], float* yaw, float* pitch, float* fovY, int width, int height) {
    const BadasCar& c = g_car;
    const int mount = g_vars.empty() ? g_set.mount : g_vars[g_curVar].mount;
    const float hfov = g_vars.empty() ? g_set.hfovDeg : g_vars[g_curVar].hfov;
    float up = g_set.camHeightM / g_set.mpb;
    float ahead = c.nose + g_set.camAhead;
    if (mount == 1 && c.haveCabin) {
        // behind the glass at the mirror, the way a dashcam is mounted: just behind the windscreen's base line, under the roof
        ahead = c.windscreen - 0.06f;
        up = (std::min)(up, c.roof - 0.04f);
    }
    const float gx = c.x + c.dirX * ahead, gy = c.y + c.dirY * ahead;
    eye[0] = gx;
    eye[1] = c.z + up;
    eye[2] = static_cast<float>(gta2::kMapHeight) - gy;
    *yaw = std::atan2(c.dirX, -c.dirY);
    *pitch = g_set.camPitchDeg * 3.14159265f / 180.0f;
    const float aspect = static_cast<float>(width) / static_cast<float>((std::max)(1, height));
    *fovY = 2.0f * std::atan(std::tan(hfov * 0.5f * 3.14159265f / 180.0f) / aspect);
}

bool BadasBeginCapture(IDirect3DDevice9* device) {
    if (!device || device != g_dev || !g_big || !g_state) return false;
    if (!FreeSlot()) { std::lock_guard<std::mutex> lock(g_lock); ++g_stats.droppedNoSlot; g_pendingCut = true; return false; }
    QueryPerformanceCounter(&g_captureStart);
    g_state->Capture();
    device->GetRenderTarget(0, &g_savedRt);
    device->GetDepthStencilSurface(&g_savedDepth);
    device->SetRenderTarget(0, g_big);
    device->SetDepthStencilSurface(g_bigDepth);
    device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, D3DCOLOR_XRGB(0, 0, 0), 1.0f, 0);
    return true;
}

void BadasEndCapture(IDirect3DDevice9* device) {
    if (!device || !g_savedRt) return;
    device->SetRenderTarget(0, g_savedRt);
    device->SetDepthStencilSurface(g_savedDepth);
    g_state->Apply();
    g_savedRt->Release(); g_savedRt = nullptr;
    if (g_savedDepth) { g_savedDepth->Release(); g_savedDepth = nullptr; }
    QueueSlot(device, g_big, nullptr);
    const double ms = MsSince(g_captureStart);
    std::lock_guard<std::mutex> lock(g_lock);
    g_stats.captureMsSum += ms; g_stats.captureMsMax = (std::max)(g_stats.captureMsMax, ms); ++g_stats.captureN;
}

bool BadasWantsMainView() { return g_wantMain; }

void BadasCaptureMainView(IDirect3DDevice9* device) {
    if (!g_wantMain || !device || device != g_dev) return;
    g_wantMain = false;
    LARGE_INTEGER a;
    QueryPerformanceCounter(&a);
    IDirect3DSurface9* back = nullptr;
    if (FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back)) || !back) return;
    QueueSlot(device, back, nullptr);
    back->Release();
    const double ms = MsSince(a);
    std::lock_guard<std::mutex> lock(g_lock);
    g_stats.captureMsSum += ms; g_stats.captureMsMax = (std::max)(g_stats.captureMsMax, ms); ++g_stats.captureN;
}

void BadasReleaseDevice() { ReleaseAll(); }

void BadasPoll(IDirect3DDevice9* device) {
    if (device && device == g_dev && g_runReal.load()) PollSlots(device);
}

}  // namespace gta2dx9

bool BadasLatest(BadasOutput* out) {
    using namespace gta2dx9;
    if (!out) return false;
    std::lock_guard<std::mutex> lock(g_lock);
    if (!g_haveLatest || !BadasActive()) return false;
    if (GetTickCount64() - g_latestTick > 500) return false;
    if (g_tGameNow - g_latest.t_game > 0.5 + 0.25) return false;   // the answer's frame is older than 0.5 s of game (+ latency)
    *out = g_latest;
    return true;
}
