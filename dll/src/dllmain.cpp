// gta2dx9.dll - in-process renderer for GTA2, loaded via the `rendername`
// registry value.
//
// Two modes, selected by gta2dx9.ini next to the game:
//   backend=3dfx.dll  mode=proxy     forward everything to the original renderer
//   mode=takeover                    own the device and draw the world ourselves
//
// Proxy is the default so a bad build can never leave the game unbootable.
//
// Every export is __stdcall: the originals end in `ret N`. The argument counts
// below come from those epilogues, and getting one wrong unbalances the stack.

#define WIN32_LEAN_AND_MEAN
#include "city_map.h"
#include "../../src/world_mesh.h"
#include "mem_stats.h"
#include <windows.h>

#include <intrin.h>
#include <psapi.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cctype>
#include <cstdlib>
#include <cstring>

#include "debug_overlay.h"
#include "frame_limiter.h"
#include "game_access.h"
#include "explosion_fx.h"
#include "gibs.h"
#include "density.h"
#include "exe_guards.h"
#include "hud_pass.h"
#include "intro_movie.h"
#include "live_geometry.h"
#include "car_glass.h"
#include "frame_log.h"
#include "log.h"
#include "remix_api.h"
#include "remix_lights.h"
#include "settings.h"
#include "synthetic_lights.h"
#include "thread_watch.h"
#include "texture_store.h"
#include "time_of_day.h"
#include "voice_over.h"
#include "audio3d.h"
#include "city_ai.h"
#include "cache_warmup.h"
#include "world_view.h"
#include "../../src/sky.h"
#include "../../src/district_kit.h"
#include "view_modes.h"
#include "badas_link.h"
#include "cockpit_mode.h"
#include "car_bodies.h"
#include "model_store.h"
#include "car_coat.h"
#include "compat.h"
#include "crash_safe.h"
#include "heap_check.h"
#include "heap_guard.h"
#include <csignal>
#include <exception>
#include <typeinfo>
#ifndef _MSC_VER
#include <cxxabi.h>
#endif

using gta2dx9::Log;

namespace {

enum class Mode { Proxy, Takeover };

Mode g_mode = Mode::Proxy;
HMODULE g_self = nullptr;
char g_backendName[MAX_PATH] = "3dfx.dll";
HMODULE g_backend = nullptr;
void* g_system = nullptr;
gta2dx9::WorldView g_world;
bool g_intro = gta2dx9::kDefaultIntro;
// FIX-STABILITY-2: [renderer] keep_game_window_restored (default 1): under own_window=2 GTA2's own
// window is never minimised (see ClosingWndProc). 0 = the old behaviour, for an A/B of the livelock.
bool g_keepGameWindowRestored = true;
// FIX-FOCUS-HANG: [renderer] focus_watchdog (default 1): see WatchGameFocusPause.
bool g_focusWatchdog = true;

// gbh_GetGlobals hands the game a counter block; the original exposes polys and
// texture swaps drawn this frame.
struct Globals {
    int polygons = 0;
    int textureSwaps = 0;
    int spare[6] = {};
} g_globals;

void PathBesideGame(const char* leaf, char* out, size_t size) {
    GetModuleFileNameA(nullptr, out, static_cast<DWORD>(size));
    char* slash = strrchr(out, '\\');
    if (slash) strcpy(slash + 1, leaf);
    else strncpy(out, leaf, size - 1);
}

#define SLOT(name) void* g_p_##name = nullptr;
SLOT(gbh_InitDLL) SLOT(gbh_CloseDLL) SLOT(gbh_Init) SLOT(gbh_DrawTile) SLOT(gbh_DrawTilePart)
SLOT(gbh_DrawQuad) SLOT(gbh_DrawQuadClipped) SLOT(gbh_DrawTriangle) SLOT(gbh_Plot)
SLOT(gbh_SetWindow) SLOT(gbh_PrintBitmap) SLOT(gbh_SetColourDepth) SLOT(gbh_GetGlobals)
SLOT(gbh_ConvertColour) SLOT(gbh_RegisterTexture) SLOT(gbh_BeginScene) SLOT(gbh_EndScene)
SLOT(gbh_BeginLevel) SLOT(gbh_EndLevel) SLOT(ConvertColourBank) SLOT(DrawLine)
SLOT(MakeScreenTable) SLOT(SetShadeTableA) SLOT(gbh_UnlockTexture) SLOT(gbh_RegisterPalette)
SLOT(gbh_FreePalette) SLOT(gbh_FreeTexture) SLOT(gbh_AssignPalette) SLOT(gbh_LockTexture)
SLOT(gbh_GetUsedCache) SLOT(gbh_SetCamera) SLOT(gbh_ResetLights) SLOT(gbh_AddLight)
SLOT(gbh_SetAmbient) SLOT(gbh_InitImageTable) SLOT(gbh_FreeImageTable) SLOT(gbh_LoadImage)
SLOT(gbh_BlitImage) SLOT(gbh_BlitBuffer) SLOT(gbh_DrawFlatRect) SLOT(gbh_CloseScreen)
SLOT(gbh_Convert16BitGraphic)
#undef SLOT

struct Binding { const char* name; void** slot; };

const Binding kBindings[] = {
#define BIND(name) {#name, &g_p_##name},
    BIND(gbh_InitDLL) BIND(gbh_CloseDLL) BIND(gbh_Init) BIND(gbh_DrawTile) BIND(gbh_DrawTilePart)
    BIND(gbh_DrawQuad) BIND(gbh_DrawQuadClipped) BIND(gbh_DrawTriangle) BIND(gbh_Plot)
    BIND(gbh_SetWindow) BIND(gbh_PrintBitmap) BIND(gbh_SetColourDepth) BIND(gbh_GetGlobals)
    BIND(gbh_ConvertColour) BIND(gbh_RegisterTexture) BIND(gbh_BeginScene) BIND(gbh_EndScene)
    BIND(gbh_BeginLevel) BIND(gbh_EndLevel) BIND(ConvertColourBank) BIND(DrawLine)
    BIND(MakeScreenTable) BIND(SetShadeTableA) BIND(gbh_UnlockTexture) BIND(gbh_RegisterPalette)
    BIND(gbh_FreePalette) BIND(gbh_FreeTexture) BIND(gbh_AssignPalette) BIND(gbh_LockTexture)
    BIND(gbh_GetUsedCache) BIND(gbh_SetCamera) BIND(gbh_ResetLights) BIND(gbh_AddLight)
    BIND(gbh_SetAmbient) BIND(gbh_InitImageTable) BIND(gbh_FreeImageTable) BIND(gbh_LoadImage)
    BIND(gbh_BlitImage) BIND(gbh_BlitBuffer) BIND(gbh_DrawFlatRect) BIND(gbh_CloseScreen)
    BIND(gbh_Convert16BitGraphic)
#undef BIND
};

// What the loader knows this DLL as. deploy.bat installs a second copy of it as
// d3ddll.dll, because the renderer list in "gta2 manager.exe" and in the game's
// own options screen is a hardcoded table of 3dfx.dll / d3ddll.dll / softdll.dll
// (strings at 0x39D08 in the manager) and can never be made to offer a fourth
// name. Claiming the Direct3D slot is what stops either of them silently
// swapping the renderer out the moment you go in to change the resolution.
const char* OwnModuleLeaf() {
    static char leaf[MAX_PATH] = "";
    if (!leaf[0]) {
        char path[MAX_PATH] = "";
        GetModuleFileNameA(g_self, path, sizeof(path));
        const char* slash = strrchr(path, '\\');
        strncpy(leaf, slash ? slash + 1 : path, sizeof(leaf) - 1);
    }
    return leaf;
}

// FIX-INI-2: an integer ini key with a legal range. Out of range (a typo, "wide" or an empty value reads as 0,
// a negative that wraps unsigned) falls back to the shipped default with ONE log line naming key, value read and
// value used, so no ini value can blank the classic view or break the clock.
int IniIntRange(const char* section, const char* key, int def, int lo, int hi, const char* ini) {
    const int v = GetPrivateProfileIntA(section, key, def, ini);
    if (v >= lo && v <= hi) return v;
    Log("ini: [%s] %s=%d is outside %d..%d, using %d", section, key, v, lo, hi, def);
    return def;
}
// hhmm clock values: 0..2359 with minutes under 60.
int IniHhmm(const char* section, const char* key, int def, const char* ini) {
    const int v = GetPrivateProfileIntA(section, key, def, ini);
    if (v >= 0 && v <= 2359 && v % 100 < 60) return v;
    Log("ini: [%s] %s=%d is not a clock time (0..2359, minutes under 60), using %d", section, key, v, def);
    return def;
}

void LoadConfig() {
    char ini[MAX_PATH];
    PathBesideGame("gta2dx9.ini", ini, sizeof(ini));

    // Proxy mode forwards to the original renderer. Which one that is depends on
    // the name we were loaded under: as d3ddll.dll the original D3D renderer has
    // been moved aside to d3ddll_orig.dll, and forwarding to "d3ddll.dll" would
    // just load us again.
    const bool wearingD3dName = _stricmp(OwnModuleLeaf(), "d3ddll.dll") == 0;
    GetPrivateProfileStringA("renderer", "backend", wearingD3dName ? "d3ddll_orig.dll" : "3dfx.dll",
                             g_backendName, sizeof(g_backendName), ini);
    if (_stricmp(g_backendName, OwnModuleLeaf()) == 0) {
        Log("backend '%s' is this DLL; using %s instead", g_backendName,
            wearingD3dName ? "d3ddll_orig.dll" : "3dfx.dll");
        strcpy(g_backendName, wearingD3dName ? "d3ddll_orig.dll" : "3dfx.dll");
    }
    // FIX-INI-2: mode. No ini file at all: proxy, the documented old behaviour (the renderer sits behind the
    // original). An ini that exists but has no usable mode= (zero bytes, a [camera] line only, mode=banana) is
    // someone using this renderer, so it lands in takeover; proxy only when asked for by name.
    char mode[32] = {};
    const bool iniExists = GetFileAttributesA(ini) != INVALID_FILE_ATTRIBUTES;
    GetPrivateProfileStringA("renderer", "mode", "", mode, sizeof(mode), ini);
    if (_stricmp(mode, "takeover") == 0) g_mode = Mode::Takeover;
    else if (_stricmp(mode, "proxy") == 0) g_mode = Mode::Proxy;
    else if (!iniExists) g_mode = Mode::Proxy;
    else {
        g_mode = Mode::Takeover;
        Log("ini: [renderer] mode='%s' %s, using takeover", mode, mode[0] ? "not understood" : "absent");
    }

    // Tenths of a degree, because the ini API only reads integers. Out of range falls back to the shipped value
    // (fov 0 projected the whole classic world to black).
    const int pitch = IniIntRange("camera", "pitch_tenths", -900, -900, -100, ini);
    const int fov = IniIntRange("camera", "fov_tenths", 400, 100, 1200, ini);
    const bool gameTiles = GetPrivateProfileIntA("renderer", "use_game_tiles", 1, ini) != 0;
    const int ownWindow = IniIntRange("renderer", "own_window", 2, 0, 2, ini);
    g_keepGameWindowRestored = GetPrivateProfileIntA("renderer", "keep_game_window_restored", 1, ini) != 0;
    g_focusWatchdog = GetPrivateProfileIntA("renderer", "focus_watchdog", 1, ini) != 0;
    gta2dx9::SetFocusHandoff(g_focusWatchdog);
    g_world.Configure(pitch / 10.0f, fov / 10.0f, gameTiles,
                      static_cast<gta2dx9::PresentWindow>(ownWindow));

    // The view to start in and the key that cycles them. gta2dx9_settings.ini,
    // read after this, overrides both when the menu has saved them.
    {
        gta2dx9::ViewModeSettings& vm = gta2dx9::ViewModes();
        char modeName[32] = {};
        GetPrivateProfileStringA("camera", "mode", "classic", modeName, sizeof(modeName), ini);
        if (_stricmp(modeName, "third") == 0 || _stricmp(modeName, "1") == 0) {
            vm.mode = 1;
        } else if (_stricmp(modeName, "first") == 0 || _stricmp(modeName, "2") == 0) {
            vm.mode = 2;
        } else {
            vm.mode = 0;
        }
        char keyName[32] = {};
        GetPrivateProfileStringA("camera", "toggle_key", "V", keyName, sizeof(keyName), ini);
        if (strlen(keyName) == 1) {
            vm.toggleKey = toupper(static_cast<unsigned char>(keyName[0]));
        } else if ((keyName[0] == 'F' || keyName[0] == 'f') && isdigit(static_cast<unsigned char>(keyName[1]))) {
            const int n = atoi(keyName + 1);
            if (n >= 1 && n <= 24) vm.toggleKey = VK_F1 + n - 1;
        } else if (strncmp(keyName, "0x", 2) == 0 || strncmp(keyName, "0X", 2) == 0) {
            vm.toggleKey = static_cast<int>(strtol(keyName, nullptr, 16));
        } else if (isdigit(static_cast<unsigned char>(keyName[0]))) {
            vm.toggleKey = atoi(keyName);
        }
        if (vm.toggleKey <= 0 || vm.toggleKey >= 256) vm.toggleKey = 'V';
        // For a recording: switch by itself this many seconds into a level.
        vm.demoSwitchSeconds =
            static_cast<float>(GetPrivateProfileIntA("camera", "demo_switch_seconds", 0, ini));
        vm.demoSwitchTo = IniIntRange("camera", "demo_switch_to", 2, 0, 2, ini);
        // The feel of the street views; the F4 menu's saved settings override these.
        vm.mouseLook = GetPrivateProfileIntA("camera", "mouse_look", 1, ini) != 0;
        vm.turnSpeed = static_cast<float>(IniIntRange("camera", "turn_speed", 100, 0, 2000, ini));
        vm.turnRateFoot = static_cast<float>(IniIntRange("camera", "turn_rate_foot", 120, 0, 2000, ini));
        vm.turnRateCar = static_cast<float>(IniIntRange("camera", "turn_rate_car", 90, 0, 2000, ini));
        vm.turnBudget = static_cast<float>(IniIntRange("camera", "turn_budget", 8, 0, 2000, ini));   // FIX-CAMERA-17
        vm.chaseHideNearPeds = GetPrivateProfileIntA("camera", "chase_hide_near_peds", 1, ini) != 0;   // FIX-CAMERA-17
        vm.pocketLift = GetPrivateProfileIntA("camera", "pocket_lift", 1, ini) != 0;   // FIX-CAMERA-18
        vm.chasePedFade = GetPrivateProfileIntA("camera", "chase_ped_fade", 1, ini) != 0;   // FIX-CAMERA-18
        vm.pedPresenceFade = GetPrivateProfileIntA("camera", "ped_presence_fade", 1, ini) != 0;   // FIX-PED-POP
        vm.levelStartCut = GetPrivateProfileIntA("camera", "level_start_cut", 1, ini) != 0;   // FIX-CAMERA-18
        vm.classicStaleSnap = static_cast<float>(IniIntRange("camera", "classic_stale_snap", 10, 0, 1000, ini));   // QA5090-TDR-3
        {   // QA5090-TDR-2: [camera] remix_cut_guard (tiles a frame; 0 = off)
            char b[32] = {};
            GetPrivateProfileStringA("camera", "remix_cut_guard", "0.9", b, sizeof b, ini);
            const float g = static_cast<float>(atof(b));
            vm.remixCutGuard = g > 0.0f ? (std::min)(0.98f, (std::max)(0.2f, g)) : 0.0f;
        }
        vm.tunnelPivot = GetPrivateProfileIntA("camera", "tunnel_pivot", 1, ini) != 0;   // FIX-CAMERA-18
        vm.trainTrail = GetPrivateProfileIntA("camera", "train_trail", 1, ini) != 0;   // FIX-CAMERA-19
        vm.cutDissolve = GetPrivateProfileIntA("camera", "cut_dissolve", 30, ini);   // FIX-CAMERA-19
        vm.pocketGlide = GetPrivateProfileIntA("camera", "pocket_glide", 1, ini) != 0;   // FIX-CAMERA-20
        vm.deathJumpHold = GetPrivateProfileIntA("camera", "death_jump_hold", 1, ini) != 0;   // FIX-CAMERA-22
        vm.chaseLatticeClip = GetPrivateProfileIntA("camera", "chase_lattice_clip", 1, ini) != 0;   // FIX-CAMERA-20
        vm.fpExitDoor = GetPrivateProfileIntA("camera", "fp_exit_door", 1, ini) != 0;   // FIX-FP-EXIT-1
        vm.navMap = GetPrivateProfileIntA("camera", "nav_map", 1, ini) != 0;
        vm.aimAssist = GetPrivateProfileIntA("camera", "aim_assist", 1, ini) != 0;   // FIX-AIM-1
        vm.aimCoverWalls = GetPrivateProfileIntA("camera", "aim_cover_walls", 1, ini) != 0;   // FIX-AIM-2
        gta2dx9::CockpitModeLoad(ini);
        gta2dx9::BadasLoad(ini);   // AUTO-DRIVE / BADAS: [auto_drive] badas*, metres_per_block   // FIX-COCKPIT-BODY: [camera] dashcam*, fp_driver_body
        {
            const int d = GetPrivateProfileIntA("camera", "switch_dissolve_percent", 0, ini);
            vm.switchDissolve = static_cast<float>(d < 0 ? 0 : (d > 100 ? 100 : d)) / 100.0f;
        }
        vm.navTurnSign = GetPrivateProfileIntA("camera", "nav_turn_sign", 1, ini) < 0 ? -1 : 1;
        vm.fpTurnKeyRate = static_cast<float>(IniIntRange("camera", "first_turn_key_rate", 70, 0, 2000, ini));
        vm.tpOrbitFollow = GetPrivateProfileIntA("camera", "orbit_follow", 0, ini) != 0;
        vm.carImpactShake = static_cast<float>(GetPrivateProfileIntA("camera", "car_impact_shake", 100, ini)) / 100.0f;
        vm.fpBodyRide = static_cast<float>(GetPrivateProfileIntA("camera", "first_body_ride", 100, ini)) / 100.0f;
        vm.pedHitBump = static_cast<float>(GetPrivateProfileIntA("camera", "ped_hit_bump", 100, ini)) / 100.0f;   // FIX-KNOCKDOWN-5
        vm.fpPunchFollow = static_cast<float>(GetPrivateProfileIntA("camera", "fp_punch_follow", 100, ini)) / 100.0f;   // FIX-FIGURE-18
        {
            // Soft follow on foot (seconds): follow_tau_walk 0 turns it off.
            auto iniFloat = [&](const char* key, float fallback) {
                char v[32] = {};
                GetPrivateProfileStringA("camera", key, "", v, sizeof(v), ini);
                return v[0] ? static_cast<float>(atof(v)) : fallback;
            };
            vm.tpFollowTauWalk = iniFloat("follow_tau_walk", 1.5f);
            vm.tpFollowTauRun = iniFloat("follow_tau_run", 1.0f);
            vm.tpFollowDelay = iniFloat("follow_delay", 0.4f);
        }
        vm.logKeys = GetPrivateProfileIntA("devtools", "log_keys", 0, ini) != 0;
        gta2dx9::CarBodiesSetWreckTest(GetPrivateProfileIntA("devtools", "wreck_models", 0, ini) != 0);
        gta2dx9::CarBodiesSetDevIni(ini);
        gta2dx9::ModelSetDevIni(ini);
        gta2dx9::PedRemapOverride(GetPrivateProfileIntA("devtools", "ped_remap_override", -1, ini));
        {
            char warpKey[32] = {};
            GetPrivateProfileStringA("devtools", "warp_key", "", warpKey, sizeof(warpKey), ini);
            vm.devWarpKey = 0;
            if (warpKey[0] == 'F' || warpKey[0] == 'f') vm.devWarpKey = VK_F1 + atoi(warpKey + 1) - 1;
            else if (warpKey[0]) vm.devWarpKey = atoi(warpKey);
            char enterKey[32] = {};   // FIX-ENTRY-1
            GetPrivateProfileStringA("devtools", "enter_key", "", enterKey, sizeof(enterKey), ini);
            vm.devEnterKey = 0;
            if ((enterKey[0] == 'F' || enterKey[0] == 'f') && isdigit(static_cast<unsigned char>(enterKey[1])))
                vm.devEnterKey = VK_F1 + atoi(enterKey + 1) - 1;
            else if (isalpha(static_cast<unsigned char>(enterKey[0])) && !isalnum(static_cast<unsigned char>(enterKey[1])))
                vm.devEnterKey = toupper(static_cast<unsigned char>(enterKey[0]));   // one letter: B
            else if (enterKey[0]) vm.devEnterKey = atoi(enterKey);
            char sceneKey[32] = {}, sceneXy[64] = {};
            GetPrivateProfileStringA("devtools", "scene_key", "", sceneKey, sizeof(sceneKey), ini);
            GetPrivateProfileStringA("devtools", "scene_xy", "164.5,149.5", sceneXy, sizeof(sceneXy), ini);
            strncpy(vm.devIniPath, ini, sizeof(vm.devIniPath) - 1);
            vm.devSceneKey = 0;
            if (sceneKey[0] == 'F' || sceneKey[0] == 'f') vm.devSceneKey = VK_F1 + atoi(sceneKey + 1) - 1;
            else if (sceneKey[0]) vm.devSceneKey = atoi(sceneKey);
            float sx = 0.0f, sy = 0.0f, sz = -1.0f;
            if (sscanf(sceneXy, "%f,%f,%f", &sx, &sy, &sz) >= 2) {
                vm.devSceneX = sx;
                vm.devSceneY = sy;
                vm.devSceneZ = sz;   // optional third number: the map level
            }
        }   // its own section: an appended [camera] would be the ini's second
    }

    // What we render at, which is nothing to do with what GTA2 thinks its screen
    // is. Its own resolution only lays the HUD out, and the overlay pass scales
    // that to whatever it is drawn into - so 640x480 in the game's options does
    // not have to mean 640x480 of path traced image. 0 means the desktop.
    g_world.SetRenderSize(IniIntRange("renderer", "render_width", 0, 0, 16384, ini),
                          IniIntRange("renderer", "render_height", 0, 0, 16384, ini));

    // Thousandths of a block, for the same reason the camera angles are tenths
    // of a degree: the ini API only reads integers.
    const int lift = GetPrivateProfileIntA(
        "renderer", "sprite_lift_thousandths",
        static_cast<int>(gta2dx9::kDefaultSpriteLift * 1000.0f + 0.5f), ini);
    gta2dx9::SetSpriteLift(lift / 1000.0f);

    // Stand sprites on the ground plane under them instead of at a fixed height
    // above their own level. 0 restores the fixed lift exactly, which is the way
    // back if the map read ever misdescribes a district's floor.
    gta2dx9::SetSpriteConform(GetPrivateProfileIntA("renderer", "sprite_conform", 1, ini) != 0);
    gta2dx9::SetCarWheels(GetPrivateProfileIntA("renderer", "car_wheels",
        gta2dx9::kDefaultCarWheels ? 1 : 0, ini) != 0,
        static_cast<float>(GetPrivateProfileIntA("renderer", "car_wheel_max_angle_degrees",
        static_cast<int>(gta2dx9::kDefaultCarWheelMaxAngle), ini)),
        GetPrivateProfileIntA("renderer", "car_wheel_side_percent",
        static_cast<int>(gta2dx9::kDefaultCarWheelSide * 100.0f + 0.5f), ini) / 100.0f,
        GetPrivateProfileIntA("renderer", "car_wheel_axle_inset_percent",
        static_cast<int>(gta2dx9::kDefaultCarWheelAxleInset * 100.0f + 0.5f), ini) / 100.0f,
        GetPrivateProfileIntA("renderer", "car_wheel_front_extra_percent",
        static_cast<int>(gta2dx9::kDefaultCarWheelFrontExtra * 100.0f + 0.5f), ini) / 100.0f);
    gta2dx9::SetSpriteSmooth(GetPrivateProfileIntA("renderer", "sprite_smooth",
        gta2dx9::kDefaultSpriteSmooth ? 1 : 0, ini) != 0);

    // How high the object a sprite stands in for sits above the road, in
    // thousandths of a block. Not the same thing as the lift above: that is a
    // depth-buffer clearance, this is what gives a car a shadow.
    const int height = GetPrivateProfileIntA(
        "renderer", "sprite_height_thousandths",
        static_cast<int>(gta2dx9::kDefaultSpriteHeight * 1000.0f + 0.5f), ini);
    gta2dx9::SetSpriteHeight(height / 1000.0f);

    // How much of a sideways tilt a sprite keeps, in thousandths. A car crossing
    // a ramp at an angle stands on a plane tilted both ways, so following it
    // whole rolls the body and lifts a corner - which a car on wheels does not
    // do. 0 keeps sprites level side to side, 1000 is the full fitted plane.
    // Whether gta2.exe's own view rectangle is widened to the frame we draw, so
    // new cars and pedestrians stay out of the extra width a 16:9 frame has. 0
    // leaves the game exactly as it shipped, popping included.
    gta2dx9::SetSpawnOffscreen(GetPrivateProfileIntA("renderer", "spawn_offscreen",
                                                     gta2dx9::kDefaultSpawnOffscreen ? 1 : 0, ini)
                               != 0);

    // Traffic and people in the street views (density.cpp). GTA2DX9_DENSITY=0 in
    // the environment turns all three off, for before/after measurements.
    {
        char env[8] = {};
        const bool off = GetEnvironmentVariableA("GTA2DX9_DENSITY", env, sizeof env) && env[0] == '0';
        // GTA2DX9_TRAFFIC_CAP=<n> overrides [density] traffic_cap, for A/B runs (FIX-TRAFFIC-1).
        int trafficCap = GetPrivateProfileIntA("density", "traffic_cap", gta2dx9::kDefaultTrafficCap, ini);
        char capEnv[8] = {};
        if (GetEnvironmentVariableA("GTA2DX9_TRAFFIC_CAP", capEnv, sizeof capEnv) && capEnv[0] >= '0' && capEnv[0] <= '9')
            trafficCap = atoi(capEnv);
        gta2dx9::SetDensity(
            off ? 0 : trafficCap,
            off ? 0 : GetPrivateProfileIntA("density", "ped_density_scale", gta2dx9::kDefaultPedDensityScale, ini),
            off ? 0 : GetPrivateProfileIntA("density", "ped_cap", gta2dx9::kDefaultPedCap, ini));
        gta2dx9::SetZoneCarDensity(
            off ? 0 : GetPrivateProfileIntA("density", "zone_car_density", gta2dx9::kDefaultZoneCarDensity, ini));
        gta2dx9::SetGridHeadroom(GetPrivateProfileIntA("density", "grid_headroom", 2, ini),   // FIX-PERF-6/8
                                 GetPrivateProfileIntA("density", "wanted_hold", 5, ini),
                                 GetPrivateProfileIntA("density", "wanted_window_percent", 100, ini));
    }
    // FIX-PERF-9: the object grid's pools grow by 1024 nodes when empty instead of gta2.exe faulting (exe_guards.cpp).
    gta2dx9::ExeGuardsSetGridPoolGrow(GetPrivateProfileIntA("density", "grid_pool_grow", 1, ini) != 0);

    // Blood pools under bodies, which GTA2 keeps behind a debug flag.
    gta2dx9::SetBlood(
        GetPrivateProfileIntA("renderer", "blood", gta2dx9::kDefaultBlood ? 1 : 0, ini) != 0);

    // Gibs for pedestrians killed by explosions. Experimental, so off unless asked.
    gta2dx9::SetGibs(
        GetPrivateProfileIntA("renderer", "gibs", gta2dx9::kDefaultGibs ? 1 : 0, ini) != 0);
    gta2dx9::SetGibsCar(GetPrivateProfileIntA("renderer", "gibs_car",
                                              gta2dx9::kDefaultGibsCar ? 1 : 0, ini) != 0);

    // Cars as lifted bodies with a sloping skirt, so a glossy material has
    // something to reflect. Height and inset in hundredths of a block.
    // 3D cars in the ground views (car_bodies.h): off until the models are verified.
    gta2dx9::SetCarModels3d(GetPrivateProfileIntA("renderer", "car_models3d", 0, ini) != 0);
    gta2dx9::SetCarLamps(GetPrivateProfileIntA("renderer", "car_lamps", 1, ini));
    gta2dx9::SetContactShadows(GetPrivateProfileIntA("renderer", "contact_shadows", 70, ini));
    gta2dx9::SetTyreShadows(GetPrivateProfileIntA("renderer", "tyre_shadows", 1, ini));
    gta2dx9::CarGlassSettings(GetPrivateProfileIntA("renderer", "car_glass", 1, ini), GetPrivateProfileIntA("renderer", "car_glass_alpha", 52, ini),
                              GetPrivateProfileIntA("renderer", "car_glass_range", 40, ini));   // VEHICLE-GLASS
    gta2dx9::SetCarBodies(GetPrivateProfileIntA("renderer", "car_bodies",
                                                gta2dx9::kDefaultCarBodies ? 1 : 0, ini) != 0);
    gta2dx9::SetCarBodyHeight(
        GetPrivateProfileIntA("renderer", "car_body_height_hundredths",
                              static_cast<int>(gta2dx9::kDefaultCarBodyHeight * 100.0f + 0.5f),
                              ini) / 100.0f);
    gta2dx9::SetCarDomeShoulder(
        GetPrivateProfileIntA("renderer", "car_dome_shoulder_hundredths", 70, ini) / 100.0f);
    gta2dx9::SetCarBodyInset(
        GetPrivateProfileIntA("renderer", "car_body_inset_hundredths",
                              static_cast<int>(gta2dx9::kDefaultCarBodyInset * 100.0f + 0.5f),
                              ini) / 100.0f);

    // Cars as their own Remix material - glossy metal on the cars alone - when the
    // Remix API can take a mesh. Roughness and metallic in hundredths.
    gta2dx9::SetCarMaterial(
        GetPrivateProfileIntA("renderer", "car_material",
                              gta2dx9::kDefaultCarMaterial ? 1 : 0, ini) != 0,
        GetPrivateProfileIntA("renderer", "car_roughness_hundredths",
                              static_cast<int>(gta2dx9::kDefaultCarRoughness * 100.0f + 0.5f),
                              ini) / 100.0f,
        GetPrivateProfileIntA("renderer", "car_metallic_hundredths",
                              static_cast<int>(gta2dx9::kDefaultCarMetallic * 100.0f + 0.5f),
                              ini) / 100.0f);

    // Hand-made car artwork and maps from gta2dx9_hd\, where there are some.
    gta2dx9::SetCarNormalStrength(
        GetPrivateProfileIntA("renderer", "car_normal_strength_hundredths", 50, ini) / 100.0f);
    gta2dx9::SetCarDamage(
        GetPrivateProfileIntA("renderer", "car_damage_percent", 140, ini) / 100.0f);
    gta2dx9::SetCarPaintFloor(
        GetPrivateProfileIntA("renderer", "car_paint_floor_percent", 30, ini) / 100.0f);
    gta2dx9::ModelSetCarSmoothing(GetPrivateProfileIntA("renderer", "car_smooth_normals", 1, ini),
                                  GetPrivateProfileIntA("renderer", "car_crease_deg", 60, ini));   // VEHICLE-GLASS
    gta2dx9::CarCoatConfigure(ini);   // FIX-CAR-SHADING-1
    gta2dx9::ModelSetSoftPaintMasks(
        GetPrivateProfileIntA("renderer", "car_paint_soft_mask", 1, ini) != 0);
    gta2dx9::SetCarCopyIdleSeconds(static_cast<int>(GetPrivateProfileIntA("renderer", "car_copy_idle_seconds", -1, ini)));   // FIX-PERF-6
    gta2dx9::SetCarCopyBudget(static_cast<int>(GetPrivateProfileIntA("renderer", "car_copy_budget_mb", 96, ini)),   // CARS-V3 residency
                              static_cast<int>(GetPrivateProfileIntA("renderer", "car_copy_evict_seconds", 20, ini)));
    gta2dx9::ModelSetBuffersGpuOnly(   // FIX-PERF-6
        static_cast<int>(GetPrivateProfileIntA("renderer", "model_buffers_gpu_only", -1, ini)));
    gta2dx9::ModelSetTexturesGpuOnly(   // FIX-PERF-5
        GetPrivateProfileIntA("renderer", "model_textures_gpu_only", 1, ini) != 0);
    gta2dx9::SetCarGlassGloss(
        GetPrivateProfileIntA("renderer", "car_glass_gloss_percent", 100, ini) / 100.0f);
    gta2dx9::RemixLoadConfigSection(ini);
    gta2dx9::RemixSetLightSampling(
        GetPrivateProfileIntA("remix", "di_initial_samples", 16, ini),
        GetPrivateProfileIntA("remix", "di_spatial_samples", 3, ini),
        GetPrivateProfileIntA("remix", "di_disocclusion_samples", 8, ini));
    gta2dx9::SetOwnFigureShadowAllowed(GetPrivateProfileIntA("remix", "own_shadow_first_person", 0, ini) != 0);
    gta2dx9::SetCarPaintGloss(
        GetPrivateProfileIntA("renderer", "car_paint_gloss_percent", 100, ini) / 100.0f);
    for (int sprite = 0; sprite < 80; ++sprite) {
        char key[48];
        sprintf_s(key, "car_paint_gloss_%02d_percent", sprite);
        const int percent = GetPrivateProfileIntA("renderer", key, -1, ini);
        // Unset reads back as the default, -1 (a stored negative number would read as huge).
        if (static_cast<int>(percent) >= 0) gta2dx9::SetCarPaintGlossFor(sprite, percent / 100.0f);
    }
    gta2dx9::SetCarGlassCurve(
        GetPrivateProfileIntA("renderer", "car_glass_curve_percent", 60, ini) / 100.0f);
    gta2dx9::SkidSmokeLoad(ini);
    gta2dx9::FireEffectsLoad(ini);
    gta2dx9::CrowdLoad(ini);
    gta2dx9::SetCarHd(GetPrivateProfileIntA("renderer", "car_hd", 1, ini) != 0,
                      GetPrivateProfileIntA("renderer", "car_normal_maps", 1, ini) != 0);

    // How brightly a lit car lamp glows (emissive intensity; 0 = a plain quad).
    gta2dx9::SetCarLampGlow(static_cast<float>(
        GetPrivateProfileIntA("renderer", "car_lamp_glow",
                              static_cast<int>(gta2dx9::kDefaultCarLampGlow), ini)));

    // Blood on the ground: dark and wet. roughness is 0..100 (0 a mirror); darkness is the share
    // of the game's red kept, so lower is darker.
    gta2dx9::SetBloodLook(GetPrivateProfileIntA("renderer", "blood_gloss", 1, ini) != 0,
                          GetPrivateProfileIntA("renderer", "blood_roughness_percent", 7, ini) / 100.0f,
                          GetPrivateProfileIntA("renderer", "blood_albedo_percent", 55, ini) / 100.0f);

    gta2dx9::SetCarLampSize(GetPrivateProfileIntA("renderer", "car_lamp_size_percent",
        static_cast<int>(gta2dx9::kDefaultCarLampSize * 100.0f + 0.5f), ini) / 100.0f);

    // The arrows and target markers move with the world, not with the game's camera.
    gta2dx9::SetHudWorldFollow(GetPrivateProfileIntA("renderer", "hud_world_follow",
        gta2dx9::kDefaultHudWorldFollow ? 1 : 0, ini) != 0);
    // How much the view eases the game's camera: 0 is the game's own, 100 the
    // default, 200 twice as slow to follow a swing.
    gta2dx9::SetCameraSmoothing(GetPrivateProfileIntA("renderer", "camera_smooth_percent",
        static_cast<int>(gta2dx9::kDefaultCameraSmoothing * 100.0f + 0.5f), ini) / 100.0f);

    // Car lamps as our own small quads rather than GTA2's whole-car one.
    gta2dx9::SetOwnCarLamps(GetPrivateProfileIntA("renderer", "own_car_lamps",
                                                  gta2dx9::kDefaultOwnCarLamps ? 1 : 0, ini) != 0);

    // Whether the intro movie plays. Decided here rather than by GTA2's own
    // do_play_movie, and either way it never goes near DirectDraw.
    g_intro =
        GetPrivateProfileIntA("renderer", "intro", gta2dx9::kDefaultIntro ? 1 : 0, ini) != 0;

    gta2dx9::SetSpriteRoll(
        GetPrivateProfileIntA("renderer", "sprite_roll_thousandths",
                              static_cast<int>(gta2dx9::kDefaultSpriteRoll * 1000.0f + 0.5f), ini)
        / 1000.0f);

    // Dump every distinct frame of artwork as a TGA, and write the classification
    // numbers beside it. On by default: the files are a few kilobytes each and a
    // few hundred per session, and it is the only way to find a sprite whose
    // black rim was missed.
    gta2dx9::SetTextureDumping(GetPrivateProfileIntA("renderer", "dump_textures", 1, ini) != 0);

    // High-resolution tiles from gta2dx9_textures_hd\ beside the game (see
    // tools/upscale_textures.py), and the dump they are made from: dump_tiles=1
    // writes every tile the world uses to gta2dx9_tiles\ at level load.
    {
        char dir[MAX_PATH];
        PathBesideGame("gta2dx9_textures_hd", dir, sizeof(dir));
        gta2::SetHdTextureDir(dir);
        // Photo-material versions of the tiles (tools/photoreal_tiles.py) in its photo\ subfolder.
        if (GetPrivateProfileIntA("renderer", "photo_tiles", 1, ini) != 0) {
            char photo[MAX_PATH];
            snprintf(photo, sizeof(photo), "%s\\photo", dir);
            gta2::SetPhotoTextureDir(photo);
        }
        // Road markings re-authored over the photo asphalt (tools/reauthor_road_markings.py) in roads\.
        if (GetPrivateProfileIntA("renderer", "road_markings", 1, ini) != 0) {
            char roads[MAX_PATH];
            snprintf(roads, sizeof(roads), "%s\\roads", dir);
            gta2::SetRoadTextureDir(roads);
        }
        gta2::SetToneMatch(GetPrivateProfileIntA("renderer", "tone_match", 1, ini) != 0);
        gta2::SetHdTileMaxSize(GetPrivateProfileIntA("renderer", "hd_tile_max", 512, ini));
        gta2::SetWaterEffect(GetPrivateProfileIntA("renderer", "water_effect", 1, ini) != 0);
        gta2::SetWaterShader(GetPrivateProfileIntA("renderer", "water_shader", 1, ini) != 0);
        gta2::SetWaterTuning(GetPrivateProfileIntA("renderer", "water_waves", 100, ini) / 100.0f,
                             GetPrivateProfileIntA("renderer", "water_reflection", 100, ini) / 100.0f,
                             GetPrivateProfileIntA("renderer", "water_foam", 100, ini) / 100.0f);
        gta2::SetWindowGlow(GetPrivateProfileIntA("renderer", "window_glow", 1, ini) != 0);
        gta2::SetStairRailings(GetPrivateProfileIntA("renderer", "stair_railings", 1, ini) != 0);   // STAIR-RAILINGS; GTA2DX9_STAIR_RAILINGS overrides
        gta2::SetAnisotropy(GetPrivateProfileIntA("renderer", "anisotropy", 0, ini));
        if (GetPrivateProfileIntA("renderer", "dump_tiles", 0, ini) != 0) {
            PathBesideGame("gta2dx9_tiles", dir, sizeof(dir));
            gta2::SetTileDumpDir(dir);
        }
        // DISTRICTS-POC: the facade kit (src/district_kit.h) from gta2dx9_districts\ beside the game.
        {
            char kdir[MAX_PATH];
            PathBesideGame("gta2dx9_districts", kdir, sizeof(kdir));
            gta2::SetDistrictKit(GetPrivateProfileIntA("districts", "facade_kit", 0, ini) != 0, kdir);
        }
    }

    // Our own frame cap, because GTA2's is a checkbox: its pacer waits on a
    // hardcoded 33 ms step and the two registry values only turn that waiting on
    // and off. 0 leaves the game free-running. Note that the game advances its
    // simulation one step per frame, so this sets the speed as well as the
    // smoothness - see frame_limiter.h.
    gta2dx9::FrameLimitSet(
        static_cast<float>(IniIntRange("renderer", "fps_cap", 30, 0, 1000, ini)));

    // The day/night cycle. Hours and minutes rather than a float, because the ini
    // API only reads integers; 0200 is 2 am.
    gta2dx9::TimeOfDaySettings& tod = gta2dx9::TimeOfDay();
    tod.enabled = GetPrivateProfileIntA("timeofday", "enabled", 1, ini) != 0;
    const int start = IniHhmm("timeofday", "start_hhmm", 200, ini);
    tod.startHour = static_cast<float>(start / 100) + static_cast<float>(start % 100) / 60.0f;
    // The clock stopped: every level then starts and stays at start_hhmm, for
    // anyone who would rather play at one time of day.
    tod.paused = GetPrivateProfileIntA("timeofday", "paused", 0, ini) != 0;
    // Tenths, like the camera angles: the ini API only reads integers, and 10 is
    // the default one real second to one game minute.
    tod.minutesPerSecond =
        IniIntRange("timeofday", "game_minutes_per_second_tenths", 10, 0, 10000, ini) / 10.0f;
    tod.latitudeDeg =
        IniIntRange("timeofday", "latitude_tenths", 400, -900, 900, ini) / 10.0f;
    tod.declinationDeg =
        IniIntRange("timeofday", "declination_tenths", 0, -300, 300, ini) / 10.0f;
    const int lightsOff = IniHhmm("timeofday", "lights_off_hhmm", 600, ini);
    const int lightsOn = IniHhmm("timeofday", "lights_on_hhmm", 1800, ini);
    tod.lightsOffHour =
        static_cast<float>(lightsOff / 100) + static_cast<float>(lightsOff % 100) / 60.0f;
    tod.lightsOnHour =
        static_cast<float>(lightsOn / 100) + static_cast<float>(lightsOn % 100) / 60.0f;
    tod.lightsStaggerMinutes = static_cast<float>(IniIntRange("timeofday", "lights_stagger_minutes", 40, 0, 180, ini));
    // Under Remix: the exposure cap and the sky fill by day and by night (tenths; 0
    // leaves the option to rtx.conf), switched when the sun crosses the horizon.
    tod.dayMaxExposure =
        GetPrivateProfileIntA("timeofday", "remix_day_max_exposure_tenths", 60, ini) / 10.0f;
    tod.nightMaxExposure =
        GetPrivateProfileIntA("timeofday", "remix_night_max_exposure_tenths", 30, ini) / 10.0f;
        tod.nightFixedExposure = GetPrivateProfileIntA("timeofday", "remix_night_fixed_exposure_tenths", 30, ini) / 10.0f;
    tod.twilightMaxExposure = GetPrivateProfileIntA("timeofday", "remix_twilight_max_exposure_tenths", 50, ini) / 10.0f;
    tod.dayTargetYf = IniIntRange("timeofday", "remix_day_target_yf_milli", 130, 10, 900, ini) / 1000.0f;
    tod.nightTargetYf = IniIntRange("timeofday", "remix_night_target_yf_milli", 600, 10, 2000, ini) / 1000.0f;
    tod.dayEmissive = IniIntRange("timeofday", "remix_day_emissive_percent", 20, 0, 100, ini) / 100.0f;
    tod.nightMoonScale = IniIntRange("timeofday", "remix_night_moon_percent", 50, 0, 100, ini) / 100.0f;
    tod.nightMoonSoftDeg = IniIntRange("timeofday", "remix_night_moon_soft_tenths", 100, 4, 300, ini) / 10.0f;
    tod.nightAirglow = GetPrivateProfileIntA("timeofday", "remix_night_airglow_milli", 8, ini) / 1000.0f;
    tod.twilightAirglow = GetPrivateProfileIntA("timeofday", "remix_twilight_airglow_milli", 140, ini) / 1000.0f;
    tod.nightLookBelowDeg = IniIntRange("timeofday", "remix_night_look_below_tenths", -120, -180, -10, ini) / 10.0f;
    tod.daySkyFill = GetPrivateProfileIntA("timeofday", "remix_day_sky_fill_tenths", 30, ini) / 10.0f;
    tod.nightSkyFill =
        GetPrivateProfileIntA("timeofday", "remix_night_sky_fill_tenths", 10, ini) / 10.0f;
    tod.playerFill = GetPrivateProfileIntA("timeofday", "remix_player_fill_percent", 25, ini) / 100.0f;
    gta2dx9::TimeOfDayReset();

    // The sky of the street-level views. See sky.h and the [sky] section.
    {
        gta2::SkySettings& sky = gta2::SkyConfig();
        sky.enabled = GetPrivateProfileIntA("sky", "enabled", 1, ini) != 0;
        {
            // FIX-STABILITY-1: "auto" (or no key) = 1 under a Remix runtime, 0 without; see SkySettings.
            char follow[16] = {};
            GetPrivateProfileStringA("sky", "follow_clock", "auto", follow, sizeof(follow), ini);
            sky.followClockAuto = _stricmp(follow, "auto") == 0 || follow[0] == '\0';
            sky.followClock = !sky.followClockAuto && atoi(follow) != 0;
        }
        sky.sunElevationDeg = GetPrivateProfileIntA("sky", "sun_elevation_tenths", 240, ini) / 10.0f;
        sky.sunAzimuthDeg = GetPrivateProfileIntA("sky", "sun_azimuth_tenths", 2350, ini) / 10.0f;
        sky.fogStart = static_cast<float>(GetPrivateProfileIntA("sky", "fog_start_blocks", 18, ini));
        sky.fogEnd = static_cast<float>(GetPrivateProfileIntA("sky", "fog_end_blocks", 130, ini));
        if (sky.fogEnd < sky.fogStart + 5.0f) sky.fogEnd = sky.fogStart + 5.0f;
        sky.cloudCover = GetPrivateProfileIntA("sky", "cloud_cover_percent", 45, ini) / 100.0f;
        sky.ambient = GetPrivateProfileIntA("sky", "ambient_percent", 80, ini) / 100.0f;
        sky.sunLight = GetPrivateProfileIntA("sky", "sun_light_percent", 40, ini) / 100.0f;
        gta2dx9::Log("sky: %s, sun %s at elevation %.0f azimuth %.0f, fog %.0f..%.0f blocks, clouds %.0f%%, ambient %.0f%% sun %.0f%%",
                     sky.enabled ? "on in the street views" : "off", sky.followClockAuto ? "from the clock under Remix, fixed without (follow_clock=auto)" : sky.followClock ? "from the clock" : "fixed",
                     sky.sunElevationDeg, sky.sunAzimuthDeg, sky.fogStart, sky.fogEnd, sky.cloudCover * 100.0f,
                     sky.ambient * 100.0f, sky.sunLight * 100.0f);
    }

    // The effective sprite numbers, not the compiled-in ones. gta2dx9.ini's
    // template used to carry a stale copy of the ride height and quietly override
    // the code with it for several builds; printing what actually took effect is
    // what would have caught that on the first run.
    Log("loaded as %s; mode=%s backend=%s fps_cap=%.0f tod=%s@%05.2f", OwnModuleLeaf(),
        g_mode == Mode::Takeover ? "takeover" : "proxy", g_backendName,
        gta2dx9::FrameLimitFps(), tod.enabled ? "on" : "off", tod.startHour);
    Log("sprites: conform=%s height=%.3f roll=%.2f fallback_lift=%.3f stack_step=%.3f blocks",
        gta2dx9::SpriteConform() ? "on" : "off", gta2dx9::SpriteHeight(), gta2dx9::SpriteRoll(),
        gta2dx9::SpriteLift(), gta2dx9::SpriteStackStep());
}

bool BindBackend() {
    g_backend = LoadLibraryA(g_backendName);
    if (g_backend == g_self) {
        // Belt and braces against the name juggling above: loading ourselves as
        // the backend would recurse through every export until the stack ran out.
        Log("FATAL: backend '%s' resolved to this DLL; refusing to proxy to myself",
            g_backendName);
        g_backend = nullptr;
        return false;
    }
    if (!g_backend) {
        Log("FATAL: cannot load backend '%s' (error %lu)", g_backendName, GetLastError());
        return false;
    }
    int missing = 0;
    for (const Binding& binding : kBindings) {
        *binding.slot = reinterpret_cast<void*>(GetProcAddress(g_backend, binding.name));
        if (!*binding.slot) ++missing;
    }
    Log("backend bound, %d missing", missing);
    return true;
}

bool Proxying() { return g_mode == Mode::Proxy; }

void PresentMovieFrame(const void* pixels, int width, int height, int pitch) {
    g_world.ShowMovieFrame(pixels, width, height, pitch);
}

template <typename Fn>
Fn Backend(void* slot) { return reinterpret_cast<Fn>(slot); }

using gta2dx9::TextureRecord;

WNDPROC g_originalWndProc = nullptr;

// Alt+F4 does not necessarily reach gbh_CloseScreen, so the device is also
// released straight off the window's own close message. Without this the game
// exits its loop while D3D9 still holds the window, leaving the process alive
// and the desktop in a half-torn-down state.
// The game window is gone and the game is meant to be gone with it. If the
// process is still there a few seconds later, something in the game's or the
// bridge's own teardown is stuck, and the person is left looking at a window
// that takes no input and has to kill it by hand. End it for them.
DWORD WINAPI QuitWatchdog(LPVOID) {
    Sleep(4000);
    Log("quit watchdog: process still alive 4 s after the game window closed; ending it");
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}

// The thread above does not survive the way GTA2 quits: it calls ExitProcess, which
// ends every other thread first and then hangs in some module's teardown - after
// which no thread of ours is left to do anything. A separate process is. This one
// waits a few seconds and ends the game by process id; if the game has exited by
// itself by then, taskkill finds nothing and does nothing.
//
// Everything it runs is named by its full path under the Windows system folder, and the helper
// starts with that folder as its working directory. Nothing is looked up through the search path,
// so a cmd.exe, ping.exe or taskkill.exe that someone has put in the game folder is never run.
void SpawnQuitKiller() {
    wchar_t sysDir[MAX_PATH] = {};
    const UINT length = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (length == 0 || length >= MAX_PATH - 20) {
        Log("quit watchdog: could not find the Windows sysDir folder (error %lu)", GetLastError());
        return;
    }
    wchar_t shell[MAX_PATH] = {};
    wsprintfW(shell, L"%s\\cmd.exe", sysDir);
    wchar_t command[1400] = {};
    // cmd /c "<line>": the outer quotes are removed by cmd, which leaves the two quoted program paths.
    wsprintfW(command,
              L"\"%s\" /c \"\"%s\\ping.exe\" -n 6 127.0.0.1 >nul & \"%s\\taskkill.exe\" /F /PID %lu >nul 2>&1\"",
              shell, sysDir, sysDir, GetCurrentProcessId());
    STARTUPINFOW startup = {};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION info = {};
    if (CreateProcessW(shell, command, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                       sysDir, &startup, &info)) {
        CloseHandle(info.hThread);
        CloseHandle(info.hProcess);
        Log("quit watchdog: helper process started, will end the game in ~5 s if it is still there");
    } else {
        Log("quit watchdog: could not start the helper process (error %lu)", GetLastError());
    }
}

// ---- Where the game is when it stalls or closes -------------------------------------------
//
// The Options screen freezes the game for seconds, or closes its window, and nothing in the
// log says what it is doing. Two aids, both log-only:
//  - every address on a call stack is written as module+offset, so a window that is destroyed
//    or a thread that is stuck can be traced to the code that did it;
//  - a sampler thread watches the frame heartbeat, and when the game thread has not drawn a
//    frame for 1.5 s it stops that thread for a moment, copies its registers and the return
//    addresses on its stack, lets it go and logs them.
volatile DWORD g_beat = 0;          // tick count at the last gbh_BeginScene
volatile LONG g_frameCount = 0;     // gbh_BeginScene calls since the DLL loaded (FIX-HANG-1: arms the stall watchdog)
volatile LONG g_shuttingDown = 0;
DWORD g_gameThread = 0;

void DescribeAddress(const void* address, char* out, size_t size) {
    HMODULE module = nullptr;
    char leaf[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCSTR>(address), &module) && module) {
        char path[MAX_PATH] = {};
        if (GetModuleFileNameA(module, path, MAX_PATH)) {
            const char* slash = strrchr(path, '\\');
            strncpy_s(leaf, slash ? slash + 1 : path, _TRUNCATE);
        }
        _snprintf_s(out, size, _TRUNCATE, "%s+0x%X", leaf,
                    static_cast<unsigned>(reinterpret_cast<const char*>(address) -
                                          reinterpret_cast<const char*>(module)));
    } else {
        _snprintf_s(out, size, _TRUNCATE, "%p", address);
    }
}

void LogBacktrace(const char* why) {
    void* frames[28] = {};
    const USHORT count = CaptureStackBackTrace(1, 28, frames, nullptr);
    char line[1024] = {};
    size_t at = 0;
    for (USHORT i = 0; i < count && at + 64 < sizeof(line); ++i) {
        char one[160];
        DescribeAddress(frames[i], one, sizeof(one));
        at += _snprintf_s(line + at, sizeof(line) - at, _TRUNCATE, "%s%s", i ? " < " : "", one);
    }
    Log("%s: call stack %s", why, line);
}

bool LooksLikeReturnAddress(const uint8_t* p) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
    if (!(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                         PAGE_EXECUTE_WRITECOPY))) return false;
    // A return address follows a call: E8 rel32 five bytes back, or FF /2 two to seven back.
    GTA2_TRY {
        if (p[-5] == 0xE8) return true;
        if (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10) return true;
        if (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10) return true;
        if (p[-6] == 0xFF && (p[-5] & 0x38) == 0x10) return true;
    } GTA2_EXCEPT {
    }
    return false;
}

// ---- FIX-STABILITY-2: GTA2's paused-while-minimised pump, and keeping it from ever starting ----------
//
// The owner's 5090 freeze (owner-5090-minimize-fatal, proven live by the operator): on WM_KILLFOCUS
// gta2.exe's window procedure (0x4D0B2B, a fullscreen mode) calls ShowWindow(game, SW_SHOWMINNOACTIVE);
// the WM_SIZE SIZE_MINIMIZED that follows sets the byte at 0x673F50 to 2 (0x4D0C28; SIZE_RESTORED and
// SIZE_MAXIMIZED set it back to 0 at 0x4D0C12), and WinMain's loop (the PeekMessage at gta2.exe+0xD150B,
// 0x4D14FB..0x4D153D) spins on PeekMessage for as long as the byte is 2 and no message comes: no frame,
// one core at 100 percent. Under own_window=2 GTA2's window is not what the user sees, so nothing ever
// restores it and the pump never returns. An external SW_RESTORE ended it in under 700 ms on the 5090.
constexpr uintptr_t kGtaMinimisedFlag = 0x673F50;   // byte, gta2.exe .data (fixed image base 0x400000)

int GameMinimisedFlag() {
    return *reinterpret_cast<volatile const uint8_t*>(kGtaMinimisedFlag);
}

bool KeepGameWindowRestored() {
    return g_keepGameWindowRestored && g_world.PresentMode() == gta2dx9::PresentWindow::Topmost;
}

// Restores the game window from minimised without activating it (SW_SHOWNOACTIVATE, not SW_RESTORE:
// activating would pull the focus back from the window the user just switched to, and alt-tab would
// bounce), then sends it to the bottom of the z-order so the restored GTA2 window does not cover that
// other window either. The game goes on running behind it; our present window is out of the topmost
// band while the game is away (SetGameActive).
void UnminimiseGameWindow(HWND window, const char* why) {
    static int logged = 0;
    const DWORD start = GetTickCount();
    const int wasIconic = IsIconic(window) ? 1 : 0;
    if (wasIconic) ShowWindow(window, SW_SHOWNOACTIVATE);
    SetWindowPos(window, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (logged++ < 200) {
        // FIX-FOCUS-HANG: this line used to say "the game keeps running behind the window that took the focus".
        // It does not: GTA2 paused itself in its WM_KILLFOCUS handler (flag 0x6735A5) and runs again only when
        // its window gets WM_SETFOCUS. Keeping the window un-minimised only keeps the minimised pump (0x673F50)
        // out of it.
        Log("focus: game window kept un-minimised (%s): iconic %d -> %d in %lu ms, gta2 minimised flag %d, gta2 "
            "focus-paused flag %d; GTA2 stays paused until its window gets the focus back", why, wasIconic,
            IsIconic(window) ? 1 : 0, static_cast<unsigned long>(GetTickCount() - start), GameMinimisedFlag(),
            game::FocusPausedFlag());
    }
}

// From the stall sampler's thread, 4 times a second: the same fix as the operator's guard3.ps1, from
// inside, for a minimise that did not come through ClosingWndProc. ShowWindowAsync and PostMessage
// never wait for the game thread.
void WatchGameWindowMinimised() {
    static DWORD since = 0;
    static int fixes = 0;
    const HWND game = g_world.GameHwnd();
    if (!game || !KeepGameWindowRestored()) return;
    const bool iconic = IsIconic(game) != 0;
    const int flag = GameMinimisedFlag();
    if (!iconic && flag != 2) {
        since = 0;
        return;
    }
    const DWORD now = GetTickCount();
    if (!since) since = now;
    if (now - since < 500) return;   // ClosingWndProc restores at once; this is the backstop
    since = now;
    ++fixes;
    if (fixes <= 20 || fixes % 100 == 0) {
        Log("stall sampler: game window minimised (iconic=%d, gta2 minimised flag %d) for 500 ms: restoring it "
            "(#%d)", iconic ? 1 : 0, flag, fixes);
    }
    if (iconic) ShowWindowAsync(game, SW_SHOWNOACTIVATE);
    if (flag == 2) {
        RECT client = {};
        GetClientRect(game, &client);
        PostMessageA(game, WM_SIZE, SIZE_RESTORED, MAKELPARAM(client.right, client.bottom));
    }
}

// ---- FIX-FOCUS-HANG: GTA2's focus-loss pause, and making sure it always ends --------------------------
//
// The 5090 release blocker (front end and in game, 14 Nov; an 18.5 h hang after a 113 ms toast on 13 Nov):
// on WM_KILLFOCUS gta2.exe's window procedure (0x4D0B2B) runs Vid_CloseScreen, sets its paused byte 0x6735A5
// to 1 and minimises its window; WinMain's inner loop (0x4D14FB..0x4D1546, the PeekMessage returning to
// gta2.exe+0xD150B in every stall stack) keeps pumping messages and runs no frame while that byte is non-zero.
// Only WM_SETFOCUS to the game window clears it (0x4D0B0B, after re-setting the video mode and re-acquiring
// input). WM_ACTIVATEAPP is ignored by GTA2 (DefWindowProc) and WM_ACTIVATE only (un)acquires input, so the
// focus, not the activation, is what the game waits for. Under own_window=2 the picture is our window, and
// when it (or nothing, or another window of ours) ends up with the focus, the game window never gets it back.
//
// Policy: a real switch to another program pauses the game, as GTA2 always did (its input is lost anyway);
// the moment the foreground is ours again the game resumes, whichever of our windows has it.
//   - the present window hands any activation or focus straight to the game window (world_view.cpp);
//   - this watchdog, 4 times a second from the stall sampler's thread: paused for 500 ms while the foreground
//     window is the game window or our present window -> ask for the game focus (RequestGameFocus, run on the
//     game thread inside GTA2's own loop); still paused a second later with the game window already the
//     foreground -> post the WM_SETFOCUS it missed. Never acts while the foreground is another program's, or
//     another window of ours (a dialog).
void WatchGameFocusPause() {
    static DWORD pausedSince = 0, lastAsk = 0;
    static int asks = 0, synthetic = 0, episodes = 0;
    static bool loggedOther = false;
    static HWND lastForeground = nullptr;
    const HWND game = g_world.GameHwnd();
    if (!game || !g_focusWatchdog || g_world.PresentMode() != gta2dx9::PresentWindow::Topmost) return;
    const int paused = game::FocusPausedFlag();
    const DWORD now = GetTickCount();
    const HWND foreground = GetForegroundWindow();
    DWORD foregroundPid = 0;
    if (foreground) GetWindowThreadProcessId(foreground, &foregroundPid);
    const bool ours = foreground && foregroundPid == GetCurrentProcessId();
    const char* whose = !foreground ? "no window" : foreground == game ? "the game window"
                        : foreground == g_world.PresentHwnd() ? "our present window" : ours ? "another window of ours"
                        : "another program's window";
    if (!paused) {
        if (pausedSince) {
            Log("focus: GTA2 resumed after %lu ms paused for focus loss (episode %d; watchdog asks %d, synthetic "
                "WM_SETFOCUS %d); foreground %p (%s)", static_cast<unsigned long>(now - pausedSince), episodes, asks,
                synthetic, static_cast<void*>(foreground), whose);
        }
        pausedSince = 0;
        asks = synthetic = 0;
        loggedOther = false;
        return;
    }
    if (!pausedSince) {
        pausedSince = now;
        lastAsk = 0;
        lastForeground = foreground;
        ++episodes;
        Log("focus: GTA2 paused itself for focus loss (flag 0x6735A5 = %d, episode %d): no game frame until its "
            "window gets WM_SETFOCUS; foreground %p (%s), game window %p, present window %p", paused, episodes,
            static_cast<void*>(foreground), whose, static_cast<void*>(game), static_cast<void*>(g_world.PresentHwnd()));
        return;
    }
    if (foreground != lastForeground) {
        Log("focus: while GTA2 is paused the foreground moved %p -> %p (%s)", static_cast<void*>(lastForeground),
            static_cast<void*>(foreground), whose);
        lastForeground = foreground;
        loggedOther = false;
    }
    if (now - pausedSince < 500) return;
    // Only our two windows count: a dialog of this process (a message box, a plugin's window) keeps its focus.
    const bool mine = ours && (foreground == game || foreground == g_world.PresentHwnd());
    if (!mine) {
        if (!loggedOther) {
            loggedOther = true;
            Log("focus: GTA2 paused %lu ms, the foreground is %s (%p): the game waits for the player to come back "
                "(a click on the picture or alt-tab to GTA2 resumes it)", static_cast<unsigned long>(now - pausedSince),
                whose, static_cast<void*>(foreground));
        }
        return;
    }
    // Backing off: 500 ms, 1 s, 2 s, ... up to 5 s between attempts.
    const DWORD gap = asks < 1 ? 0 : (asks < 4 ? (500u << (asks - 1)) : 5000u);
    if (lastAsk && now - lastAsk < gap) return;
    lastAsk = now;
    ++asks;
    const bool posted = gta2dx9::RequestGameFocus(3);
    if (asks <= 20 || asks % 50 == 0) {
        Log("focus: watchdog: GTA2 paused %lu ms with the foreground ours (%s %p): asking for the game focus "
            "(#%d%s)", static_cast<unsigned long>(now - pausedSince), whose, static_cast<void*>(foreground), asks,
            posted ? "" : ", could not post");
    }
    if (asks >= 2 && foreground == game) {
        // The game window is the foreground and GTA2 still waits: the WM_SETFOCUS was lost (or the focus sits
        // on no window of the thread). Its own handler is the resume path; posting it is what Windows would
        // have sent.
        ++synthetic;
        PostMessageA(game, WM_SETFOCUS, 0, 0);
        if (synthetic <= 20 || synthetic % 50 == 0)
            Log("focus: watchdog: the game window is the foreground but GTA2 is still paused: posted WM_SETFOCUS (#%d)",
                synthetic);
    }
}

// QA5090-TDR (5090 QA round 1, storm night: a GPU TDR right after a Remix camera cut, VK_ERROR_DEVICE_LOST in
// remix-dxvk.log, "Exiting after GPU device loss"): the bridge client then waits for the dead server forever and the
// game thread never comes back (865 s until it was killed). A Remix device is not recovered after a loss, so once the
// game thread has been stuck for kLostAfterMs and the runtime's own log says the device was lost, the game is ended
// with a log line instead of leaving a frozen window. A long stall without that line (a cold shader cache) is left
// alone. True when it ended the process (never returns then).
bool EndOnRemixDeviceLoss(DWORD idleMs) {
    constexpr DWORD kLostAfterMs = 6000;
    static DWORD lastCheck = 0;
    if (idleMs < kLostAfterMs || GetTickCount() - lastCheck < 2000) return false;
    lastCheck = GetTickCount();
    char path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameA(nullptr, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return false;
    char* slash = strrchr(path, '\\');
    if (!slash || static_cast<size_t>(slash - path) + 40 >= MAX_PATH) return false;
    strcpy(slash + 1, "rtx-remix\\logs\\remix-dxvk.log");
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size = {};
    GetFileSizeEx(f, &size);
    static char tail[32769];
    DWORD got = 0;
    const LONGLONG from = size.QuadPart > 32768 ? size.QuadPart - 32768 : 0;
    LARGE_INTEGER at; at.QuadPart = from;
    SetFilePointerEx(f, at, nullptr, FILE_BEGIN);
    ReadFile(f, tail, 32768, &got, nullptr);
    CloseHandle(f);
    tail[got] = 0;
    for (DWORD i = 0; i < got; ++i) if (!tail[i]) tail[i] = ' ';
    const char* hit = strstr(tail, "VK_ERROR_DEVICE_LOST");
    if (!hit) hit = strstr(tail, "after GPU device loss");
    if (!hit) return false;
    const char* line = hit;
    while (line > tail && line[-1] != '\n') --line;
    char quoted[200] = {};
    for (size_t k = 0; k + 1 < sizeof quoted && line[k] && line[k] != '\r' && line[k] != '\n'; ++k) quoted[k] = line[k];
    Log("stall sampler: GPU device lost under RTX Remix (remix-dxvk.log: \"%s\"); the game thread has waited %lu ms on the "
        "lost device and cannot come back: ending the game instead of a frozen window", quoted, static_cast<unsigned long>(idleMs));
    gta2dx9::LogFlush();
    TerminateProcess(GetCurrentProcess(), 0xDEAD);
    return true;
}

DWORD WINAPI StallSampler(LPVOID) {
    HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                               FALSE, g_gameThread);
    if (!thread) {
        Log("stall sampler: cannot open the game thread (error %lu)", GetLastError());
        return 0;
    }
    int samples = 0;
    DWORD lastSample = 0;
    // FIX-FOCUS-HANG: the first kStacksPerStall samples of every new stall get a stack (the 5090 freeze
    // after 60 earlier short stalls had "no stack: past the sample cap"); kMaxStackLines bounds the session.
    constexpr int kStacksPerStall = 3;
    constexpr int kMaxStackLines = 600;
    int stackLines = 0, stalls = 0;
    // FIX-REMIX-NIGHT (pt-remix-ultra-cold-cache-freeze-on-first-view-switch): after the first 60 stack
    // samples the sampler used to stop, so a stall that went on (a Remix server compiling for minutes on a
    // cold shader cache) left the log silent from 49 s on. Past the cap it now writes one short line every
    // 5 s while the thread is idle, and one when it comes back, with no stack walk.
    DWORD stallBeat = 0, longest = 0;
    // FIX-DEADLOCK-1: the game thread at one address for kDumpAfterMs of a stall gets every thread of
    // the process dumped once (thread_watch.cpp), at most kMaxDumps times a session.
    constexpr DWORD kDumpAfterMs = 5000;
    constexpr int kMaxDumps = 3;
    uintptr_t stuckPc = 0;
    DWORD stuckSince = 0, lastCapture = 0;
    bool dumped = false;
    int dumps = 0;
    gta2dx9::NameThisThread("stall sampler");
    while (!g_shuttingDown) {
        Sleep(250);
        gta2dx9::StallDumpTestPoll();
        gta2dx9::GuardedFaultsReport();
        WatchGameWindowMinimised();   // FIX-STABILITY-2
        WatchGameFocusPause();        // FIX-FOCUS-HANG
        {
            static DWORD lastCounters = 0;
            if (GetTickCount() - lastCounters > 60000) {   // FIX-HANG-1: once a minute
                lastCounters = GetTickCount();
                gta2dx9::crash::LogSuspendCounters();
            }
        }
        gta2dx9::BridgeGuardHeapInstall();   // FIX-HANG-1: [devtools] bridge_guard_heap (a no-op until the bridge's d3d9.dll is loaded)
        const DWORD beat = g_beat;
        const DWORD now = GetTickCount();
        // FIX-STABILITY-1: minimised, the game thread is meant to be idle in its message loop; it is not
        // stopped and walked (a suspend there sat inside USER32/MSCTF on the owner box) until it is back.
        {
            static bool heldLogged = false;
            if (g_world.GameParked()) {
                if (!heldLogged) Log("stall sampler: game window minimised; not sampling the game thread until it is restored");
                heldLogged = true;
                continue;
            }
            heldLogged = false;
        }
        if (stallBeat && beat != stallBeat) {
            if (samples > 0 || longest >= 5000)
                Log("stall sampler: game thread back after %lu ms idle (stall %d)", static_cast<unsigned long>(longest), stalls);
            stallBeat = 0;
            longest = 0;
            stuckPc = 0;
            dumped = false;
            samples = 0;
        }
        // FIX-HANG-1: while the game is healthy, remember where the Remix server process is (ServerBusy needs it later).
        {
            static DWORD lastServerScan = 0;
            if (beat && now - beat < 1000 && now - lastServerScan > 10000) {
                lastServerScan = now;
                gta2dx9::crash::RefreshServerPid();
            }
        }
        if (!beat || now - beat < 1500) continue;
        if (!stallBeat) ++stalls;
        stallBeat = beat;
        longest = now - beat;
        if (!game::FocusPausedFlag()) EndOnRemixDeviceLoss(now - beat);   // QA5090-TDR
        const bool capped = samples >= kStacksPerStall || stackLines >= kMaxStackLines;
        if (capped && now - lastSample >= 5000) {
            lastSample = now;
            Log("stall sampler: game thread idle %lu ms (stall %d; stack logged at its start%s), gta2 focus-paused flag %d, "
                "foreground %p", static_cast<unsigned long>(now - beat), stalls,
                stackLines >= kMaxStackLines ? ", now past the session cap" : "", game::FocusPausedFlag(),
                static_cast<void*>(GetForegroundWindow()));
        }
        // Past the cap the thread is still looked at once a second (no line), for the dump below.
        if (capped && (dumped || dumps >= kMaxDumps || now - lastCapture < 1000)) continue;
        if (!capped && now - lastSample < 1000) continue;
        if (!capped) lastSample = now;
        lastCapture = now;
        uintptr_t pc = 0, sp = 0;
        uintptr_t stackWords[512] = {};
        int words = 0;
        if (SuspendThread(thread) == static_cast<DWORD>(-1)) continue;
        CONTEXT context = {};
        context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (GetThreadContext(thread, &context)) {
#ifdef _M_IX86
            pc = context.Eip;
            sp = context.Esp;
#else
            pc = context.Rip;
            sp = context.Rsp;
#endif
            SIZE_T got = 0;
            if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(sp), stackWords,
                                  sizeof(stackWords), &got)) {
                words = static_cast<int>(got / sizeof(uintptr_t));
            } else {
                for (; words < 512; ++words) {   // up to the end of the readable stack
                    if (!ReadProcessMemory(GetCurrentProcess(),
                                           reinterpret_cast<LPCVOID>(sp + words * sizeof(uintptr_t)),
                                           &stackWords[words], sizeof(uintptr_t), &got)) break;
                }
            }
        }
        ResumeThread(thread);   // before anything that logs: the game thread must not hold us up
        if (pc && pc == stuckPc) {
            if (!dumped && dumps < kMaxDumps && now - stuckSince >= kDumpAfterMs) {
                dumped = true;
                ++dumps;
                Log("stall sampler: game thread at the same address for %lu ms (idle %lu ms): dumping every thread",
                    static_cast<unsigned long>(now - stuckSince), static_cast<unsigned long>(now - beat));
                gta2dx9::DumpAllThreads(g_gameThread, stackWords, words);
            }
        } else {
            stuckPc = pc;
            stuckSince = now;
        }
        if (capped) continue;
        ++samples;
        ++stackLines;
        if (!pc) continue;
        char where[160];
        DescribeAddress(reinterpret_cast<const void*>(pc), where, sizeof(where));
        char line[1400] = {};
        size_t at = 0;
        int found = 0;
        for (int i = 0; i < words && found < 20 && at + 64 < sizeof(line); ++i) {
            const uint8_t* candidate = reinterpret_cast<const uint8_t*>(stackWords[i]);
            if (stackWords[i] < 0x10000 || !LooksLikeReturnAddress(candidate)) continue;
            char one[160];
            DescribeAddress(candidate, one, sizeof(one));
            at += _snprintf_s(line + at, sizeof(line) - at, _TRUNCATE, "%s%s", found ? " < " : "", one);
            ++found;
        }
        // FIX-STABILITY-2: say "minimised" when that is what it is (the owner's log had only win32u+0x11AC).
        const HWND gameWindow = g_world.GameHwnd();
        const int iconic = gameWindow && IsIconic(gameWindow) ? 1 : 0;
        const int minimisedFlag = GameMinimisedFlag();
        char state[240] = "";
        if (iconic || minimisedFlag == 2) {
            _snprintf_s(state, sizeof(state), _TRUNCATE,
                        " [game window minimised: iconic=%d, gta2 minimised flag %d: GTA2's paused pump]", iconic,
                        minimisedFlag);
        } else if (game::FocusPausedFlag()) {
            const HWND foreground = GetForegroundWindow();
            DWORD foregroundPid = 0;
            if (foreground) GetWindowThreadProcessId(foreground, &foregroundPid);
            _snprintf_s(state, sizeof(state), _TRUNCATE,
                        " [GTA2 paused for focus loss: flag 0x6735A5=%d, waiting for WM_SETFOCUS; foreground %p (%s)]",
                        game::FocusPausedFlag(), static_cast<void*>(foreground),
                        foregroundPid == GetCurrentProcessId() ? "ours" : foreground ? "another process" : "none");
        }
        Log("stall sampler: game thread idle %lu ms (stall %d, sample %d)%s at %s, callers %s",
            static_cast<unsigned long>(now - beat), stalls, samples, state, where, line);
    }
    CloseHandle(thread);
    return 0;
}

// FIX-HANG-1: GTA2 runs no frame by design while it is paused for a focus loss or minimised (plain reads, no allocation:
// the stall watchdog thread calls this).
bool StallByDesign() {
    const HWND window = g_world.GameHwnd();
    return g_shuttingDown || game::FocusPausedFlag() || GameMinimisedFlag() == 2 || g_world.GameParked() || (window && IsIconic(window));
}

void StartStallSampler(DWORD gameThread) {
    static bool started = false;
    if (started || !gameThread) return;
    started = true;
    g_gameThread = gameThread;
    gta2dx9::crash::SetGameThread(gameThread, &g_beat);
    gta2dx9::crash::StartWatchdog(StallByDesign, &g_frameCount, 450);   // FIX-HANG-1: hang_kill_ms (6 s) ends a stuck game with a report
    {
        // FIX-HANG-1 diagnostics: [devtools] stall_sampler=0 leaves the old sampler thread (which suspends the game thread to read
        // its stack) out, to tell a hang it causes from one it merely logs. Also drops the window and focus watchdogs it runs.
        char ini[MAX_PATH];
        PathBesideGame("gta2dx9.ini", ini, sizeof(ini));
        if (!GetPrivateProfileIntA("devtools", "stall_sampler", 1, ini)) { Log("stall sampler: OFF ([devtools] stall_sampler=0)"); return; }
    }
    if (HANDLE thread = CreateThread(nullptr, 0, StallSampler, nullptr, 0, nullptr)) CloseHandle(thread);
}

// ---- FIX-STABILITY-1: focus loss, minimise, and the process's last words --------------------------
//
// owner-5090-minimize-fatal / owner-5090-crash: on the owner's 5090 a focus change minimised GTA2's
// window, the game thread sat in USER32 for seconds and the process ended with 0x40000015 at
// gta2dx9.dll+0x381c50, which the link map of that build (8437686) names as
// __gnu_cxx::__verbose_terminate_handler: a C++ exception nobody caught, std::terminate, abort. The
// mingw DLL unwinds with DWARF tables, which stop at the first frame that is not ours (gta2.exe calling
// gbh_EndScene, USER32 calling a window procedure), so any throw on the game thread ended the process
// and libstdc++ wrote why to a stderr nobody reads. Now: the frame entry points catch and log it and
// drop the frame; anything that still reaches std::terminate, abort or an unhandled exception writes a
// FAULT line with the exception, the window state, the last window message and the device first.
volatile LONG g_lastMessage = 0;
volatile LONG g_lastWparam = 0;
volatile DWORD g_lastMessageTick = 0;
volatile LONG g_simulatingFocusLoss = 0;   // [devtools] simulate_focus_loss is sending the messages
// FIX-FOCUS-HANG devtools (simulate_focus_loss_mode=3): until this tick, WM_SETFOCUS to the game window is
// dropped. Wine gives the focus back to a window restored with SW_SHOWNOACTIVATE (so GTA2 resumes at once and
// Tokyo never froze); Windows does not. Dropping it here is the Windows behaviour, under Wine.
volatile DWORD g_testDropSetFocusUntil = 0;

void DescribeCurrentException(char* out, size_t size) {
    _snprintf_s(out, size, _TRUNCATE, "no exception in flight");
    std::exception_ptr current = std::current_exception();
    if (!current) return;
    const char* type = "?";
#ifndef _MSC_VER
    if (const std::type_info* t = abi::__cxa_current_exception_type()) type = t->name();
#endif
    try {
        std::rethrow_exception(current);
    } catch (const std::exception& e) {
        _snprintf_s(out, size, _TRUNCATE, "%s: %s", type, e.what());
    } catch (...) {
        _snprintf_s(out, size, _TRUNCATE, "%s (not a std::exception)", type);
    }
}

void LogProcessState(const char* why) {
    const HWND game = g_world.GameHwnd();
    const HWND ours = g_world.PresentHwnd();
    const HWND foreground = GetForegroundWindow();
    DWORD foregroundPid = 0;
    if (foreground) GetWindowThreadProcessId(foreground, &foregroundPid);
    const DWORD tick = g_lastMessageTick;
    Log("FAULT: %s, thread %lu (game thread %lu): game window %p iconic=%d visible=%d, present window %p "
        "visible=%d, foreground %p (%s), parked=%d active=%d; last game-window message %ld wparam %lx %lu ms ago; "
        "device %s, frame %d",
        why, GetCurrentThreadId(), g_gameThread, static_cast<void*>(game), game ? IsIconic(game) : -1,
        game ? IsWindowVisible(game) : -1, static_cast<void*>(ours), ours ? IsWindowVisible(ours) : -1,
        static_cast<void*>(foreground), foregroundPid == GetCurrentProcessId() ? "ours" : "another process",
        g_world.GameParked() ? 1 : 0, g_world.GameActive() ? 1 : 0, static_cast<long>(g_lastMessage),
        static_cast<unsigned long>(g_lastWparam), tick ? static_cast<unsigned long>(GetTickCount() - tick) : 0ul,
        g_world.Ready() ? "up" : "not up", g_world.FrameCount());
    LogBacktrace("FAULT: call stack");
    gta2dx9::LogFlush();
}

// FIX-HANG-1: these three end the process, and must not hang doing it: no Log(), no std::string, no CRT heap
// (crash_safe.cpp writes the report from static buffers and ends the process).
std::terminate_handler g_previousTerminate = nullptr;
void OnTerminate() {
    static char why[200];
    const char* type = "?";
#ifndef _MSC_VER
    if (const std::type_info* t = abi::__cxa_current_exception_type()) type = t->name();
#endif
    strncpy_s(why, sizeof(why), "std::terminate (uncaught C++ exception of type ", _TRUNCATE);
    strncat_s(why, sizeof(why), type, _TRUNCATE);
    strncat_s(why, sizeof(why), ")", _TRUNCATE);
    gta2dx9::crash::FatalException(why, nullptr);
}

void OnAbortSignal(int) {
    gta2dx9::crash::FatalException("abort() (SIGABRT)", nullptr);
}

LPTOP_LEVEL_EXCEPTION_FILTER g_previousFilter = nullptr;
LONG WINAPI OnUnhandledException(EXCEPTION_POINTERS* info) {
    gta2dx9::crash::FatalException("unhandled exception", info);
    return EXCEPTION_CONTINUE_SEARCH;   // not reached
}

#ifdef _MSC_VER
void __cdecl OnPureCall() {
    gta2dx9::crash::FatalException("pure virtual call", nullptr);
}
#endif

void InstallLastWords() {
    g_previousTerminate = std::set_terminate(OnTerminate);
    signal(SIGABRT, OnAbortSignal);
    g_previousFilter = SetUnhandledExceptionFilter(OnUnhandledException);
#ifdef _MSC_VER
    _set_purecall_handler(OnPureCall);
    // No "abort() has been called" box on the game thread: the FAULT line says it instead.
    _set_abort_behavior(0, _WRITE_ABORT_MSG);
#endif
}

// A C++ exception out of one of the game's calls into us: logged (the first 5, then every 100th)
// and the frame dropped, instead of std::terminate.
void NoteEntryException(const char* entry) {
    static LONG count = 0;
    const LONG n = InterlockedIncrement(&count);
    if (n > 5 && n % 100 != 0) return;
    char what[300];
    DescribeCurrentException(what, sizeof(what));
    char line[420];
    _snprintf_s(line, sizeof(line), _TRUNCATE, "C++ exception out of %s (%s), #%ld: frame dropped, game goes on", entry,
                what, static_cast<long>(n));
    LogProcessState(line);
}

// [devtools] simulate_focus_loss=N: what Windows does to the game window when another window takes the
// focus, sent N times from a thread of its own (Wine never minimises the window, so this is the only
// way to run the path here): WM_KILLFOCUS, WM_ACTIVATEAPP 0, WM_SIZE SIZE_MINIMIZED, then 3 s later
// WM_SIZE SIZE_RESTORED, WM_ACTIVATEAPP 1, WM_SETFOCUS; simulate_focus_loss_start_s (default 30)
// after the level is up, simulate_focus_loss_gap_s (default 8) between cycles.
struct FocusLossTest { int cycles, startS, gapS, restore, mode; };
DWORD WINAPI FocusLossTestThread(LPVOID param) {
    const FocusLossTest test = *static_cast<FocusLossTest*>(param);
    delete static_cast<FocusLossTest*>(param);
    gta2dx9::NameThisThread("focus-loss test");
    while (!g_shuttingDown && !g_world.WorldUploaded()) Sleep(250);
    Sleep(static_cast<DWORD>(test.startS) * 1000);
    const HWND game = g_world.GameHwnd();
    RECT client = {};
    GetClientRect(game, &client);
    auto send = [game](UINT message, WPARAM wparam, LPARAM lparam) {
        DWORD_PTR result = 0;
        const DWORD start = GetTickCount();
        const LRESULT ok = SendMessageTimeoutA(game, message, wparam, lparam, SMTO_NORMAL, 5000, &result);
        return ok ? static_cast<long>(GetTickCount() - start) : -1L;
    };
    // FIX-FOCUS-HANG: mode 1 = the 5090 repro (rc_fclick.ps1, a launcher): our present window is made the
    // foreground and the focus for real, so GTA2 gets a genuine WM_KILLFOCUS; mode 2 = WM_KILLFOCUS only,
    // sent with no real focus change and nothing restoring it (the lost WM_SETFOCUS of the 18.5 h hang).
    // Either way nothing in the test restores the game: the fix has to. Pass: the frames move again.
    if (test.mode == 1 || test.mode == 2 || test.mode == 3) {
        for (int k = 1; k <= test.cycles && !g_shuttingDown; ++k) {
            const int frame0 = g_world.FrameCount();
            const DWORD t0 = GetTickCount();
            if (test.mode == 1) {
                Log("devtools: simulate_focus_loss %d/%d (mode 1): the present window takes the focus (frame %d)", k,
                    test.cycles, frame0);
                gta2dx9::TestPresentTakesFocus();
            } else {
                Log("devtools: simulate_focus_loss %d/%d (mode %d): WM_KILLFOCUS only, never restored%s (frame %d)", k,
                    test.cycles, test.mode, test.mode == 3 ? ", WM_SETFOCUS dropped for 600 ms" : "", frame0);
                if (test.mode == 3) g_testDropSetFocusUntil = GetTickCount() + 600;
                InterlockedExchange(&g_simulatingFocusLoss, 1);
                const long a = send(WM_KILLFOCUS, 0, 0);
                InterlockedExchange(&g_simulatingFocusLoss, 0);
                Log("devtools: simulate_focus_loss %d/%d (mode %d): killfocus sent in %ld ms, gta2 paused flag %d", k,
                    test.cycles, test.mode, a, game::FocusPausedFlag());
            }
            // Watch for 6 s: when GTA2 paused (flag seen 1) and when frames moved again.
            int sawPaused = 0;
            long pausedAt = -1, resumedAt = -1;
            int framesAtPause = -1;
            for (int i = 0; i < 375 && !g_shuttingDown; ++i) {   // 6 s at 16 ms
                const int flag = game::FocusPausedFlag();
                const long t = static_cast<long>(GetTickCount() - t0);
                if (flag && !sawPaused) { sawPaused = 1; pausedAt = t; framesAtPause = g_world.FrameCount(); }
                if (sawPaused && !flag && resumedAt < 0) resumedAt = t;
                Sleep(16);
            }
            const int frame1 = g_world.FrameCount();
            Sleep(1000);
            const int frame2 = g_world.FrameCount();
            Log("devtools: simulate_focus_loss %d/%d (mode %d): GTA2 paused %s (at +%ld ms), resumed %s (at +%ld ms), "
                "frames %d -> %d (at pause %d) in 6 s, then %d in the next second; gta2 paused flag %d now: %s", k,
                test.cycles, test.mode, sawPaused ? "yes" : "no", pausedAt, resumedAt >= 0 ? "yes" : "no", resumedAt,
                frame0, frame1, framesAtPause, frame2 - frame1, game::FocusPausedFlag(),
                frame2 > frame1 && !game::FocusPausedFlag() ? "PASS (the game runs)" : "FAIL (the game is stuck)");
            Sleep(static_cast<DWORD>(test.gapS) * 1000);
        }
        Log("devtools: simulate_focus_loss done, %d cycle(s) (mode %d)", test.cycles, test.mode);
        return 0;
    }
    for (int k = 1; k <= test.cycles && !g_shuttingDown; ++k) {
        InterlockedExchange(&g_simulatingFocusLoss, 1);
        Log("devtools: simulate_focus_loss %d/%d: focus lost, window minimised (frame %d)", k, test.cycles,
            g_world.FrameCount());
        const long a = send(WM_KILLFOCUS, 0, 0);
        const long b = send(WM_ACTIVATEAPP, FALSE, 0);
        const long c = send(WM_SIZE, SIZE_MINIMIZED, 0);
        Log("devtools: simulate_focus_loss %d/%d: sent (ms, -1 = timed out) killfocus %ld activateapp %ld size %ld",
            k, test.cycles, a, b, c);
        // FIX-STABILITY-2: GTA2's own WM_KILLFOCUS handler minimises the window (ShowWindow 7, Wine does
        // it too); how long the window stays iconic and GTA2's minimised flag stays 2, and whether its
        // frames go on (the frame counter moves only while WinMain's loop is out of its paused pump).
        {
            const int frame0 = g_world.FrameCount();
            const DWORD t0 = GetTickCount();
            long iconicUntil = -1, flagUntil = -1;
            int sawIconic = 0, sawFlag = 0;
            for (int i = 0; i < 125; ++i) {   // 2 s at 16 ms
                const bool iconic = IsIconic(game) != 0;
                const bool flag = GameMinimisedFlag() == 2;
                sawIconic |= iconic;
                sawFlag |= flag;
                if (!iconic && iconicUntil < 0) iconicUntil = static_cast<long>(GetTickCount() - t0);
                if (!flag && flagUntil < 0) flagUntil = static_cast<long>(GetTickCount() - t0);
                if (iconicUntil >= 0 && flagUntil >= 0 && i >= 31) break;
                Sleep(16);
            }
            Log("devtools: simulate_focus_loss %d/%d: game window iconic=%d (seen %d, not iconic from +%ld ms), gta2 "
                "minimised flag %d (seen 2: %d, not 2 from +%ld ms), frames %d -> %d in %lu ms", k, test.cycles,
                IsIconic(game) ? 1 : 0, sawIconic, iconicUntil, GameMinimisedFlag(), sawFlag, flagUntil, frame0,
                g_world.FrameCount(), static_cast<unsigned long>(GetTickCount() - t0));
        }
        if (!test.restore) {
            // Nobody restores the window: the owner box under own_window=2.
            InterlockedExchange(&g_simulatingFocusLoss, 0);
            const int frame0 = g_world.FrameCount();
            Sleep(static_cast<DWORD>(test.gapS) * 1000);
            Log("devtools: simulate_focus_loss %d/%d: no restore sent (simulate_focus_loss_restore=0): frames %d -> %d "
                "in %d s, game window iconic=%d, gta2 minimised flag %d", k, test.cycles, frame0, g_world.FrameCount(),
                test.gapS, IsIconic(game) ? 1 : 0, GameMinimisedFlag());
            continue;
        }
        Sleep(1000);
        const long d = send(WM_SIZE, SIZE_RESTORED, MAKELPARAM(client.right, client.bottom));
        const long e = send(WM_ACTIVATEAPP, TRUE, 0);
        const long f = send(WM_SETFOCUS, 0, 0);
        InterlockedExchange(&g_simulatingFocusLoss, 0);
        Log("devtools: simulate_focus_loss %d/%d: restored, focus back (ms) size %ld activateapp %ld setfocus %ld "
            "(frame %d)", k, test.cycles, d, e, f, g_world.FrameCount());
        Sleep(static_cast<DWORD>(test.gapS) * 1000);
    }
    Log("devtools: simulate_focus_loss done, %d cycle(s)", test.cycles);
    return 0;
}

void LogMinimiseRefused(const char* what) {
    static int logged = 0;
    if (logged++ < 200) Log("focus: %s (own_window=2: the game window stays up, GTA2 never pauses in its pump)", what);
}

LRESULT CALLBACK ClosingWndProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_MOUSEWHEEL) gta2dx9::CityMapNoteWheel(GET_WHEEL_DELTA_WPARAM(wparam));   // CITYMAP-1: the map's zoom
    if (message == WM_LBUTTONDOWN || message == WM_LBUTTONUP || message == WM_RBUTTONDOWN)   // CITYMAP-1: the map's clicks
        gta2dx9::CityMapNoteButton(message == WM_RBUTTONDOWN ? 1 : 0, message != WM_LBUTTONUP);
    if (message == WM_SETFOCUS && g_testDropSetFocusUntil &&
        static_cast<LONG>(g_testDropSetFocusUntil - GetTickCount()) > 0) {
        Log("devtools: WM_SETFOCUS to the game window dropped (simulate_focus_loss_mode=3: Windows sends none here)");
        return 0;
    }
    // FIX-STABILITY-1: what the minimise path needs, before anything else.
    if (message == WM_SIZE || message == WM_SETFOCUS || message == WM_KILLFOCUS || message == WM_ACTIVATEAPP ||
        message == WM_ACTIVATE || message == WM_CLOSE || message == WM_DESTROY) {
        g_lastMessage = static_cast<LONG>(message);
        g_lastWparam = static_cast<LONG>(wparam);
        g_lastMessageTick = GetTickCount();
        const bool simulated = g_simulatingFocusLoss != 0;
        if (message == WM_SIZE && wparam == SIZE_MINIMIZED) {
            g_world.SetGameParked(true, "WM_SIZE SIZE_MINIMIZED", simulated);
            // FIX-STABILITY-2: under own_window=2 the game never sees the minimise (so its flag at 0x673F50
            // never turns 2 and WinMain never enters its paused pump), and the window is restored at once
            // (not activated): the restore's own WM_SIZE SIZE_RESTORED unparks our presenter.
            if (KeepGameWindowRestored()) {
                LogMinimiseRefused("WM_SIZE SIZE_MINIMIZED withheld from GTA2");
                UnminimiseGameWindow(window, "WM_SIZE SIZE_MINIMIZED");
                // Keep rendering: not iconic any more (a simulated minimise never was) means not parked.
                if (!IsIconic(window)) g_world.SetGameParked(false, "game window un-minimised");
                return 0;
            }
        } else if (message == WM_SIZE && (wparam == SIZE_RESTORED || wparam == SIZE_MAXIMIZED)) {
            g_world.SetGameParked(false, "WM_SIZE restored");
        } else if (message == WM_KILLFOCUS) {
            g_world.SetGameActive(false, "WM_KILLFOCUS");
        } else if (message == WM_ACTIVATEAPP) {
            g_world.SetGameActive(wparam != 0, wparam ? "WM_ACTIVATEAPP 1" : "WM_ACTIVATEAPP 0");
        } else if (message == WM_SETFOCUS) {
            if (!IsIconic(window) || simulated) g_world.SetGameParked(false, "WM_SETFOCUS");
            g_world.SetGameActive(true, "WM_SETFOCUS");
        }
    }
    // FIX-STABILITY-2: a minimise asked for by the system menu, the taskbar or Win+D's SC_MINIMIZE is
    // refused outright under own_window=2 (the user never sees this window; ours is the picture).
    // WM_ACTIVATEAPP 0 is not a reason to stop: GTA2's procedure ignores it (DefWindowProc), and our
    // presenter only leaves the topmost band on it (SetGameActive), it keeps rendering. What does stop the
    // game is GTA2's own WM_KILLFOCUS pause (FIX-FOCUS-HANG, WatchGameFocusPause).
    if (message == WM_SYSCOMMAND && (wparam & 0xFFF0) == SC_MINIMIZE && KeepGameWindowRestored()) {
        LogMinimiseRefused("WM_SYSCOMMAND SC_MINIMIZE refused");
        return 0;
    }
    // The messages that would say the game is changing its display mode or window: logged with
    // the code that sent them, the first few times each (focus and size: the first 200, so the
    // tenth alt-tab of a session is still in the log).
    {
        static int seen[512] = {};
        const bool interesting =
            message == WM_CLOSE || message == WM_DESTROY || message == WM_QUIT ||
            message == WM_DISPLAYCHANGE || message == WM_ACTIVATEAPP || message == WM_SIZE ||
            message == WM_SYSCOMMAND || message == WM_STYLECHANGED || message == WM_SHOWWINDOW ||
            message == WM_SETFOCUS || message == WM_KILLFOCUS || message == WM_ACTIVATE;
        const int cap = (message == WM_SIZE || message == WM_SETFOCUS || message == WM_KILLFOCUS ||
                         message == WM_ACTIVATEAPP || message == WM_ACTIVATE) ? 200 : 12;
        if (interesting && message < 512 && seen[message]++ < cap) {
            Log("window message %u (wparam %llx lparam %llx)", message,
                static_cast<unsigned long long>(wparam), static_cast<unsigned long long>(lparam));
            if (message == WM_CLOSE || message == WM_DESTROY || message == WM_DISPLAYCHANGE ||
                message == WM_SYSCOMMAND) {
                LogBacktrace("window message");
            }
        }
    }
    if (message == WM_CLOSE || message == WM_DESTROY) {
        Log("window closing (msg %u): releasing renderer", message);
        InterlockedExchange(&g_shuttingDown, 1);
        g_world.Shutdown();
    }
    if (message == WM_DESTROY) {
        static bool armed = false;
        if (!armed) {
            armed = true;
            SpawnQuitKiller();
            if (HANDLE thread = CreateThread(nullptr, 0, QuitWatchdog, nullptr, 0, nullptr))
                CloseHandle(thread);
        }
    }
    // FIX-FOCUS-HANG: what GTA2's own handler made of an activation change, in one line each: whether it paused
    // (WM_KILLFOCUS sets 0x6735A5 unless its video device says otherwise) or resumed (WM_SETFOCUS clears it).
    if (message == WM_KILLFOCUS || message == WM_SETFOCUS || message == WM_ACTIVATE || message == WM_ACTIVATEAPP) {
        const int before = game::FocusPausedFlag();
        const LRESULT result = CallWindowProc(g_originalWndProc, window, message, wparam, lparam);
        static int logged = 0;
        if (logged++ < 400) {
            const HWND foreground = GetForegroundWindow();
            DWORD foregroundPid = 0;
            if (foreground) GetWindowThreadProcessId(foreground, &foregroundPid);
            const char* name = message == WM_KILLFOCUS ? "WM_KILLFOCUS" : message == WM_SETFOCUS ? "WM_SETFOCUS"
                               : message == WM_ACTIVATE ? "WM_ACTIVATE" : "WM_ACTIVATEAPP";
            Log("focus: %s %llx%s to GTA2: its paused flag %d -> %d%s; foreground %p (%s), focus %p, present window %p",
                name, static_cast<unsigned long long>(wparam), g_simulatingFocusLoss ? " (simulated)" : "", before,
                game::FocusPausedFlag(),
                before == game::FocusPausedFlag() ? "" : (game::FocusPausedFlag() ? " (GTA2 paused itself)" : " (GTA2 resumed)"),
                static_cast<void*>(foreground), !foreground ? "none" : foreground == window ? "game window"
                : foreground == g_world.PresentHwnd() ? "present window"
                : foregroundPid == GetCurrentProcessId() ? "ours" : "another process",
                static_cast<void*>(GetFocus()), static_cast<void*>(g_world.PresentHwnd()));
        }
        return result;
    }
    return CallWindowProc(g_originalWndProc, window, message, wparam, lparam);
}

void HookWindowClose(HWND window) {
    if (g_originalWndProc || !window) return;
    // Pinned first: once a window procedure of ours is installed, this DLL must
    // outlive the window. GTA2 quits from inside the close message - WM_CLOSE
    // reaches ClosingWndProc, CallWindowProc runs the game's own handler, and
    // that tears the game down and FreeLibrary's the renderer while
    // ClosingWndProc is still on the stack waiting for it to return. Unloaded,
    // the return lands in freed memory: the access violation at d3ddll.dll+0x20C0
    // on every quit. Unhooking cannot help with a frame already on the stack;
    // keeping the code mapped until the process ends does.
    HMODULE pinned = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                            reinterpret_cast<LPCSTR>(&ClosingWndProc), &pinned)) {
        Log("could not pin the renderer (error %lu); not hooking the window close",
            GetLastError());
        return;
    }
    g_originalWndProc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrA(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(ClosingWndProc)));
}

}  // namespace

extern "C" {

// What is already in the process by the time the game reaches its renderer.
// Under RTX Remix this is how you tell whether something else has already
// dragged Direct3D 9 in and taken the window: whatever did so owns the display
// before we exist, and our own device then loses the argument.
void LogGraphicsModules() {
    HMODULE modules[512];
    DWORD needed = 0;
    if (!EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &needed)) return;
    const size_t count = needed / sizeof(HMODULE);
    for (size_t i = 0; i < count; ++i) {
        char path[MAX_PATH];
        if (!GetModuleFileNameA(modules[i], path, MAX_PATH)) continue;
        const char* leaf = strrchr(path, '\\');
        leaf = leaf ? leaf + 1 : path;
        // The video device too, and anything that could stand in for one: on a
        // machine where the game's own DirectDraw device was loaded instead of
        // ours, this is the line that says which file it was.
        char lower[MAX_PATH];
        strncpy(lower, leaf, sizeof(lower) - 1);
        lower[sizeof(lower) - 1] = '\0';
        _strlwr(lower);
        if (_stricmp(leaf, "d3d9.dll") == 0 || _stricmp(leaf, "ddraw.dll") == 0 ||
            _stricmp(leaf, "dxgi.dll") == 0 || _stricmp(leaf, "d3d9_remix.dll") == 0 ||
            _stricmp(leaf, "dciman32.dll") == 0 || strstr(lower, "video") ||
            strstr(lower, "dma") || strstr(lower, "glide") || strstr(lower, "gta2dx9")) {
            Log("already loaded: %s", path);
        }
    }
    // Which file the game is actually calling for its video device: the module
    // that holds the Vid_Init_SYS it resolved (gta2.exe's table at 0x00595020).
    const void* vidInit = *reinterpret_cast<void* const*>(0x00595020);
    HMODULE owner = nullptr;
    char ownerPath[MAX_PATH] = "(none)";
    if (vidInit &&
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCSTR>(vidInit), &owner)) {
        GetModuleFileNameA(owner, ownerPath, MAX_PATH);
    }
    Log("video device in use: %s (Vid_Init_SYS at %p)", ownerPath, vidInit);
}

// Make the process DPI-aware, before our present window exists.
//
// A DPI-unaware process on a scaled desktop has its windows scaled by the window
// manager on the way out. For the present window that means the swap chain is
// composited rather than flipped straight to the screen, which is what frame
// generation wants; it came and went with whatever else happened to make the
// process aware first. dxwrapper's ddraw.dll did ("Disabling High DPI Scaling"),
// and the RTX Remix bridge does, but only once it loads - after the window.
// Neither is something to rely on: the release ships no dxwrapper.
//
// The same three calls dxwrapper makes, newest first. Each fails harmlessly if
// the process already has an awareness, and the window gets one of its own in
// CreatePresentWindow either way.
void MakeProcessDpiAware() {
    HMODULE user32 = GetModuleHandleA("user32.dll");
    typedef BOOL(WINAPI * SetContextFn)(HANDLE);
    const SetContextFn setContext = user32 ? reinterpret_cast<SetContextFn>(
        GetProcAddress(user32, "SetProcessDpiAwarenessContext")) : nullptr;
    // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2, spelled out so this builds
    // against any SDK.
    if (setContext && setContext(reinterpret_cast<HANDLE>(static_cast<intptr_t>(-4)))) {
        Log("dpi: process made per-monitor aware (v2)");
        return;
    }
    if (HMODULE shcore = LoadLibraryA("shcore.dll")) {
        typedef HRESULT(WINAPI * SetAwarenessFn)(int);
        const SetAwarenessFn setAwareness =
            reinterpret_cast<SetAwarenessFn>(GetProcAddress(shcore, "SetProcessDpiAwareness"));
        if (setAwareness && SUCCEEDED(setAwareness(2))) {  // PROCESS_PER_MONITOR_DPI_AWARE
            Log("dpi: process made per-monitor aware");
            return;
        }
    }
    typedef BOOL(WINAPI * SetAwareFn)();
    const SetAwareFn setAware =
        user32 ? reinterpret_cast<SetAwareFn>(GetProcAddress(user32, "SetProcessDPIAware"))
               : nullptr;
    if (setAware && setAware()) {
        Log("dpi: process made system aware");
        return;
    }
    Log("dpi: process awareness left as it was (already set, or not available)");
}

__declspec(dllexport) void __stdcall gbh_InitDLL(void* system) {
    g_system = system;
    Log("gbh_InitDLL(system=%p)", system);
    LogGraphicsModules();
    LoadConfig();
    // gta2.exe's own null-pointer crashes, guarded in every mode (FIX-CRASH-2, exe_guards.cpp).
    gta2dx9::ExeGuardsInstall();
    if (Proxying()) {
        if (BindBackend() && g_p_gbh_InitDLL) {
            Backend<void(__stdcall*)(void*)>(g_p_gbh_InitDLL)(system);
        }
        Log("proxy live");
    } else {
        Log("takeover mode: the original renderer is not loaded");
        MakeProcessDpiAware();
        // Before anything else the game does: its startup decides whether to play
        // the intro straight after loading us.
        gta2dx9::IntroInstall(g_intro, &PresentMovieFrame);
        // So the overlay can tell the HUD from screen-space draws tied to the
        // world, and move only the HUD out to the edges of a wide display.
        gta2dx9::HudPassInstall();
        // Every death passes through us so gibs can be switched on from the menu.
        gta2dx9::GibsInstall();
        // Recorded voice-overs for the game's text messages, from gta2dx9_voice\.
        gta2dx9::VoiceInstall();
        // The car engines' volume goes through us too, so the menu can turn them down.
        gta2dx9::EngineSoundInstall();
        // Radio stations stay in stereo at any distance, unless the menu switches the effect on.
        gta2dx9::RadioInstall();
        // In the street views every sound is placed relative to our camera, not the game's top-down one.
        {
            char audioIni[MAX_PATH];
            PathBesideGame("gta2dx9.ini", audioIni, sizeof(audioIni));
            gta2dx9::Audio3DInstall(audioIni);
            // Pedestrians react to gunfire, cars and fires at street-view distances.
            gta2dx9::CityAiInstall(audioIni);
        }
        // The game's Options button opens our panel; GTA2 Manager.exe does nothing here.
        gta2dx9::OptionsButtonInstall();
        // Reads last session's files into memory in the background, so cars do not stall on a cold disk.
        gta2dx9::CacheWarmupStart();
        char path[MAX_PATH];
        PathBesideGame("gta2dx9_lights.ini", path, sizeof(path));
        gta2dx9::LightsInit(path);
        PathBesideGame("gta2dx9_effects.ini", path, sizeof(path));
        gta2dx9::SyntheticLightsLoad(path);
        // Last, so it can override anything gta2dx9.ini set: deploy rewrites that
        // file on every build, this one is the user's own tuning.
        PathBesideGame("gta2dx9_settings.ini", path, sizeof(path));
        gta2dx9::SettingsInit(path);
        // FIX-STABILITY-2: [renderer] ignore_saved_settings=1 makes gta2dx9.ini the whole truth for a
        // run (a test that sets a key there tests that value); the menu's Save still writes the file.
        char iniPath[MAX_PATH];
        PathBesideGame("gta2dx9.ini", iniPath, sizeof(iniPath));
        if (GetPrivateProfileIntA("renderer", "ignore_saved_settings", 0, iniPath) != 0) {
            Log("settings: %s not read ([renderer] ignore_saved_settings=1): gta2dx9.ini wins everywhere", path);
        } else {
            gta2dx9::SettingsLoadAll();
        }
        // The imported 3D models for the ground views. See model_store.h.
        PathBesideGame("gta2dx9_models", path, sizeof(path));
        gta2dx9::MemStatsLog("startup: before the models", 1);   // FIX-PERF-4
        gta2dx9::ModelsLoad(path);
        gta2dx9::MemStatsLog("startup: models read", 1);
    }
}

// Both teardown paths release the device. The game closes the screen before it
// destroys its window, and leaving a live D3D9 device attached to a window that
// is going away keeps the process alive after Alt+F4 with the display left in a
// half-torn-down state.
__declspec(dllexport) void __stdcall gbh_CloseScreen(void* param) {
    g_world.Shutdown();
    if (Proxying() && g_p_gbh_CloseScreen) {
        Backend<void(__stdcall*)(void*)>(g_p_gbh_CloseScreen)(param);
    }
}

__declspec(dllexport) void __stdcall gbh_CloseDLL() {
    g_world.Shutdown();
    gta2dx9::FrameLimitShutdown();
    if (Proxying() && g_p_gbh_CloseDLL) Backend<void(__stdcall*)()>(g_p_gbh_CloseDLL)();
}

__declspec(dllexport) int __stdcall gbh_Init(int param) {
    if (Proxying() && g_p_gbh_Init) return Backend<int(__stdcall*)(int)>(g_p_gbh_Init)(param);

    HWND window = game::MainWindow();
    RECT client = {};
    GetClientRect(window, &client);
    const int width = client.right > 0 ? client.right : 640;
    const int height = client.bottom > 0 ? client.bottom : 480;

    // Remix drives its runtime through window messages sent to the thread that
    // owns the game window, so which thread that is matters.
    const DWORD windowThread = GetWindowThreadProcessId(window, nullptr);
    Log("gbh_Init: hwnd=%p client=%dx%d owner thread=%lu, we are thread=%lu", window, width, height,
        windowThread, GetCurrentThreadId());

    // Not fatal if the device is not up yet: RTX Remix needs the game's message
    // loop to have run before it can hand one over, which has not happened at
    // this point in startup. The frame loop keeps asking.
    std::string error;
    if (!g_world.Initialize(window, width, height, &error)) {
        Log("world view init deferred: %s", error.c_str());
    }
    HookWindowClose(window);
    StartStallSampler(windowThread ? windowThread : GetCurrentThreadId());
    gta2dx9::StartHeapCheck();   // FIX-HANG-1: [devtools] heap_check_ms
    {
        // FIX-STABILITY-1: [devtools] simulate_focus_loss (see FocusLossTestThread).
        static bool started = false;
        char iniPath[MAX_PATH];
        PathBesideGame("gta2dx9.ini", iniPath, sizeof(iniPath));
        const int cycles = GetPrivateProfileIntA("devtools", "simulate_focus_loss", 0, iniPath);
        if (!started && cycles > 0) {
            started = true;
            FocusLossTest* test = new FocusLossTest{
                cycles, GetPrivateProfileIntA("devtools", "simulate_focus_loss_start_s", 30, iniPath),
                GetPrivateProfileIntA("devtools", "simulate_focus_loss_gap_s", 8, iniPath),
                GetPrivateProfileIntA("devtools", "simulate_focus_loss_restore", 1, iniPath),
                GetPrivateProfileIntA("devtools", "simulate_focus_loss_mode", 0, iniPath)};
            Log("devtools: simulate_focus_loss %d cycle(s), %d s after the level is up, %d s apart, restore %d, mode %d, "
                "keep_game_window_restored %d, focus_watchdog %d", test->cycles, test->startS, test->gapS, test->restore,
                test->mode, KeepGameWindowRestored() ? 1 : 0, g_focusWatchdog ? 1 : 0);
            if (HANDLE thread = CreateThread(nullptr, 0, FocusLossTestThread, test, 0, nullptr)) CloseHandle(thread);
        }
    }
    // Plugins drawing through the original renderer's device - see
    // plugin_d3d6.cpp. Here because by now every plugin the game loads is in.
    gta2dx9::PluginD3D6Install();
    return 0;
}

// Intercepted rather than ignored: the texture the game passes identifies the
// tile it believes belongs at the cell it is drawing, which is the ground truth
// our own map walk is checked against.
__declspec(dllexport) void __stdcall gbh_DrawTile(unsigned flags, void* texture, float* vertices,
                                                  unsigned char shade) {
    gta2dx9::FrameLogHookScope frameLogScope;
    if (Proxying() && g_p_gbh_DrawTile) {
        Backend<void(__stdcall*)(unsigned, void*, float*, unsigned char)>(g_p_gbh_DrawTile)(
            flags, texture, vertices, shade);
        return;
    }
    g_world.CheckDrawnShape(4);
    g_world.CheckDrawnTile(texture);
}

__declspec(dllexport) void __stdcall gbh_BeginScene() {
    g_beat = GetTickCount();
    InterlockedIncrement(&g_frameCount);
    gta2dx9::StallDumpTestFrame();   // [devtools] stall_dump_test (thread_watch.cpp), off by default
    gta2dx9::FrameLogMarkBeginScene();
    if (Proxying() && g_p_gbh_BeginScene) { Backend<void(__stdcall*)()>(g_p_gbh_BeginScene)(); return; }
    try {
        gta2dx9::ExplosionFxGameTick();   // FIX-FX-4: [devtools] force_blast / force_burn, outside the draw
        g_world.BeginFrame();
    } catch (...) {
        NoteEntryException("gbh_BeginScene");   // FIX-STABILITY-1
    }
}

// FIX-CLASSIC-WATER-1: GTA2DX9_PROXY_STATE=1 (off by default) logs the player's position and
// facing every third frame in proxy mode, in the takeover log's 'view: player' form, so a
// scripted walker (gamerun/drive_lib.py) can steer the game's ORIGINAL renderer to a spot
// for a classic ground-truth frame. Reads only; draws nothing.
static void ProxyStateProbe() {
    static int on = -1;
    static unsigned frame = 0;
    if (on < 0) { char b[8] = {}; on = GetEnvironmentVariableA("GTA2DX9_PROXY_STATE", b, sizeof b) && b[0] == '1' ? 1 : 0; }
    if (!on || (++frame % 3u) != 0) return;
    try {
        gta2dx9::PlayerState s;
        if (!gta2dx9::LocatePlayer(&s) || !s.valid) return;
        Log("view: player x=%.2f y=%.2f z=%.2f face=%.3f,%.3f %s | car none x=0.00 y=0.00 d=0.00 | parked none x=0.00 y=0.00 d=0.00 (proxy probe)",
            s.x, s.y, s.z, s.dirX, s.dirY, s.inVehicle ? "driving" : "on foot");
    } catch (...) {}
}

__declspec(dllexport) void __stdcall gbh_EndScene() {
    gta2dx9::ExeGuardsUpdate();
    if (Proxying() && g_p_gbh_EndScene) { ProxyStateProbe(); Backend<void(__stdcall*)()>(g_p_gbh_EndScene)(); return; }
    // Between this frame's particle update and the next, which is when a limb
    // about to land has to be caught.
    try {
        gta2dx9::GibsUpdate();
        g_world.RenderFrame();
    } catch (...) {
        NoteEntryException("gbh_EndScene");   // FIX-STABILITY-1
        g_world.AbortFrame();
    }
}

__declspec(dllexport) void __stdcall gbh_BeginLevel() {
    if (Proxying() && g_p_gbh_BeginLevel) { Backend<void(__stdcall*)()>(g_p_gbh_BeginLevel)(); return; }
    g_world.InvalidateWorld();
    gta2dx9::GibsReset();
    // Every run starts at the same time of day, which is the point of a start
    // hour: 2 am, and dark.
    gta2dx9::TimeOfDayReset();
}

__declspec(dllexport) void __stdcall gbh_EndLevel() {
    if (Proxying() && g_p_gbh_EndLevel) { Backend<void(__stdcall*)()>(g_p_gbh_EndLevel)(); return; }
    g_world.InvalidateWorld();
    gta2dx9::GibsReset();
}

__declspec(dllexport) void __stdcall gbh_SetCamera(float minX, float minY, float maxX, float maxY) {
    gta2dx9::FrameLogHookScope frameLogScope;
    if (Proxying() && g_p_gbh_SetCamera) {
        Backend<void(__stdcall*)(float, float, float, float)>(g_p_gbh_SetCamera)(minX, minY, maxX, maxY);
        return;
    }
    g_world.SetVisibleTileBounds(minX, minY, maxX, maxY);
}

__declspec(dllexport) void* __stdcall gbh_RegisterTexture(unsigned short width, unsigned short height,
                                                          void* pixels, int palette, char flag) {
    gta2dx9::FrameLogHookScope frameLogScope;
    if (Proxying() && g_p_gbh_RegisterTexture) {
        return Backend<void*(__stdcall*)(unsigned short, unsigned short, void*, int, char)>(
            g_p_gbh_RegisterTexture)(width, height, pixels, palette, flag);
    }
    TextureRecord* record = static_cast<TextureRecord*>(calloc(1, sizeof(TextureRecord)));
    if (record) {
        record->width = width;
        record->height = height;
        record->palette = static_cast<uint16_t>(palette);
        record->paletteLow = static_cast<uint8_t>(palette);
        record->pixels = pixels;
    }
    return record;
}

__declspec(dllexport) void __stdcall gbh_FreeTexture(void* texture) {
    gta2dx9::FrameLogHookScope frameLogScope;
    if (Proxying() && g_p_gbh_FreeTexture) { Backend<void(__stdcall*)(void*)>(g_p_gbh_FreeTexture)(texture); return; }
    gta2dx9::ForgetDeviceTexture(texture);
    free(texture);
}

__declspec(dllexport) void __stdcall gbh_LockTexture(void* texture) {
    gta2dx9::FrameLogHookScope frameLogScope;
    if (Proxying() && g_p_gbh_LockTexture) { Backend<void(__stdcall*)(void*)>(g_p_gbh_LockTexture)(texture); return; }
    if (texture) static_cast<TextureRecord*>(texture)->flags |= 1;
}

// The game edits a texture's pixels between lock and unlock, so an unlock is
// the signal that any cached copy of it is stale.
__declspec(dllexport) void __stdcall gbh_UnlockTexture(void* texture) {
    gta2dx9::FrameLogHookScope frameLogScope;
    if (Proxying() && g_p_gbh_UnlockTexture) { Backend<void(__stdcall*)(void*)>(g_p_gbh_UnlockTexture)(texture); return; }
    if (!texture) return;
    TextureRecord* record = static_cast<TextureRecord*>(texture);
    record->flags &= ~1;
    ++record->revision;  // invalidates any cached copy of its pixels
}

__declspec(dllexport) void __stdcall gbh_AssignPalette(void* texture, int palette) {
    gta2dx9::FrameLogHookScope frameLogScope;
    if (Proxying() && g_p_gbh_AssignPalette) {
        Backend<void(__stdcall*)(void*, int)>(g_p_gbh_AssignPalette)(texture, palette);
        return;
    }
    if (!texture) return;
    TextureRecord* record = static_cast<TextureRecord*>(texture);
    record->palette = static_cast<uint16_t>(palette);
    record->paletteLow = static_cast<uint8_t>(palette);
}

__declspec(dllexport) void __stdcall gbh_RegisterPalette(int index, unsigned* palette) {
    gta2dx9::StorePalette(index, palette);
    if (Proxying() && g_p_gbh_RegisterPalette) {
        Backend<void(__stdcall*)(int, unsigned*)>(g_p_gbh_RegisterPalette)(index, palette);
    }
}

__declspec(dllexport) void __stdcall gbh_FreePalette(int index) {
    // We hold a pointer into the game's palette page rather than a copy, so this
    // is where it stops being safe to read.
    gta2dx9::ForgetPalette(index);
    if (Proxying() && g_p_gbh_FreePalette) Backend<void(__stdcall*)(int)>(g_p_gbh_FreePalette)(index);
}

__declspec(dllexport) unsigned __stdcall gbh_ConvertColour(unsigned r, unsigned g, unsigned b) {
    if (Proxying() && g_p_gbh_ConvertColour) {
        return Backend<unsigned(__stdcall*)(unsigned, unsigned, unsigned)>(g_p_gbh_ConvertColour)(r, g, b);
    }
    return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | ((b & 0xF8) >> 3);  // 5:6:5
}

__declspec(dllexport) void* __stdcall gbh_GetGlobals() {
    if (Proxying() && g_p_gbh_GetGlobals) return Backend<void*(__stdcall*)()>(g_p_gbh_GetGlobals)();
    return &g_globals;
}

__declspec(dllexport) int __stdcall gbh_GetUsedCache(int bank) {
    if (Proxying() && g_p_gbh_GetUsedCache) return Backend<int(__stdcall*)(int)>(g_p_gbh_GetUsedCache)(bank);
    return 0;
}

// Not an opaque handle: the game passes the return value straight back to
// gbh_BlitImage as an index into the image table (gta2.exe!FUN_00453020), and
// the original returns -1 on failure.
__declspec(dllexport) void* __stdcall gbh_LoadImage(void* spec) {
    if (Proxying() && g_p_gbh_LoadImage) return Backend<void*(__stdcall*)(void*)>(g_p_gbh_LoadImage)(spec);
    const int index = g_world.GetOverlay().LoadImage(spec);
    return reinterpret_cast<void*>(static_cast<intptr_t>(index));
}

// ---------------------------------------------------------------------------
// The screen-space stream: HUD, menus and sprites.
//
// GTA2 transforms these itself and hands over D3DFVF_XYZRHW-style vertices, so
// they cannot join the world mesh. Ignoring them - which is what this DLL used
// to do - is why the menus, the HUD and every car and pedestrian were missing.
// They are replayed as a 2D pass over the world instead.
// ---------------------------------------------------------------------------

// Sprites - cars, pedestrians, powerups - and the 2D UI share this entry point,
// so they are told apart by which call site reached it: the object draw
// (FUN_004be060) is the only producer of world sprites. Those are placed as real
// 3D geometry from the world coordinates the game itself computed; the rest is
// genuine 2D and goes to the screen-space pass.
namespace {
// GTA2DX9_LOG_SCREEN_QUADS=1: each call site of the 2D stream outside the HUD pass and the object
// draw (return address, flags, the quad's box, its texture's size), once per site. A probe.
void ProbeScreenQuad(const void* ret, unsigned flags, const void* texture, const float* v) {
    static int on = -1;
    if (on < 0) { char buf[8] = {}; on = GetEnvironmentVariableA("GTA2DX9_LOG_SCREEN_QUADS", buf, sizeof buf) && buf[0] == '1'; }
    if (!on || !v || gta2dx9::HudPassActive()) return;
    const TextureRecord* record = static_cast<const TextureRecord*>(texture);
    float x0 = v[0], x1 = v[0], y0 = v[1], y1 = v[1];
    if (!(flags & gta2dx9::quad_flags::kExpandFromTexture)) {
        for (int i = 1; i < 4; ++i) {
            const float* c = v + i * 8;
            x0 = (std::min)(x0, c[0]); x1 = (std::max)(x1, c[0]); y0 = (std::min)(y0, c[1]); y1 = (std::max)(y1, c[1]);
        }
    }
    static uint64_t seen[128];
    static int count = 0, big = 0;
    const uint64_t key = (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ret)) << 32) | (flags & 0xFFFFFF);
    bool known = false;
    for (int i = 0; i < count; ++i) known = known || seen[i] == key;
    const bool tall = y1 - y0 > 40.0f && big < 60;
    if (known && !tall) return;
    if (!known && count < 128) seen[count++] = key;
    if (tall) ++big;
    gta2dx9::Log("screen quad: site %p flags %06X box %.0f-%.0f x %.0f-%.0f texture %dx%d z %.3f%s", ret, flags & 0xFFFFFF, x0, x1, y0, y1,
                 record ? record->width : -1, record ? record->height : -1, v[2], tall ? " (tall)" : "");
}
}  // namespace

__declspec(dllexport) void __stdcall gbh_DrawQuad(unsigned flags, void* texture, float* vertices,
                                                  unsigned char shade) {
    gta2dx9::FrameLogHookScope frameLogScope;
    if (Proxying() && g_p_gbh_DrawQuad) {
        Backend<void(__stdcall*)(unsigned, void*, float*, unsigned char)>(g_p_gbh_DrawQuad)(
            flags, texture, vertices, shade);
        return;
    }
    if (game::IsObjectDraw(_ReturnAddress())) {
        // A car's lamps, drawn apart from its body. Lights take their place when
        // the car lamp category is on; otherwise the quad is laid on the body.
        // See kSynthCarLamp and LiveGeometry::AddSprite.
        const bool lamps =
            reinterpret_cast<uintptr_t>(_ReturnAddress()) == game::kObjectDrawLampsReturn;
        if (lamps && gta2dx9::SyntheticCarLampsReplaceQuads()) return;
        gta2dx9::SpriteDrawSite(_ReturnAddress());
        g_world.Live().AddSprite(flags, texture, vertices, 4, lamps);
        return;
    }
    ProbeScreenQuad(_ReturnAddress(), flags, texture, vertices);
    if (reinterpret_cast<uintptr_t>(_ReturnAddress()) == gta2dx9::kScreenSpriteReturn) {
        const bool pop = gta2dx9::HudPassTakeScorePop();
        g_world.GetOverlay().MarkScorePop(pop && !gta2dx9::HudPassActive());
    }
    g_world.GetOverlay().Quad(flags, texture, vertices, shade);
}

// The original ignores the extra argument and shares gbh_DrawQuad's body.
__declspec(dllexport) void __stdcall gbh_DrawQuadClipped(unsigned flags, void* texture,
                                                         float* vertices, unsigned char shade,
                                                         int clip) {
    gta2dx9::FrameLogHookScope frameLogScope;
    if (Proxying() && g_p_gbh_DrawQuadClipped) {
        Backend<void(__stdcall*)(unsigned, void*, float*, unsigned char, int)>(
            g_p_gbh_DrawQuadClipped)(flags, texture, vertices, shade, clip);
        return;
    }
    if (game::IsObjectDraw(_ReturnAddress())) {
        // A car's lamps, drawn apart from its body. Lights take their place when
        // the car lamp category is on; otherwise the quad is laid on the body.
        // See kSynthCarLamp and LiveGeometry::AddSprite.
        const bool lamps =
            reinterpret_cast<uintptr_t>(_ReturnAddress()) == game::kObjectDrawLampsReturn;
        if (lamps && gta2dx9::SyntheticCarLampsReplaceQuads()) return;
        gta2dx9::SpriteDrawSite(_ReturnAddress());
        g_world.Live().AddSprite(flags, texture, vertices, 4, lamps);
        return;
    }
    ProbeScreenQuad(_ReturnAddress(), flags, texture, vertices);
    if (reinterpret_cast<uintptr_t>(_ReturnAddress()) == gta2dx9::kScreenSpriteReturn) {
        const bool pop = gta2dx9::HudPassTakeScorePop();
        g_world.GetOverlay().MarkScorePop(pop && !gta2dx9::HudPassActive());
    }
    g_world.GetOverlay().Quad(flags, texture, vertices, shade);
}

// Not UI at all: the only caller is FUN_0046c210, the triangular half-wall of a
// partial block, so this is map geometry and belongs in the world.
__declspec(dllexport) void __stdcall gbh_DrawTriangle(unsigned flags, void* texture,
                                                      float* vertices, unsigned char shade) {
    gta2dx9::FrameLogHookScope frameLogScope;
    if (Proxying() && g_p_gbh_DrawTriangle) {
        Backend<void(__stdcall*)(unsigned, void*, float*, unsigned char)>(g_p_gbh_DrawTriangle)(
            flags, texture, vertices, shade);
        return;
    }
    // World geometry, and the static mesh already builds it, so the stream is
    // ignored exactly the way gbh_DrawTile is - but it is the only place the
    // awkward block shapes show their real corners, so they are logged.
    (void)flags; (void)texture; (void)vertices; (void)shade;
    g_world.CheckDrawnShape(3);
}

__declspec(dllexport) void __stdcall gbh_DrawFlatRect(float* vertices, unsigned colour) {
    gta2dx9::FrameLogHookScope frameLogScope;
    if (Proxying() && g_p_gbh_DrawFlatRect) {
        Backend<void(__stdcall*)(float*, unsigned)>(g_p_gbh_DrawFlatRect)(vertices, colour);
        return;
    }
    g_world.GetOverlay().FlatRect(vertices, colour);
}

// ---------------------------------------------------------------------------
// Lighting.
//
// The one part of the gbh_* interface that is genuinely world space. GTA2 works
// out every light in the frame itself - map lamps, traffic lights, headlights -
// and lists them here in tile coordinates. The original renderer used them for
// per-vertex lighting; we hand them to RTX Remix as real lights instead.
// ---------------------------------------------------------------------------

// Opens the frame's list. Only called during a world render, and only when the
// game's own `lighting` option is on.
__declspec(dllexport) void __stdcall gbh_ResetLights() {
    if (Proxying() && g_p_gbh_ResetLights) {
        Backend<void(__stdcall*)()>(g_p_gbh_ResetLights)();
        return;
    }
    gta2dx9::LightsBeginCollect();
}

// One 20-byte descriptor. Decoded in remix_lights.cpp; the layout is in
// docs/lighting-analysis.md.
__declspec(dllexport) void __stdcall gbh_AddLight(void* descriptor) {
    gta2dx9::FrameLogHookScope frameLogScope;
    if (Proxying() && g_p_gbh_AddLight) {
        Backend<void(__stdcall*)(void*)>(g_p_gbh_AddLight)(descriptor);
        return;
    }
    gta2dx9::LightsAddRaw(descriptor);
}

__declspec(dllexport) void __stdcall gbh_SetAmbient(float ambient) {
    if (Proxying() && g_p_gbh_SetAmbient) {
        Backend<void(__stdcall*)(float)>(g_p_gbh_SetAmbient)(ambient);
        return;
    }
    gta2dx9::LightsSetAmbient(ambient);
}

// Floats, not ints. The game's only call site builds them with fild/fstp at
// gta2.exe!0x004CAF1F and passes gbh_SetWindow(0.0f, 0.0f, width-1, height-1).
// Declared as ints, 639.0f arrives as 1142312960, which NoteWindow rejected as
// out of range - so this call had never once told the overlay anything, and the
// menu was laid out to a default that happened to be right until a level had
// been played.
// Called by our video device proxy when GTA2 clears its screen.
//
// The menu paints incrementally and clears only when it wants a repaint, so this
// is the only moment the 2D layer may be discarded. The proxy is a separate DLL
// - it wears the game's videoname - so the two are joined by this one export
// rather than by sharing state.
extern "C" __declspec(dllexport) void __stdcall gta2dx9_NoteScreenClear() {
    g_world.NoteScreenClear();
}

__declspec(dllexport) void __stdcall gbh_SetWindow(float a, float b, float c, float d) {
    if (Proxying() && g_p_gbh_SetWindow) {
        Backend<void(__stdcall*)(float, float, float, float)>(g_p_gbh_SetWindow)(a, b, c, d);
        return;
    }
    g_world.GetOverlay().NoteWindow(a, b, c, d);
}

__declspec(dllexport) void __stdcall gbh_InitImageTable(int count) {
    if (Proxying() && g_p_gbh_InitImageTable) {
        Backend<void(__stdcall*)(int)>(g_p_gbh_InitImageTable)(count);
        return;
    }
    g_world.GetOverlay().InitImageTable(count);
}

__declspec(dllexport) void __stdcall gbh_FreeImageTable() {
    if (Proxying() && g_p_gbh_FreeImageTable) { Backend<void(__stdcall*)()>(g_p_gbh_FreeImageTable)(); return; }
    g_world.GetOverlay().FreeImageTable();
}

// Returns an int, as the original does: the front end decides whether to draw
// the second half of its background on it. See Overlay::BlitImage.
__declspec(dllexport) int __stdcall gbh_BlitImage(int image, int srcX1, int srcY1, int srcX2,
                                                  int srcY2, int dstX, int dstY) {
    gta2dx9::FrameLogHookScope frameLogScope;
    if (Proxying() && g_p_gbh_BlitImage) {
        return Backend<int(__stdcall*)(int, int, int, int, int, int, int)>(g_p_gbh_BlitImage)(
            image, srcX1, srcY1, srcX2, srcY2, dstX, dstY);
    }
    return g_world.GetOverlay().BlitImage(image, srcX1, srcY1, srcX2, srcY2, dstX, dstY);
}

__declspec(dllexport) void __stdcall DrawLine(int x1, int y1, int x2, int y2, int colour) {
    if (Proxying() && g_p_DrawLine) {
        Backend<void(__stdcall*)(int, int, int, int, int)>(g_p_DrawLine)(x1, y1, x2, y2, colour);
        return;
    }
    g_world.GetOverlay().Line(x1, y1, x2, y2, static_cast<uint32_t>(colour));
}

__declspec(dllexport) void __stdcall gbh_Plot(int x, int y, int colour, int spare) {
    if (Proxying() && g_p_gbh_Plot) {
        Backend<void(__stdcall*)(int, int, int, int)>(g_p_gbh_Plot)(x, y, colour, spare);
        return;
    }
    g_world.GetOverlay().Line(x, y, x + 1, y, static_cast<uint32_t>(colour));
}

// The remaining entry points either drive the screen-space draw stream, which is
// unusable for path tracing, or the software UI surface we do not present.
#define PASSTHROUGH_0(name)                                                    \
    __declspec(dllexport) void __stdcall name() {                              \
        if (Proxying() && g_p_##name) Backend<void(__stdcall*)()>(g_p_##name)(); \
    }
#define PASSTHROUGH_1(name, T0)                                                \
    __declspec(dllexport) void __stdcall name(T0 a) {                          \
        if (Proxying() && g_p_##name) Backend<void(__stdcall*)(T0)>(g_p_##name)(a); \
    }
#define PASSTHROUGH_2(name, T0, T1)                                            \
    __declspec(dllexport) void __stdcall name(T0 a, T1 b) {                    \
        if (Proxying() && g_p_##name) Backend<void(__stdcall*)(T0, T1)>(g_p_##name)(a, b); \
    }
#define PASSTHROUGH_3(name, T0, T1, T2)                                        \
    __declspec(dllexport) void __stdcall name(T0 a, T1 b, T2 c) {              \
        if (Proxying() && g_p_##name) Backend<void(__stdcall*)(T0, T1, T2)>(g_p_##name)(a, b, c); \
    }
#define PASSTHROUGH_4(name, T0, T1, T2, T3)                                    \
    __declspec(dllexport) void __stdcall name(T0 a, T1 b, T2 c, T3 d) {        \
        if (Proxying() && g_p_##name) Backend<void(__stdcall*)(T0, T1, T2, T3)>(g_p_##name)(a, b, c, d); \
    }
#define PASSTHROUGH_5(name, T0, T1, T2, T3, T4)                                \
    __declspec(dllexport) void __stdcall name(T0 a, T1 b, T2 c, T3 d, T4 e) {  \
        if (Proxying() && g_p_##name) Backend<void(__stdcall*)(T0, T1, T2, T3, T4)>(g_p_##name)(a, b, c, d, e); \
    }
#define PASSTHROUGH_6(name, T0, T1, T2, T3, T4, T5)                            \
    __declspec(dllexport) void __stdcall name(T0 a, T1 b, T2 c, T3 d, T4 e, T5 f) { \
        if (Proxying() && g_p_##name) Backend<void(__stdcall*)(T0, T1, T2, T3, T4, T5)>(g_p_##name)(a, b, c, d, e, f); \
    }
#define PASSTHROUGH_7(name, T0, T1, T2, T3, T4, T5, T6)                        \
    __declspec(dllexport) void __stdcall name(T0 a, T1 b, T2 c, T3 d, T4 e, T5 f, T6 g) { \
        if (Proxying() && g_p_##name) Backend<void(__stdcall*)(T0, T1, T2, T3, T4, T5, T6)>(g_p_##name)(a, b, c, d, e, f, g); \
    }

// gbh_DrawTilePart shares gbh_DrawTile's implementation in the original, so it
// is world geometry too and is ignored for the same reason.
PASSTHROUGH_4(gbh_DrawTilePart, unsigned, void*, float*, unsigned char)
PASSTHROUGH_1(gbh_PrintBitmap, void*)
PASSTHROUGH_0(gbh_SetColourDepth)
PASSTHROUGH_1(ConvertColourBank, int)
PASSTHROUGH_3(MakeScreenTable, void*, unsigned, int)
PASSTHROUGH_5(SetShadeTableA, int, int, int, int, int)
PASSTHROUGH_6(gbh_BlitBuffer, int, int, int, int, int, int)
PASSTHROUGH_2(gbh_Convert16BitGraphic, int, int)

}  // extern "C"

// The original renderer's blit, for plugins that patch it.
//
// Plugins written for the original game patch d3ddll.dll as well as gta2.exe:
// when a module of that name loads they find "89 7C 24 28 89 74 24 2C" in it -
// two stores in the original gbh_BlitImage - and hook it to rescale the front
// end's backgrounds. At least one widely used one takes the first match without
// checking there is one, so a d3ddll.dll that is not the original - this one,
// under that name - has it read through a null pointer, and the game dies on
// boot before this DLL's DllMain even runs.
//
// So the sequence is here, once, in a function nothing calls. The plugin finds
// it, hooks it, and carries on; the hook does nothing, which is right, because
// the blit it was correcting is the original renderer's, and this renderer
// rescales the front end itself (Overlay::BlitImage).
//
// Kept referenced so the linker cannot drop it, and counted at attach: if the
// compiler ever emits the same two stores in real code ahead of this, a plugin
// would patch that instead, and the log says so.
#ifdef _MSC_VER
extern "C" __declspec(naked) void OriginalBlitStores() {
    __asm {
        mov dword ptr [esp + 0x28], edi
        mov dword ptr [esp + 0x2C], esi
        ret
    }
}
#else
extern "C" void OriginalBlitStores();
__asm__(
    ".text\n"
    ".intel_syntax noprefix\n"
    ".globl _OriginalBlitStores\n"
    "_OriginalBlitStores:\n"
    "    mov dword ptr [esp + 0x28], edi\n"
    "    mov dword ptr [esp + 0x2C], esi\n"
    "    ret\n"
    ".att_syntax prefix\n"
    );
#endif
extern "C" void (*volatile g_originalBlitStores)() = OriginalBlitStores;

namespace {

// How often the pattern occurs in this DLL's code, and whether the first
// occurrence is the copy above - which is what a plugin will patch.
void CheckOriginalBlitStores(HMODULE module) {
    const uint8_t* base = reinterpret_cast<const uint8_t*>(module);
    const IMAGE_DOS_HEADER* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const IMAGE_NT_HEADERS* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const uint8_t* begin = base + nt->OptionalHeader.BaseOfCode;
    const size_t size = nt->OptionalHeader.SizeOfCode;
    static const uint8_t kPattern[] = {0x89, 0x7C, 0x24, 0x28, 0x89, 0x74, 0x24, 0x2C};
    int count = 0;
    const uint8_t* first = nullptr;
    for (size_t i = 0; i + sizeof(kPattern) <= size; ++i) {
        if (memcmp(begin + i, kPattern, sizeof(kPattern)) == 0) {
            if (!first) first = begin + i;
            ++count;
        }
    }
    const uint8_t* copy = reinterpret_cast<const uint8_t*>(g_originalBlitStores);
    // A jump where the copy starts is a plugin's hook: it got there first, which
    // is the whole point.
    if (copy[0] == 0xE9 && count == 0) {
        Log("a plugin hooked the original blit's stores here, as intended");
        return;
    }
    if (count == 1 && first == copy) return;
    Log("original blit stores: pattern found %d time(s), first %s the copy - a plugin "
        "would patch live code", count, first == copy ? "is" : "is NOT");
}

}  // namespace

// plugin_draw.h, for plugin_d3d6.cpp, which cannot see the overlay's headers.
namespace gta2dx9 {
int PluginImageCreate(int width, int height, const uint32_t* argb) {
    return g_world.GetOverlay().CreatePluginImage(width, height, argb);
}
void PluginImageUpdate(int id, int width, int height, const uint32_t* argb) {
    g_world.GetOverlay().UpdatePluginImage(id, width, height, argb);
}
void PluginImageRelease(int id) { g_world.GetOverlay().ReleasePluginImage(id); }
void PluginDraw(PluginPrimitive type, const PluginVertex* vertices, int count, int image,
                bool additive, bool linear) {
    g_world.GetOverlay().PluginPrimitives(type, vertices, count, image, additive, linear);
}
}  // namespace gta2dx9

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        // The GCC build's stand-in for __try; nothing on MSVC. See compat.h.
        gta2dx9::SehCompatInstall();
        g_self = module;
        DisableThreadLibraryCalls(module);
        gta2dx9::OpenLog();
        gta2dx9::MemStatsInit();   // FIX-PERF-4: the memory counters at std::terminate (before InstallLastWords, which chains to it)
        Log("gta2dx9.dll attached to pid %lu, loaded at %p", GetCurrentProcessId(), static_cast<void*>(module));
        gta2dx9::crash::Init();   // FIX-HANG-1: the fatal log, the stall limit, the handles the last words need
        InstallLastWords();   // FIX-STABILITY-1: terminate / abort / unhandled exceptions log first
        CheckOriginalBlitStores(module);
        // Before any plugin can look for the original renderer's device.
        gta2dx9::PluginD3D6Init(module);
    } else if (reason == DLL_PROCESS_DETACH) {
        gta2dx9::crash::Shutdown();
        gta2dx9::CloseLog();
    }
    return TRUE;
}
