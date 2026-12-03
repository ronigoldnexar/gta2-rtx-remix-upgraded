// AUTO-DRIVE / BADAS: the link to Nexar's BADAS-3 edge model (collision risk, future ego trajectory),
// the safety layer of Auto Drive. docs/auto-drive.md, section "BADAS".
//
// The DLL renders a small dashcam view of the road ahead from the player's car (8 Hz of game time,
// 256x256 offscreen, area-downsampled to 128x128, read back asynchronously) and streams it over TCP
// (127.0.0.1:[auto_drive] badas_port, default 47820) to tools/badas_drive/server.py, which runs the
// model and answers each frame with a BadasOutput. A client thread owns the socket: nothing here
// blocks the render thread. Off unless Auto Drive asks for it (BadasSetAutoDrive) or [auto_drive]
// badas=1 / GTA2DX9_BADAS=1.
//
// GTA2DX9_BADAS_MOCK=1 (or [auto_drive] badas_mock=1): no capture, no socket; the outputs are made up
// from the game (a straight-ahead trajectory at the car's speed, risk from the time to reach the
// nearest car ahead), so the drive and the overlay can be built and tested without the model.
#pragma once

#include <cstdint>

// The interface the Auto Drive agents code against: do not change the layout.
struct BadasOutput {
    uint32_t seq;            // the frame this answers (the DLL's dashcam frame counter)
    double t_game;           // game seconds of that frame (frames / 30, paused time excluded)
    float risk_q;            // sigmoid(risk_logit + b), b the operating point's offset (shipped -1.8099: 5 % FA)
    float risk_smoothed;     // q through the shipped RiskSmoother (rise 0.85, fall 0.5) at 8 Hz
    uint8_t alert;           // risk_smoothed >= 0.75
    float speed_mps;         // the model's own speed estimate (speed head), metres a second
    int n_modes;             // trajectory modes (6)
    int n_steps;             // steps per mode (64)
    float dt;                // seconds per step (0.1: 6.4 s)
    float mode_prob[6];      // softmax of the selector's mode logits
    int best_mode;           // argmax of mode_prob
    float traj[6][64][2];    // ego frame metres: x forward, y left; traj[m][i] is at (i + 1) * dt
    int n_long;              // points in long_path
    float long_path[128][2]; // MotionStream's online past path, ego frame metres, newest (0, 0) first, 0.5 s apart
    float metres_per_block;  // metres in one GTA2 block for this output (divide metres by it to get blocks)
};

// The newest output; false when there is none newer than 0.5 s (wall clock and game time), e.g. the
// server is not running, the stream is warming up (2 s after a start, a cut, a pause) or the link is off.
bool BadasLatest(BadasOutput* out);

struct IDirect3DDevice9;

namespace gta2dx9 {

using ::BadasLatest;
using ::BadasOutput;

// dllmain, once: [auto_drive] badas, badas_port, badas_mock, badas_capture, badas_cam_*, metres_per_block.
void BadasLoad(const char* iniPath);
// Auto Drive on or off (the drive itself calls this); with [auto_drive] badas=1 the link runs either way.
void BadasSetAutoDrive(bool on);
// The link is running (capture and socket, or the mock).
bool BadasActive();
bool BadasMockMode();
// metres in one block: [auto_drive] metres_per_block (default kBadasMetresPerBlock).
float BadasMetresPerBlock();
constexpr float kBadasMetresPerBlock = 4.0f;   // the one scale of Auto Drive: the core, the overlay, the citymap, Remix

// The player's car as world_view sees it each frame (game frame: x east, y south, z the level, blocks).
struct BadasCar {
    bool valid = false;          // in a level, at the wheel of a car (not a train)
    const void* vehicle = nullptr;
    float x = 0.0f, y = 0.0f, z = 0.0f;
    float dirX = 0.0f, dirY = 1.0f;
    float nose = 0.55f;          // blocks from (x, y) to the drawn body's nose along the heading (the nose mount)
    bool haveCabin = false;      // the body's cabin is known (CarBodiesCabin): the windscreen mount can be used
    float windscreen = 0.0f;     // blocks ahead of (x, y) to the windscreen's base
    float roof = 0.36f;          // the roof, blocks above the car's ground
};

// world_view, once a rendered frame (the game steps once per frame: 1/30 game second). `paused` stops
// the game clock. Returns true when a dashcam frame is due now and should be drawn offscreen: the
// caller then sets up the camera from BadasDashcamCamera and draws between BadasBeginCapture and
// BadasEndCapture. `street`: a settled street view (third or first person, no move in progress), the
// only presentation with 3D cars; `remix`: the Remix device (then the main view is downsampled
// instead, first person only, see badas_capture).
bool BadasFrame(IDirect3DDevice9* device, bool inLevel, bool paused, bool street, bool remix, bool firstPerson,
                const BadasCar& car);
// The dashcam in the renderer's frame (x east, y up, z north; yaw 0 looks north): eye, yaw, pitch, fovY (radians).
void BadasDashcamCamera(float eye[3], float* yaw, float* pitch, float* fovY, int width, int height);
// The dashcams to draw this tick (1; more only for evaluation recordings, GTA2DX9_BADAS_EVAL_CAMS), which one is being
// drawn, and whether the player's own car is to be left out of its pass (the windscreen mount).
int BadasCameraCount();
void BadasSelectCamera(int i);
bool BadasHideOwnCar();
// Points the device at the 256x256 dashcam target (states captured); false: skip the pass this time.
bool BadasBeginCapture(IDirect3DDevice9* device);
// Puts the targets and states back and queues the downsample and the asynchronous readback.
void BadasEndCapture(IDirect3DDevice9* device);
// The main-view fallback: when BadasFrame asked for it (BadasWantsMainView), the back buffer (world drawn,
// no UI yet) is downsampled into the dashcam frame. Call after the world, before the UI layer.
bool BadasWantsMainView();
void BadasCaptureMainView(IDirect3DDevice9* device);
// world_view, at the top of every frame before anything is drawn: read back the dashcam frames the GPU has finished
// (here the copy waits on nothing queued: wined3d's GetRenderTargetData drains its command stream first).
void BadasPoll(IDirect3DDevice9* device);
// WorldView::Shutdown: the device's resources.
void BadasReleaseDevice();

}  // namespace gta2dx9
