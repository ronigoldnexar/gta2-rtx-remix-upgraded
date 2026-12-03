#include "remix_api.h"

#include "log.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

namespace gta2dx9 {

namespace {
void ApplyLightSampling();   // below, once RemixSetConfig is in reach
}  // namespace

namespace {

// The same list, in the same order, that renderer.cpp uses to find Direct3D 9.
// The renamed copy comes first because that is the one deploy.bat leaves for us;
// a plain "d3d9.dll" here means either an unrenamed Remix install or the system
// library, and the export check below tells those apart.
const char* const kBridgeModules[] = {"d3d9_remix.dll", "d3d9.dll"};

bool               g_available = false;
bool               g_atmosphere = false;
remixapi_Interface g_interface = {};
char               g_status[160] = "not initialised";
int                g_attempts = 0;

// The bridge server is a separate process that finishes starting only after the
// game has pumped messages for a moment, so an early failure is not final. It
// is not worth retrying forever either - a stock d3d9.dll will never grow the
// export.
const int kMaxAttempts = 600;

// Which Remix API function table the bridge handed back.
//
// The bridge client never checks the version it is asked for: it answers
// success and fills its own remixapi_Interface by field name, laid out however
// the header it was compiled against lays it out. Three layouts are out there,
// and read through the wrong one every call lands in a different function -
// on stock NVIDIA Remix, SetConfigVariable runs dxvk_RegisterD3D9Device and
// CreateLight runs DestroyLight with one argument too many, which unbalances
// the __stdcall stack and takes the game down.
//
// The light structs themselves are compatible across all three: the fork only
// appends isDynamic and ignoreViewModel to remixapi_LightInfo, which a stock
// bridge does not serialise, and the sphere and distant extensions and their
// sType values are identical. So what differs is only where the four entry
// points this renderer calls sit, and that is recognisable: the bridge fills a
// fixed set of slots and leaves the rest null, and the pattern of filled slots
// 1..13 differs between every layout. Slot 0, Shutdown, is null in all of them.
struct TableLayout {
    const char* name;
    unsigned filled;  // bit n set: slot n is filled by this layout's bridge
    int createLight, destroyLight, drawLightInstance, setConfigVariable;
    // Whether the runtime behind it has the rtx.atmosphere.* sky the day/night
    // clock drives. Remix Plus does; NVIDIA's own renders no sky of its own.
    bool atmosphere;
    // Slots of CreateMaterial, CreateMesh, DrawInstance and DestroyMesh, or -1 where
    // this layout's positions are not known.
    int createMaterial, createMesh, drawInstance, destroyMesh;
};

constexpr unsigned Slots(std::initializer_list<int> slots) {
    unsigned mask = 0;
    for (int slot : slots) mask |= 1u << slot;
    return mask;
}

const TableLayout kLayouts[] = {
    // This header: Remix Plus 1.5.0 and newer. Slots 4, 6, 9 are
    // CreateMeshBatched, SetupCamera and CreateLightBatched, never filled.
    {"Remix Plus 1.5+, API 0.1000", Slots({1, 2, 3, 5, 7, 8, 10, 11, 12}), 8, 10, 11, 12, true,
     1, 3, 7, 5},
    // NVIDIA's own, API 0.6.x: no batched entry points, SetupCamera at 5.
    {"NVIDIA RTX Remix, API 0.6", Slots({1, 2, 3, 4, 6, 7, 8, 9, 10, 11, 12}), 7, 8, 9, 10,
     false, -1, -1, -1, -1},
    // Remix Plus 1.4.x, API 0.6.3: SetCameraMediumMaterial still at 7.
    {"Remix Plus 1.4, API 0.6", Slots({1, 2, 3, 5, 8, 9, 11, 12, 13}), 9, 11, 12, 13, true,
     -1, -1, -1, -1},
};
constexpr int kProbedSlots = 14;

void SetStatus(const char* format, ...) {
    va_list args;
    va_start(args, format);
    _vsnprintf(g_status, sizeof(g_status) - 1, format, args);
    va_end(args);
    g_status[sizeof(g_status) - 1] = '\0';
}

}  // namespace

bool RemixApiInit() {
    if (g_available) return true;
    if (g_attempts >= kMaxAttempts) return false;
    ++g_attempts;

    // GetModuleHandle rather than LoadLibrary: the renderer's device has already
    // been created through one of these, and loading a second copy would
    // initialise an API that is not driving that device.
    HMODULE module = nullptr;
    const char* moduleName = nullptr;
    for (const char* name : kBridgeModules) {
        module = GetModuleHandleA(name);
        if (module) {
            moduleName = name;
            break;
        }
    }
    if (!module) {
        SetStatus("no Direct3D 9 module loaded yet");
        return false;
    }

    using InitFn = remixapi_ErrorCode(REMIXAPI_PTR*)(const remixapi_InitializeLibraryInfo*,
                                                     remixapi_Interface*);
    const auto initialize =
        reinterpret_cast<InitFn>(GetProcAddress(module, "remixapi_InitializeLibrary"));
    if (!initialize) {
        // The ordinary case for a stock system d3d9.dll. Stop asking.
        g_attempts = kMaxAttempts;
        SetStatus("%s exports no remixapi_InitializeLibrary (not running under Remix)", moduleName);
        Log("remix: %s", g_status);
        return false;
    }

    const remixapi_InitializeLibraryInfo info = {
        REMIXAPI_STRUCT_TYPE_INITIALIZE_LIBRARY_INFO, nullptr,
        REMIXAPI_VERSION_MAKE(REMIXAPI_VERSION_MAJOR, REMIXAPI_VERSION_MINOR,
                              REMIXAPI_VERSION_PATCH)};

    // Room past the end of our own table: a bridge built against a longer one
    // writes all of it, and that must land here rather than on the stack.
    struct {
        remixapi_Interface table;
        void* spare[64];
    } candidate = {};
    const remixapi_ErrorCode rc = initialize(&info, &candidate.table);
    // The bridge client answers NOT_INITIALIZED for one reason only: the API is
    // switched off in .trex\bridge.conf, which it is by default. That is a
    // setting, not a bridge still starting up, so asking again cannot help.
    if (rc == REMIXAPI_ERROR_CODE_NOT_INITIALIZED) {
        g_attempts = kMaxAttempts;
        SetStatus("%s: Remix API is switched off - set exposeRemixApi = True in "
                  ".trex\\bridge.conf", moduleName);
        Log("remix: %s", g_status);
        return false;
    }
    if (rc != REMIXAPI_ERROR_CODE_SUCCESS) {
        SetStatus("%s: remixapi_InitializeLibrary failed (code %d)", moduleName,
                  static_cast<int>(rc));
        if (g_attempts == 1) Log("remix: %s", g_status);
        return false;
    }

    // Work out whose table this is from the slots the bridge filled, and take
    // the four entry points from where that layout keeps them. See kLayouts.
    void* const* slots = reinterpret_cast<void* const*>(&candidate.table);
    unsigned filled = 0;
    for (int i = 1; i < kProbedSlots; ++i) {
        if (slots[i]) filled |= 1u << i;
    }
    const TableLayout* layout = nullptr;
    for (const TableLayout& known : kLayouts) {
        if (known.filled == filled) layout = &known;
    }
    if (!layout) {
        // A table we do not recognise is one whose every call might land in the
        // wrong function. Run without lights rather than find out.
        g_attempts = kMaxAttempts;
        SetStatus("%s: unrecognised Remix API table (slots %04X); lights off", moduleName,
                  filled);
        Log("remix: %s", g_status);
        return false;
    }

    remixapi_Interface mapped = {};
    mapped.Shutdown = reinterpret_cast<PFN_remixapi_Shutdown>(slots[0]);
    mapped.CreateLight = reinterpret_cast<PFN_remixapi_CreateLight>(slots[layout->createLight]);
    mapped.DestroyLight = reinterpret_cast<PFN_remixapi_DestroyLight>(slots[layout->destroyLight]);
    mapped.DrawLightInstance =
        reinterpret_cast<PFN_remixapi_DrawLightInstance>(slots[layout->drawLightInstance]);
    mapped.SetConfigVariable =
        reinterpret_cast<PFN_remixapi_SetConfigVariable>(slots[layout->setConfigVariable]);

    if (layout->createMaterial >= 0) {
        mapped.CreateMaterial =
            reinterpret_cast<PFN_remixapi_CreateMaterial>(slots[layout->createMaterial]);
        mapped.CreateMesh = reinterpret_cast<PFN_remixapi_CreateMesh>(slots[layout->createMesh]);
        mapped.DrawInstance =
            reinterpret_cast<PFN_remixapi_DrawInstance>(slots[layout->drawInstance]);
        // Only where the layout is known: it lets the car mesh cache let go of meshes
        // it has not asked for in a while instead of filling up. See CarMeshFor.
        if (layout->destroyMesh >= 0) {
            mapped.DestroyMesh =
                reinterpret_cast<PFN_remixapi_DestroyMesh>(slots[layout->destroyMesh]);
        }
    }

    // WEATHER-V2: the fork's game-value store (remixapi_SetGameValue / GetGameValue), which
    // the runtime's weather blender reads (__weather.target, __weather.blend_seconds). In the
    // Remix Plus 1.5+ header (dll/deps/bridge_api/remix/remix_c.h) they are slots 36 and 40;
    // taken only when that layout matched and both slots are filled. The filled slots past
    // the probed range are logged so a different bridge shows up in the log, not as a crash.
    {
        char seen[256] = "";
        size_t at = 0;
        for (int i = kProbedSlots; i < 41 + 64 && at + 6 < sizeof(seen); ++i) {
            if (slots[i]) at += snprintf(seen + at, sizeof(seen) - at, " %d", i);
        }
        Log("remix: table slots filled past %d:%s", kProbedSlots - 1, seen[0] ? seen : " none");
        if (layout->atmosphere && layout->createMaterial == 1 && slots[36] && slots[40]) {
            mapped.SetGameValue = reinterpret_cast<PFN_remixapi_SetGameValue>(slots[36]);
            mapped.GetGameValue = reinterpret_cast<PFN_remixapi_GetGameValue>(slots[40]);
        }
    }

    g_interface = mapped;
    g_available = true;
    g_atmosphere = layout->atmosphere;
    SetStatus("ready via %s (%s)", moduleName, layout->name);
    Log("remix: %s", g_status);

    // Turn the sky on, so rtx.conf does not have to name a sky mode that only
    // some runtimes have. rtx.skyMode 1 is the atmosphere in both Remix Plus
    // lines - PhysicalAtmosphere in 1.4, Numos from 1.5 - and it is what the
    // day/night clock moves the sun across. GTA2 has no skybox for mode 0 to
    // rasterise. NVIDIA's runtime has no such option and is left alone.
    if (g_atmosphere) {
        const bool sky = RemixSetConfig("rtx.skyMode", "1");
        Log("remix: rtx.skyMode = 1 (atmospheric sky) %s", sky ? "set" : "refused");
    }
    ApplyLightSampling();
    return true;
}

void RemixApiShutdown() {
    if (g_available && g_interface.Shutdown) g_interface.Shutdown();
    g_available = false;
    g_interface = remixapi_Interface{};
    SetStatus("shut down");
}

bool RemixApiAvailable() { return g_available; }

bool RemixApiHasAtmosphere() { return g_available && g_atmosphere; }

const remixapi_Interface* RemixApi() { return g_available ? &g_interface : nullptr; }

bool RemixApiHasInstances() {
    return g_available && g_interface.CreateMaterial && g_interface.CreateMesh &&
           g_interface.DrawInstance;
}

const char* RemixApiStatusText() { return g_status; }

namespace {
int g_diInitial = 16, g_diSpatial = 3, g_diDisocclusion = 8;
// QA5090-TDR-2: 0 (default) keeps the radiance cache's scene bounds across a Remix camera cut, so a cut (a warp, a
// respawn) no longer tears the cache down and re-creates it; 1 = the runtime's own (re-made on every cut). [camera]
// remix_nrc_reset_on_cut, GTA2DX9_NRC_RESET_ON_CUT.
int g_nrcResetOnCut = 0;
// QA5090-TDR-2: rtx.uniqueObjectDistance pushed once when the runtime comes up ([camera] remix_cut_distance, tiles,
// GTA2DX9_REMIX_CUT_DISTANCE; 0 = rtx.conf's own). It is both the instance-match radius and the camera-cut distance.
int g_cutDistance = 4;
// QA5090-TDR-3: opacity micromaps. 0 off for good (pushed at start), 1 the runtime's own, 2 on but switched off around our
// camera cuts (world_view.cpp). [camera] remix_omm, GTA2DX9_REMIX_OMM; remix_cut_hold_frames, remix_omm_back_frames.
int g_ommMode = 0, g_cutHoldFrames = 4, g_ommBackFrames = 30;
bool g_cutDistancePushed = false;
std::vector<std::pair<std::string, std::string>> g_extraConfig;

void ApplyLightSampling() {
    struct Option { const char* key; int value; };
    const Option options[] = {{"rtx.di.initialSampleCount", g_diInitial},
                              {"rtx.di.spatialSamples", g_diSpatial},
                              {"rtx.di.disocclusionSamples", g_diDisocclusion}};
    for (const Option& o : options) {
        if (o.value <= 0) continue;
        char text[16];
        snprintf(text, sizeof(text), "%d", o.value);
        const bool ok = RemixSetConfig(o.key, text);
        Log("remix: %s = %s %s", o.key, text, ok ? "set" : "refused");
    }
    // The neural radiance cache's quality preset: Medium 0, High 1, Ultra 2. Its own text
    // says the higher presets make the cache more responsive to lighting that changes,
    // and a car's headlights sweeping across the road is that. Cheap on this class of card.
    {
        const bool ok = RemixSetConfig("rtx.neuralRadianceCache.qualityPreset", "2");
        Log("remix: rtx.neuralRadianceCache.qualityPreset = 2 %s", ok ? "set" : "refused");
    }
    // QA5090-TDR-2 (5090 TDRs: r1 storm night 60 ms after one cut, tdr/base1 after 15 cuts in a row): every Remix
    // camera cut logged 'NRC SDK: Loading the default network config data' + 'Context successfully initialized', the
    // neural radiance cache torn down and re-made while the frames before it were still on the GPU. With the scene
    // bounds kept the cut resets the history only (tdr/e2: 33 cuts, 1 context, the one at start).
    if (g_cutDistance > 0) {
        char text[16];
        snprintf(text, sizeof(text), "%d", g_cutDistance);
        g_cutDistancePushed = RemixSetConfig("rtx.uniqueObjectDistance", text);
        Log("remix: rtx.uniqueObjectDistance = %s %s (QA5090-TDR-2: the camera-cut distance; remix_cut_distance=0: rtx.conf's)", text,
            g_cutDistancePushed ? "set" : "refused");
    }
    if (g_ommMode == 0) {
        const bool ok = RemixSetConfig("rtx.opacityMicromap.enable", "False");
        Log("remix: rtx.opacityMicromap.enable = False %s (QA5090-TDR-3: a camera cut frees the micromaps under kept BLASes; "
            "remix_omm=1: the runtime's own, 2: off around our cuts only)", ok ? "set" : "refused");
    } else {
        Log("remix: opacity micromaps %s (QA5090-TDR-3 remix_omm=%d)", g_ommMode == 2 ? "on, switched off around our camera cuts" : "the runtime's own", g_ommMode);
    }
    if (!g_nrcResetOnCut) {
        const bool ok = RemixSetConfig("rtx.neuralRadianceCache.resetSceneBoundsOnCameraCut", "False");
        Log("remix: rtx.neuralRadianceCache.resetSceneBoundsOnCameraCut = False %s (QA5090-TDR-2; remix_nrc_reset_on_cut=1: the runtime's own)",
            ok ? "set" : "refused");
    }
    for (const auto& kv : g_extraConfig) {
        const bool ok = RemixSetConfig(kv.first.c_str(), kv.second.c_str());
        Log("remix: [remix_config] %s = %s %s", kv.first.c_str(), kv.second.c_str(),
            ok ? "set" : "refused");
    }
}
}  // namespace

void RemixLoadConfigSection(const char* iniPath) {
    g_extraConfig.clear();
    {
        char b[8] = {};
        g_nrcResetOnCut = GetEnvironmentVariableA("GTA2DX9_NRC_RESET_ON_CUT", b, sizeof b) ? (atoi(b) != 0 ? 1 : 0)
                                                                                         : (GetPrivateProfileIntA("camera", "remix_nrc_reset_on_cut", 0, iniPath) != 0 ? 1 : 0);
        g_cutDistance = GetEnvironmentVariableA("GTA2DX9_REMIX_CUT_DISTANCE", b, sizeof b) ? atoi(b)
                                                                                        : static_cast<int>(GetPrivateProfileIntA("camera", "remix_cut_distance", 4, iniPath));
        if (g_cutDistance < 0) g_cutDistance = 0;
        g_ommMode = GetEnvironmentVariableA("GTA2DX9_REMIX_OMM", b, sizeof b) ? atoi(b)
                                                                          : static_cast<int>(GetPrivateProfileIntA("camera", "remix_omm", 0, iniPath));
        if (g_ommMode < 0 || g_ommMode > 2) g_ommMode = 0;
        g_cutHoldFrames = static_cast<int>(GetPrivateProfileIntA("camera", "remix_cut_hold_frames", 4, iniPath));
        g_cutHoldFrames = g_cutHoldFrames < 1 ? 1 : (g_cutHoldFrames > 30 ? 30 : g_cutHoldFrames);
        g_ommBackFrames = static_cast<int>(GetPrivateProfileIntA("camera", "remix_omm_back_frames", 30, iniPath));
        g_ommBackFrames = g_ommBackFrames < 2 ? 2 : (g_ommBackFrames > 600 ? 600 : g_ommBackFrames);
    }
    static char buffer[16384];
    const DWORD n = GetPrivateProfileSectionA("remix_config", buffer, sizeof(buffer), iniPath);
    for (const char* p = buffer; n > 0 && *p; p += strlen(p) + 1) {
        std::string line = p;
        const size_t eq = line.find('=');
        if (eq == std::string::npos || line[0] == ';') continue;
        auto trim = [](std::string s) {
            while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.pop_back();
            size_t a = 0;
            while (a < s.size() && (s[a] == ' ' || s[a] == '\t')) ++a;
            return s.substr(a);
        };
        const std::string key = trim(line.substr(0, eq)), value = trim(line.substr(eq + 1));
        if (!key.empty()) g_extraConfig.emplace_back(key, value);
    }
}

void RemixGetLightSampling(int* initialSamples, int* spatialSamples, int* disocclusionSamples) {
    if (initialSamples) *initialSamples = g_diInitial;
    if (spatialSamples) *spatialSamples = g_diSpatial;
    if (disocclusionSamples) *disocclusionSamples = g_diDisocclusion;
}

void RemixSetLightSampling(int initialSamples, int spatialSamples, int disocclusionSamples) {
    g_diInitial = initialSamples;
    g_diSpatial = spatialSamples;
    g_diDisocclusion = disocclusionSamples;
    if (g_available) ApplyLightSampling();
}

int RemixOmmMode() { return g_ommMode; }
int RemixCutHoldFrames() { return g_cutHoldFrames; }
int RemixOmmBackFrames() { return g_ommBackFrames; }
bool RemixSetOmm(bool on) {
    const bool ok = RemixSetConfig("rtx.opacityMicromap.enable", on ? "True" : "False");
    static long n = 0;
    if (++n <= 200 || (n % 200) == 0) Log("remix: opacity micromaps %s for a camera cut, %s (%ld pushes)", on ? "back on" : "off", ok ? "set" : "refused", n);
    return ok;
}

float RemixCutDistancePushed() { return g_cutDistancePushed ? static_cast<float>(g_cutDistance) : 0.0f; }

bool RemixSetConfig(const char* key, const char* value) {
    if (!g_available || !g_interface.SetConfigVariable || !key || !value) return false;
    return g_interface.SetConfigVariable(key, value) == REMIXAPI_ERROR_CODE_SUCCESS;
}

bool RemixSetGameValue(const char* key, const char* value) {
    if (!g_available || !g_interface.SetGameValue || !key || !*key || !value) return false;
    return g_interface.SetGameValue(key, value) == REMIXAPI_ERROR_CODE_SUCCESS;
}

bool RemixGetGameValue(const char* key, char* out, unsigned outSize) {
    if (!out || outSize == 0) return false;
    out[0] = 0;
    if (!g_available || !g_interface.GetGameValue || !key || !*key) return false;
    uint32_t actual = 0;
    if (g_interface.GetGameValue(key, out, outSize, &actual) != REMIXAPI_ERROR_CODE_SUCCESS) return false;
    if (actual == 0 || actual > outSize) { out[0] = 0; return false; }
    return true;
}

bool RemixHasGameValues() { return g_available && g_interface.SetGameValue != nullptr; }

// HANG-3 repro: [devtools] bridge_setconfig_storm=N sends N SetConfigVariable calls (an option already at its pushed value) every
// frame. The bridge server reads a SetConfigVariable's two strings with a raw DataQueue::pull, which can roll the data ring over
// without clearing serverResetPosRequired (docs/hang-bridge-ring.md); with a small ring (bridge.conf clientChannelMemSize) the
// storm makes a rollover land inside one of them within a minute. GTA2DX9_SETCONFIG_STORM=N overrides.
void RemixStressTick() {
    static int storm = -1;
    if (storm < 0) {
        char b[16] = {};
        storm = GetEnvironmentVariableA("GTA2DX9_SETCONFIG_STORM", b, sizeof b) ? atoi(b) : 0;
        if (!storm) {
            char ini[MAX_PATH];
            DWORD n = GetModuleFileNameA(nullptr, ini, MAX_PATH);
            char* slash = n && n < MAX_PATH ? strrchr(ini, '\\') : nullptr;
            if (slash) { strcpy(slash + 1, "gta2dx9.ini"); storm = static_cast<int>(GetPrivateProfileIntA("devtools", "bridge_setconfig_storm", 0, ini)); }
        }
        if (storm < 0) storm = 0;
        if (storm) Log("remix: bridge_setconfig_storm = %d SetConfigVariable calls a frame (HANG-3 repro)", storm);
    }
    if (!storm || !g_available) return;
    for (int i = 0; i < storm; ++i) RemixSetConfig("rtx.skyMode", "1");
}

}  // namespace gta2dx9
