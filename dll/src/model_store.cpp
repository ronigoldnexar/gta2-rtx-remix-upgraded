#include "mem_stats.h"
#include "thread_watch.h"
#include "model_store.h"
#include "car_glass.h"
#include "identity.h"
#include "car_coat.h"    // FIX-CAR-SHADING-1

#include <algorithm>
#include <cctype>
#include <cmath>
#include <unordered_map>
#include <cstdio>
#include <cstring>
#include <array>
#include <deque>
#include <mutex>
#include <map>
#include <memory>
#include <tuple>
#include <unordered_set>
#include <set>

#include "frame_log.h"
#include "log.h"
#include "remix_api.h"

#define XXH_INLINE_ALL
#include "../deps/xxhash/xxhash.h"

namespace gta2dx9 {
namespace {

// A deque, not a vector: every Model* handed out (sprites keep one across a
// frame, car bodies and map objects key caches by it) must stay valid for the
// process's life, and a deque never moves its elements when it grows.
std::deque<Model> g_models;
std::unordered_set<const Model*> g_known;   // every address the store ever handed out
// Meshes of derived models registered with dynamicBuffers (PERF-3): their buffers are
// dynamic default-pool buffers written with DISCARD (see BuffersFor).
std::unordered_set<const ModelMesh*> g_dynamicMeshes;
std::map<std::string, size_t> g_byName;
std::vector<std::string> g_carDefault;    // cycled by sprite number
std::map<int, std::string> g_carBySprite;
std::map<int, std::string> g_carByModel;   // by the game's vehicle model number
float g_paintTint[3] = {1.0f, 1.0f, 1.0f};
bool g_paintTintOn = false;
// FIX-CAR-RENDER: soft car paint masks. The importer's paint split is a binary texel mask
// (hue/saturation threshold) drawn as two alpha-tested halves; a repaint far from the
// model's own paint then showed as two flat tones with speckled, stair-stepped borders.
// With soft masks on, a car's "_paint" texture gets an 8-bit coverage alpha (the binary
// mask widened by chroma similarity, then blurred) and the car is one draw of the paint
// half: colour = texel * lerp(1, tint, coverage). The rest half is skipped. Off under
// Remix (which keeps the alpha-tested pair) and on devices without the TEMP stage argument.
bool g_softPaintSetting = true;
int g_softPaintCaps = -1;                       // -1 unknown, 0 no, 1 yes
std::unordered_set<std::string> g_softPaintTex;  // "_paint" textures given a soft mask
std::unordered_set<std::string> g_paintRests;    // the other half of a split texture

// A JSON object of "number": "name" pairs, as the cars maps are written.
std::map<int, std::string> NumberMap(const std::string& text, const char* key) {
    std::map<int, std::string> out;
    const std::string quoted = std::string("\"") + key + "\"";
    const size_t at = text.find(quoted);
    if (at == std::string::npos) return out;
    const size_t open = text.find('{', at);
    const size_t close = text.find('}', open);
    if (open == std::string::npos || close == std::string::npos) return out;
    const std::string block = text.substr(open + 1, close - open - 1);
    size_t pos = 0;
    while (true) {
        const size_t q1 = block.find('"', pos);
        if (q1 == std::string::npos) break;
        const size_t q2 = block.find('"', q1 + 1);
        const size_t q3 = block.find('"', q2 + 1);
        const size_t q4 = block.find('"', q3 + 1);
        if (q2 == std::string::npos || q3 == std::string::npos || q4 == std::string::npos) break;
        const std::string number = block.substr(q1 + 1, q2 - q1 - 1), name = block.substr(q3 + 1, q4 - q3 - 1);
        if (!number.empty() && isdigit(static_cast<unsigned char>(number[0]))) out[atoi(number.c_str())] = name;
        pos = q4 + 1;
    }
    return out;
}
std::string g_pedestrian;
std::vector<std::string> g_pedestrians;  // the "pedestrians" list, g_pedestrian when there is none
// Pedestrian types from the manifest: which remaps, which models, tinted or not.
struct PedType {
    std::string name;
    std::vector<int> remaps;
    std::vector<std::string> models;
    bool tint = false;
    float scale = 1.0f, width = 1.0f;       // ASSET-PEDS-2: the type's build (the Hulks), 1 = the crowd's
};
std::vector<PedType> g_pedTypes;
int g_pedTypeByRemap[64];                 // index into g_pedTypes, -1 none
float g_pedRemapColour[64][3];            // the remap's clothing colour (0-255), 0 when unknown
float g_pedOutfit[64][9];                 // ASSET-PEDS: top, bottom, hair (0-255) by remap, 0 = keep the avatar's
bool g_zoneOn = false;
float g_zoneTint[3][3] = {};
bool g_zoneHair = false;
std::map<int, int> g_pedRemapByPalette;   // physical palette -> remap, from the loaded style
std::map<std::string, std::string> g_props;
std::vector<gta2::Vec3> g_mapLamps;
std::vector<gta2::Vec3> g_mapLampPosts;   // see MapLampPosts
std::string g_folder;
bool g_loaded = false;
int g_drawn = 0;

std::map<std::string, IDirect3DTexture9*> g_textures;
size_t g_textureBytes = 0;

bool ReadAll(const std::string& path, std::vector<uint8_t>* out) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    out->resize(size > 0 ? static_cast<size_t>(size) : 0);
    const bool ok = size > 0 && fread(out->data(), 1, out->size(), f) == out->size();
    fclose(f);
    return ok;
}

// The model textures' files, read ahead on a thread of their own (PERF-2). The warm-up
// below creates and uploads every model texture in the first seconds of a level; with
// 73 car models that is ~680 TGA files, and reading them on the render thread put
// 10-100 ms spikes into those seconds. The reader keeps at most kPrefetchBytes of
// files waiting; TextureFor takes a file from here when it is ready and reads it
// itself otherwise, so nothing ever waits on the thread.
constexpr size_t kPrefetchBytes = 96u << 20;
CRITICAL_SECTION g_prefetchLock;
std::map<std::string, std::vector<uint8_t>> g_prefetched;
size_t g_prefetchedBytes = 0;
std::vector<std::string> g_prefetchList;   // read in this order; fixed once the thread starts
volatile LONG g_prefetchStarted = 0;
volatile LONG g_prefetchSoften = 0;           // FIX-PERF-VSWITCH: the reader softens car paint masks
std::set<std::string> g_prefetchSoftened;     // files the reader softened (under g_prefetchLock)
// QA5090-HITCH3: files a car held off screen is waiting for (car_bodies HullMayShow), read before the list and past
// the byte cap (the list waits on the warm-up, which in a street view takes 2 steps a frame: a car's files ~25 s
// into a level were not there, and reading them on the render thread cost ~100 ms each on Tokyo).
std::deque<std::string> g_prefetchUrgent;     // under g_prefetchLock
std::set<std::string> g_prefetchUrgentSeen;   // asked for once each; the list skips them (under g_prefetchLock)
bool CarTextureName(const std::string& file);
void SoftenPaintMask(uint8_t* px, int w, int h);

void PrefetchRead(const std::string& file);
bool PrefetchTakeUrgent() {
    std::string file;
    EnterCriticalSection(&g_prefetchLock);
    if (!g_prefetchUrgent.empty()) { file = std::move(g_prefetchUrgent.front()); g_prefetchUrgent.pop_front(); }
    LeaveCriticalSection(&g_prefetchLock);
    if (file.empty()) return false;
    PrefetchRead(file);
    return true;
}
DWORD WINAPI PrefetchThread(void*) {
    NameThisThread("model prefetch");
    for (const std::string& file : g_prefetchList) {
        for (;;) {
            if (PrefetchTakeUrgent()) continue;
            EnterCriticalSection(&g_prefetchLock);
            const size_t waiting = g_prefetchedBytes;
            LeaveCriticalSection(&g_prefetchLock);
            if (waiting < kPrefetchBytes) break;
            Sleep(5);
        }
        EnterCriticalSection(&g_prefetchLock);
        const bool asked = g_prefetchUrgentSeen.count(file) != 0;
        LeaveCriticalSection(&g_prefetchLock);
        if (!asked) PrefetchRead(file);
    }
    for (;;) if (!PrefetchTakeUrgent()) Sleep(10);   // the list done: the held cars' files as they are asked for
    return 0;
}
void PrefetchRead(const std::string& file) {
    {
        std::vector<uint8_t> data;
        if (!ReadAll(g_folder + "\\" + file, &data)) return;
        // FIX-PERF-VSWITCH: a car's soft paint mask is worked out here rather than on the render
        // thread (SoftenPaintMask is tens of ms a picture), once the render thread has said it
        // applies (g_prefetchSoften: the setting, the device's stages, no Remix).
        bool softened = false;
        if (g_prefetchSoften && data.size() > 18 && data[2] == 2 && data[16] == 32 && file.size() > 10 &&
            file.compare(file.size() - 10, 10, "_paint.tga") == 0 && CarTextureName(file)) {
            const int w = data[12] | (data[13] << 8), h = data[14] | (data[15] << 8);
            if (w > 0 && h > 0 && data.size() >= 18u + static_cast<size_t>(w) * h * 4) {
                SoftenPaintMask(&data[18], w, h);
                softened = true;
            }
        }
        EnterCriticalSection(&g_prefetchLock);
        g_prefetchedBytes += data.size();
        g_prefetched[file] = std::move(data);
        if (softened) g_prefetchSoftened.insert(file);
        LeaveCriticalSection(&g_prefetchLock);
    }
}
// QA5090-HITCH3: a file wanted now, to the front of the reader (once).
void PrefetchUrgent(const std::string& file) {
    if (!g_prefetchStarted) return;
    EnterCriticalSection(&g_prefetchLock);
    if (g_prefetchUrgentSeen.insert(file).second) g_prefetchUrgent.push_back(file);
    LeaveCriticalSection(&g_prefetchLock);
}

// The prefetched file, moved out; false when the reader has not got to it (or never will).
bool TakePrefetched(const std::string& file, std::vector<uint8_t>* out, bool* softened = nullptr) {
    if (!g_prefetchStarted) return false;
    EnterCriticalSection(&g_prefetchLock);
    auto it = g_prefetched.find(file);
    const bool found = it != g_prefetched.end();
    if (found) {
        g_prefetchedBytes -= it->second.size();
        out->swap(it->second);
        g_prefetched.erase(it);
        if (softened) *softened = g_prefetchSoftened.erase(file) != 0;
    }
    LeaveCriticalSection(&g_prefetchLock);
    return found;
}

bool PrefetchReady(const std::string& file) {
    if (!g_prefetchStarted) return true;
    EnterCriticalSection(&g_prefetchLock);
    const bool found = g_prefetched.count(file) != 0;
    LeaveCriticalSection(&g_prefetchLock);
    return found;
}

struct Reader {
    const uint8_t* p;
    const uint8_t* end;
    bool ok = true;
    template <typename T> T Get() {
        T v{};
        if (p + sizeof(T) > end) { ok = false; return v; }
        memcpy(&v, p, sizeof(T));
        p += sizeof(T);
        return v;
    }
    void Bytes(void* out, size_t n) {
        if (p + n > end) { ok = false; memset(out, 0, n); return; }
        memcpy(out, p, n);
        p += n;
    }
};

bool LoadModel(const std::string& path, Model* model) {
    std::vector<uint8_t> data;
    if (!ReadAll(path, &data) || data.size() < 20 || memcmp(data.data(), "GMSH", 4) != 0) return false;
    Reader r{data.data() + 4, data.data() + data.size()};
    const uint32_t version = r.Get<uint32_t>();
    const uint32_t nodes = r.Get<uint32_t>(), meshes = r.Get<uint32_t>(), anims = r.Get<uint32_t>();
    const uint32_t skins = version >= 2 ? r.Get<uint32_t>() : 0;
    if ((version != 1 && version != 2) || nodes > 4096 || meshes > 4096 || anims > 256 || skins > 64) return false;
    model->nodes.resize(nodes);
    for (ModelNode& n : model->nodes) {
        r.Bytes(n.name, 32);
        n.name[31] = '\0';
        n.parent = r.Get<int32_t>();
        n.translation = {r.Get<float>(), r.Get<float>(), r.Get<float>()};
        for (float& q : n.rotation) q = r.Get<float>();
        n.scale = {r.Get<float>(), r.Get<float>(), r.Get<float>()};
        n.mesh = r.Get<int32_t>();
    }
    model->meshes.resize(meshes);
    for (ModelMesh& m : model->meshes) {
        const uint32_t vertices = r.Get<uint32_t>(), indices = r.Get<uint32_t>();
        char texture[64];
        r.Bytes(texture, 64);
        texture[63] = '\0';
        m.texture = texture;
        m.skin = version >= 2 ? r.Get<int32_t>() : -1;
        if (vertices > 2000000 || indices > 6000000 || !r.ok) return false;
        m.vertices.resize(vertices);
        r.Bytes(m.vertices.data(), vertices * sizeof(ModelVertex));
        {
            // VEHICLE-ART-22 (qav55 027 "flat white square at the cone tip"): a vertex whose stored normal is not a
            // number (a generator's surface collapsing to a point: 027's soft-serve tip, 40 vertices) lit the
            // fixed-function draw black and turned FIX-CAR-SHADING-1's coat pass over the wheel-split copy into an
            // unlit 0.06-block grey square at the tip. Such a normal is replaced by +y (straight up) at load.
            int bad = 0;
            for (ModelVertex& v : m.vertices) {
                if (std::isfinite(v.nx) && std::isfinite(v.ny) && std::isfinite(v.nz)) continue;
                v.nx = 0.0f; v.ny = 1.0f; v.nz = 0.0f; ++bad;
            }
            if (bad) Log("models: %s: %d vertex normals were not numbers (%s), set to +y", path.c_str(), bad, m.texture.c_str());
        }
        if (m.skin >= 0) {
            m.weights.resize(vertices);
            for (ModelSkinWeight& w : m.weights) {
                for (uint16_t& j : w.joint) j = r.Get<uint16_t>();
                for (float& f : w.weight) f = r.Get<float>();
            }
            model->skinned = true;
        }
        m.indices.resize(indices);
        r.Bytes(m.indices.data(), indices * sizeof(uint32_t));
        for (uint32_t& i : m.indices) if (i >= vertices) i = 0;
    }
    model->animations.resize(anims);
    for (ModelAnimation& a : model->animations) {
        char name[32];
        r.Bytes(name, 32);
        name[31] = '\0';
        a.name = name;
        const uint32_t channels = r.Get<uint32_t>();
        if (channels > 4096 || !r.ok) return false;
        a.channels.resize(channels);
        for (ModelChannel& c : a.channels) {
            c.node = r.Get<int32_t>();
            c.path = static_cast<int>(r.Get<uint32_t>());
            const uint32_t keys = r.Get<uint32_t>();
            if (keys > 100000 || !r.ok) return false;
            c.times.resize(keys);
            r.Bytes(c.times.data(), keys * sizeof(float));
            const uint32_t per = c.path == 1 ? 4 : 3;
            c.values.resize(keys * per);
            r.Bytes(c.values.data(), keys * per * sizeof(float));
            if (!c.times.empty()) a.length = (std::max)(a.length, c.times.back());
        }
    }
    model->skins.resize(skins);
    for (ModelSkin& sk : model->skins) {
        const uint32_t joints = r.Get<uint32_t>();
        if (joints > 1024 || !r.ok) return false;
        sk.joints.resize(joints);
        for (int& j : sk.joints) j = r.Get<int32_t>();
        sk.inverseBind.resize(joints);
        for (gta2::Mat4& m : sk.inverseBind) r.Bytes(m.m, sizeof(m.m));
    }
    for (ModelMesh& m : model->meshes) {
        if (m.skin >= static_cast<int>(model->skins.size())) m.skin = -1;
        for (ModelSkinWeight& w : m.weights)
            for (uint16_t& j : w.joint)
                if (m.skin >= 0 && j >= model->skins[m.skin].joints.size()) j = 0;
    }
    if (!r.ok) return false;
    // Bounds of the rest pose, through the node transforms.
    model->boundsMin = {1e9f, 1e9f, 1e9f};
    model->boundsMax = {-1e9f, -1e9f, -1e9f};
    return true;
}

gta2::Mat4 Multiply(const gta2::Mat4& a, const gta2::Mat4& b) {
    gta2::Mat4 out;
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k) s += a.m[r][k] * b.m[k][c];
            out.m[r][c] = s;
        }
    return out;
}

// Row-vector S * R * T from a translation, a unit quaternion and a scale.
gta2::Mat4 Compose(const gta2::Vec3& t, const float* q, const gta2::Vec3& s) {
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    gta2::Mat4 m;
    m.m[0][0] = (1 - 2 * (y * y + z * z)) * s.x; m.m[0][1] = (2 * (x * y + z * w)) * s.x; m.m[0][2] = (2 * (x * z - y * w)) * s.x;
    m.m[1][0] = (2 * (x * y - z * w)) * s.y;     m.m[1][1] = (1 - 2 * (x * x + z * z)) * s.y; m.m[1][2] = (2 * (y * z + x * w)) * s.y;
    m.m[2][0] = (2 * (x * z + y * w)) * s.z;     m.m[2][1] = (2 * (y * z - x * w)) * s.z;     m.m[2][2] = (1 - 2 * (x * x + y * y)) * s.z;
    m.m[3][0] = t.x; m.m[3][1] = t.y; m.m[3][2] = t.z; m.m[3][3] = 1.0f;
    return m;
}

// One clip's pose at `time`, written over the rest pose already in t/q/s.
void SampleClip(const Model& model, const ModelAnimation* animation, float time, std::vector<gta2::Vec3>* t,
                std::vector<std::array<float, 4>>* q, std::vector<gta2::Vec3>* s) {
    const size_t n = model.nodes.size();
    if (!animation || animation->length <= 0.0f) return;
    const float at = std::fmod(time, animation->length);
    for (const ModelChannel& c : animation->channels) {
        if (c.node < 0 || c.node >= static_cast<int>(n) || c.times.empty()) continue;
        const int per = c.path == 1 ? 4 : 3;
        // The keys either side of `at`, and where between them it falls.
        size_t k = 0;
        while (k + 1 < c.times.size() && c.times[k + 1] <= at) ++k;
        const size_t k2 = (std::min)(k + 1, c.times.size() - 1);
        const float span = c.times[k2] - c.times[k];
        const float f = span > 1e-6f ? (at - c.times[k]) / span : 0.0f;
        const float* a = &c.values[k * per];
        const float* b = &c.values[k2 * per];
        if (c.path == 1) {
            // Normalised linear blend of the quaternions, the short way.
            float dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
            const float sign = dot < 0.0f ? -1.0f : 1.0f;
            float r[4];
            for (int i = 0; i < 4; ++i) r[i] = a[i] * (1 - f) + b[i] * sign * f;
            const float len = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2] + r[3] * r[3]);
            if (len > 1e-6f) for (float& v : r) v /= len;
            memcpy((*q)[c.node].data(), r, sizeof(r));
        } else {
            gta2::Vec3 v{a[0] * (1 - f) + b[0] * f, a[1] * (1 - f) + b[1] * f, a[2] * (1 - f) + b[2] * f};
            (c.path == 0 ? (*t)[c.node] : (*s)[c.node]) = v;
        }
    }
}

// The node world matrices of a pose: `animation` at `time`, blended toward
// `second` at `secondTime` by `weight` (nlerp on the rotations, lerp on the
// rest), then composed down the parent chain.
static float g_torsoTwist = 0.0f;   // see ModelSetTorsoTwist
static float g_hip[4] = {};   // FIX-FIGURE-5: hip turn (radians) and shift (model space), see ModelSetHipShift
static float g_headTurn = 0.0f;     // see ModelSetHeadTurn
static bool g_hideHead = false;      // see ModelSetHideHead (FIX-COCKPIT-BODY)
// A node's world matrix turned about the model's vertical through its own
// origin (its children compose from it and turn with it).
static void TurnAboutUp(gta2::Mat4& M, float radians) {
    const float c = std::cos(radians), sn = std::sin(radians);
    const float px = M.m[3][0], pz = M.m[3][2];
    for (int r = 0; r < 4; ++r) {
        const float x = M.m[r][0], z = M.m[r][2];
        M.m[r][0] = x * c - z * sn;
        M.m[r][2] = x * sn + z * c;
    }
    M.m[3][0] += px - (px * c - pz * sn);
    M.m[3][2] += pz - (px * sn + pz * c);
}
// QB-27: the pose hook (see ModelSetPoseHook).
static ModelPoseHookFn g_poseHook = nullptr;
static void* g_poseHookContext = nullptr;
static uint64_t g_poseHookKey = 0;
// ANIM-VEHICLE-ENTRY: two-bone limb IK over the composed pose (see ModelSetLimbTarget).
// Limbs 0 left arm, 1 right arm, 2 left leg, 3 right leg; targets and poles in model space.
struct LimbIk { bool on = false; float t[3] = {}; float pole[3] = {}; float w = 0.0f; };
static LimbIk g_limbIk[4];
static uint64_t g_limbIkKey = 0;   // a hash of the quantised targets (the pose cache key)
static float g_limbResidual[4][3] = {};   // the part of each target out of reach last pose (model space)
struct LimbChain { int a = -1, b = -1, c = -1; std::vector<int> subA, subB, subC; };
static std::map<const Model*, std::array<LimbChain, 4>> g_limbChains;
static const std::array<LimbChain, 4>& LimbChainsFor(const Model& model) {
    auto it = g_limbChains.find(&model);
    if (it != g_limbChains.end()) return it->second;
    static const char* const kNames[4][3] = {{"Bip01 L UpperArm", "Bip01 L Forearm", "Bip01 L Hand"},
                                             {"Bip01 R UpperArm", "Bip01 R Forearm", "Bip01 R Hand"},
                                             {"Bip01 L Thigh", "Bip01 L Calf", "Bip01 L Foot"},
                                             {"Bip01 R Thigh", "Bip01 R Calf", "Bip01 R Foot"}};
    std::array<LimbChain, 4> chains;
    const int n = static_cast<int>(model.nodes.size());
    auto find = [&](const char* name) { for (int i = 0; i < n; ++i) if (strcmp(model.nodes[i].name, name) == 0) return i; return -1; };
    auto under = [&](int root, std::vector<int>* out) {
        for (int i = 0; i < n; ++i) {
            for (int k = i, guard = 0; k >= 0 && k < n && guard < 64; k = model.nodes[k].parent, ++guard) {
                if (k == root) { out->push_back(i); break; }
            }
        }
    };
    for (int l = 0; l < 4; ++l) {
        LimbChain& c = chains[l];
        c.a = find(kNames[l][0]); c.b = find(kNames[l][1]); c.c = find(kNames[l][2]);
        if (c.a < 0 || c.b < 0 || c.c < 0) { c.a = -1; continue; }
        under(c.a, &c.subA); under(c.b, &c.subB); under(c.c, &c.subC);
    }
    return g_limbChains.emplace(&model, chains).first->second;
}
// Rotates the nodes `sub` of `w` by the rotation taking direction u onto v, about `pivot`.
static void RotateNodes(std::vector<gta2::Mat4>* w, const std::vector<int>& sub, const gta2::Vec3& pivot,
                        gta2::Vec3 u, gta2::Vec3 v) {
    u = gta2::Normalize(u); v = gta2::Normalize(v);
    gta2::Vec3 axis = gta2::Cross(u, v);
    const float sn = std::sqrt(gta2::Dot(axis, axis)), cs = gta2::Dot(u, v);
    if (sn < 1e-6f) return;
    axis = axis * (1.0f / sn);
    const float k = 1.0f - cs;
    // Rodrigues, as a matrix R applied to column vectors: v' = R v.
    const float x = axis.x, y = axis.y, z = axis.z;
    const float R[3][3] = {{cs + x * x * k, x * y * k - z * sn, x * z * k + y * sn},
                           {y * x * k + z * sn, cs + y * y * k, y * z * k - x * sn},
                           {z * x * k - y * sn, z * y * k + x * sn, cs + z * z * k}};
    auto rot = [&](float* p) {
        const float a = p[0], b = p[1], c = p[2];
        p[0] = R[0][0] * a + R[0][1] * b + R[0][2] * c;
        p[1] = R[1][0] * a + R[1][1] * b + R[1][2] * c;
        p[2] = R[2][0] * a + R[2][1] * b + R[2][2] * c;
    };
    for (int i : sub) {
        gta2::Mat4& M = (*w)[i];
        for (int r = 0; r < 3; ++r) rot(M.m[r]);
        float p[3] = {M.m[3][0] - pivot.x, M.m[3][1] - pivot.y, M.m[3][2] - pivot.z};
        rot(p);
        M.m[3][0] = pivot.x + p[0]; M.m[3][1] = pivot.y + p[1]; M.m[3][2] = pivot.z + p[2];
    }
}
static void ApplyLimbIk(const Model& model, std::vector<gta2::Mat4>* w) {
    for (auto& r : g_limbResidual) r[0] = r[1] = r[2] = 0.0f;
    bool any = false;
    for (const LimbIk& l : g_limbIk) any = any || (l.on && l.w > 1e-3f);
    if (!any) return;
    const std::array<LimbChain, 4>& chains = LimbChainsFor(model);
    auto pos = [&](int i) { const gta2::Mat4& M = (*w)[i]; return gta2::Vec3{M.m[3][0], M.m[3][1], M.m[3][2]}; };
    for (int l = 0; l < 4; ++l) {
        const LimbIk& ik = g_limbIk[l];
        const LimbChain& ch = chains[l];
        if (!ik.on || ik.w <= 1e-3f || ch.a < 0) continue;
        // The end joint keeps the orientation the clip gave it (a foot stays flat,
        // a hand keeps its grip): remembered here, put back after the two turns.
        std::vector<gta2::Mat4> endRows;
        endRows.reserve(ch.subC.size());
        for (int i : ch.subC) endRows.push_back((*w)[i]);
        const gta2::Vec3 cOld = pos(ch.c);
        const gta2::Vec3 A = pos(ch.a), B = pos(ch.b), C = cOld;
        const float wgt = (std::min)(1.0f, ik.w);
        const gta2::Vec3 T{C.x + (ik.t[0] - C.x) * wgt, C.y + (ik.t[1] - C.y) * wgt, C.z + (ik.t[2] - C.z) * wgt};
        const gta2::Vec3 AB = B - A, BC = C - B, AT = T - A;
        const float la = std::sqrt(gta2::Dot(AB, AB)), lb = std::sqrt(gta2::Dot(BC, BC));
        {
            static std::set<std::pair<const Model*, int>> logged;
            if (logged.size() < 16 && logged.insert({&model, l}).second)
                Log("limb ik: %s limb %d upper %.3f lower %.3f (model height %.3f) root %.3f,%.3f,%.3f", model.name.c_str(), l, la, lb,
                    model.Height(), A.x, A.y, A.z);
        }
        float d = std::sqrt(gta2::Dot(AT, AT));
        if (la < 1e-5f || lb < 1e-5f || d < 1e-5f) continue;
        const gta2::Vec3 nrm = AT * (1.0f / d);
        d = (std::max)(std::fabs(la - lb) * 1.02f + 1e-4f, (std::min)(d, (la + lb) * 0.999f));
        // The bend: toward the pole, else the way the clip already bends it.
        gta2::Vec3 pole{ik.pole[0], ik.pole[1], ik.pole[2]};
        if (gta2::Dot(pole, pole) < 1e-8f) pole = AB;
        gta2::Vec3 bend = pole - nrm * gta2::Dot(pole, nrm);
        if (gta2::Dot(bend, bend) < 1e-10f) bend = AB - nrm * gta2::Dot(AB, nrm);
        if (gta2::Dot(bend, bend) < 1e-10f) continue;
        bend = gta2::Normalize(bend);
        const float cosA = (std::max)(-1.0f, (std::min)(1.0f, (la * la + d * d - lb * lb) / (2.0f * la * d)));
        const float sinA = std::sqrt((std::max)(0.0f, 1.0f - cosA * cosA));
        const gta2::Vec3 Bn = A + nrm * (la * cosA) + bend * (la * sinA);
        const gta2::Vec3 Tn = A + nrm * d;
        g_limbResidual[l][0] = T.x - Tn.x; g_limbResidual[l][1] = T.y - Tn.y; g_limbResidual[l][2] = T.z - Tn.z;
        RotateNodes(w, ch.subA, A, AB, Bn - A);
        const gta2::Vec3 C1 = pos(ch.c);
        RotateNodes(w, ch.subB, Bn, C1 - Bn, Tn - Bn);
        // The end joint and what hangs off it: moved with it, turned back to its own.
        const gta2::Vec3 cNew = pos(ch.c);
        for (size_t k = 0; k < ch.subC.size(); ++k) {
            gta2::Mat4& M = (*w)[ch.subC[k]];
            const gta2::Mat4& O = endRows[k];
            for (int r = 0; r < 3; ++r) for (int c = 0; c < 4; ++c) M.m[r][c] = O.m[r][c];
            M.m[3][0] = O.m[3][0] + (cNew.x - cOld.x);
            M.m[3][1] = O.m[3][1] + (cNew.y - cOld.y);
            M.m[3][2] = O.m[3][2] + (cNew.z - cOld.z);
        }
    }
}
// The overlay: a third clip blended over the pair (see ModelSetOverlay).
static const ModelAnimation* g_overlay = nullptr;
static float g_overlayTime = 0.0f, g_overlayWeight = 0.0f;
// ANIM-BLEND-AUDIT: more clips blended over the pair before the overlay, for one model
// (see ModelSetLayers).
static const Model* g_layerModel = nullptr;
static int g_layerCount = 0;
static const ModelAnimation* g_layerClip[kModelLayers] = {};
static float g_layerTime[kModelLayers] = {}, g_layerWeight[kModelLayers] = {};
// `clip` at `time` written over a copy of the pose so far (a joint the clip has no channel
// for keeps it), then blended into the pose by `weight` (lerp, nlerp on the rotations).
static void BlendOver(const Model& model, const ModelAnimation* clip, float time, float weight, std::vector<gta2::Vec3>& t,
                      std::vector<std::array<float, 4>>& q, std::vector<gta2::Vec3>& s) {
    const size_t n = model.nodes.size();
    std::vector<gta2::Vec3> t3(t), s3(s);
    std::vector<std::array<float, 4>> q3(q);
    SampleClip(model, clip, time, &t3, &q3, &s3);
    const float w = (std::min)(1.0f, weight), v = 1.0f - w;
    for (size_t i = 0; i < n; ++i) {
        t[i] = {t[i].x * v + t3[i].x * w, t[i].y * v + t3[i].y * w, t[i].z * v + t3[i].z * w};
        s[i] = {s[i].x * v + s3[i].x * w, s[i].y * v + s3[i].y * w, s[i].z * v + s3[i].z * w};
        const float* a = q[i].data();
        const float* b = q3[i].data();
        const float sign = (a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3]) < 0.0f ? -1.0f : 1.0f;
        float r[4];
        for (int k = 0; k < 4; ++k) r[k] = a[k] * v + b[k] * sign * w;
        const float len = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2] + r[3] * r[3]);
        if (len > 1e-6f) for (float& x : r) x /= len;
        memcpy(q[i].data(), r, sizeof(r));
    }
}
void NodeWorldsBlend(const Model& model, const ModelAnimation* animation, float time, const ModelAnimation* second,
                     float secondTime, float weight, std::vector<gta2::Mat4>* out) {
    const size_t n = model.nodes.size();
    // FIX-PERF-5: the working arrays are this thread's, reused call to call (this function was ~45 % of
    // all the DLL's allocations in play: four to ten vectors per posed figure per frame). Nothing it calls
    // comes back here, so one set per thread is enough.
    struct Scratch {
        std::vector<gta2::Vec3> t, s, t2, s2;
        std::vector<std::array<float, 4>> q, q2;
        std::vector<char> done;
    };
    static thread_local Scratch scratch;
    std::vector<gta2::Vec3>& t = scratch.t;
    std::vector<gta2::Vec3>& s = scratch.s;
    std::vector<std::array<float, 4>>& q = scratch.q;
    t.resize(n);
    s.resize(n);
    q.resize(n);
    for (size_t i = 0; i < n; ++i) {
        t[i] = model.nodes[i].translation;
        s[i] = model.nodes[i].scale;
        memcpy(q[i].data(), model.nodes[i].rotation, sizeof(float) * 4);
    }
    const bool blend = second && second->length > 0.0f && weight > 1e-3f;
    if (blend && weight >= 0.999f) {
        // The second clip alone, but over the first: a clip with channels for only
        // some joints (a legs-only layer, ACTIONS-3D-4's turn_step) must not leave
        // the rest in the bind pose (the arms of the T/A pose).
        SampleClip(model, animation, time, &t, &q, &s);
        SampleClip(model, second, secondTime, &t, &q, &s);
    } else {
        SampleClip(model, animation, time, &t, &q, &s);
        if (blend) {
            std::vector<gta2::Vec3>& t2 = scratch.t2;
            std::vector<gta2::Vec3>& s2 = scratch.s2;
            std::vector<std::array<float, 4>>& q2 = scratch.q2;
            t2 = t;
            s2 = s;
            q2 = q;
            SampleClip(model, second, secondTime, &t2, &q2, &s2);
            const float w = weight, v = 1.0f - weight;
            for (size_t i = 0; i < n; ++i) {
                t[i] = {t[i].x * v + t2[i].x * w, t[i].y * v + t2[i].y * w, t[i].z * v + t2[i].z * w};
                s[i] = {s[i].x * v + s2[i].x * w, s[i].y * v + s2[i].y * w, s[i].z * v + s2[i].z * w};
                const float* a = q[i].data();
                const float* b = q2[i].data();
                const float sign = (a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3]) < 0.0f ? -1.0f : 1.0f;
                float r[4];
                for (int k = 0; k < 4; ++k) r[k] = a[k] * v + b[k] * sign * w;
                const float len = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2] + r[3] * r[3]);
                if (len > 1e-6f) for (float& x : r) x /= len;
                memcpy(q[i].data(), r, sizeof(r));
            }
        }
    }
    if (g_layerModel == &model) {
        for (int k = 0; k < g_layerCount; ++k)
            if (g_layerClip[k] && g_layerClip[k]->length > 0.0f && g_layerWeight[k] > 1e-3f)
                BlendOver(model, g_layerClip[k], g_layerTime[k], g_layerWeight[k], t, q, s);
    }
    if (g_overlay && g_overlay->length > 0.0f && g_overlayWeight > 1e-3f) {
        // Written over a copy of the pose so far (a joint the overlay has no
        // channel for keeps it: an upper-body layer leaves the legs walking),
        // then blended in by its weight.
        std::vector<gta2::Vec3>& t3 = scratch.t2;   // the blend above is done with these
        std::vector<gta2::Vec3>& s3 = scratch.s2;
        std::vector<std::array<float, 4>>& q3 = scratch.q2;
        t3 = t;
        s3 = s;
        q3 = q;
        SampleClip(model, g_overlay, g_overlayTime, &t3, &q3, &s3);
        const float w = (std::min)(1.0f, g_overlayWeight), v = 1.0f - w;
        for (size_t i = 0; i < n; ++i) {
            t[i] = {t[i].x * v + t3[i].x * w, t[i].y * v + t3[i].y * w, t[i].z * v + t3[i].z * w};
            s[i] = {s[i].x * v + s3[i].x * w, s[i].y * v + s3[i].y * w, s[i].z * v + s3[i].z * w};
            const float* a = q[i].data();
            const float* b = q3[i].data();
            const float sign = (a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3]) < 0.0f ? -1.0f : 1.0f;
            float r[4];
            for (int k = 0; k < 4; ++k) r[k] = a[k] * v + b[k] * sign * w;
            const float len = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2] + r[3] * r[3]);
            if (len > 1e-6f) for (float& x : r) x /= len;
            memcpy(q[i].data(), r, sizeof(r));
        }
    }
    out->resize(n);
    // Parents come before children in glTF order in Kenney's kits; walk in
    // order and fall back to a second pass if not.
    std::vector<char>& done = scratch.done;
    done.assign(n, 0);
    for (int pass = 0; pass < 2; ++pass) {
        for (size_t i = 0; i < n; ++i) {
            if (done[i]) continue;
            const int p = model.nodes[i].parent;
            if (p >= 0 && p < static_cast<int>(n) && !done[p] && pass == 0) continue;
            const gta2::Mat4 local = Compose(t[i], q[i].data(), s[i]);
            (*out)[i] = (p >= 0 && p < static_cast<int>(n)) ? Multiply(local, (*out)[p]) : local;
            if (g_torsoTwist != 0.0f && model.nodes[i].name[0] == 'B' && strcmp(model.nodes[i].name, "Bip01 Spine1") == 0) {
                // Turned about the model's vertical through the joint; the
                // children (chest, arms, head) compose from it and turn with it.
                gta2::Mat4& M = (*out)[i];
                const float c = std::cos(g_torsoTwist), sn = std::sin(g_torsoTwist);
                const float px = M.m[3][0], pz = M.m[3][2];
                for (int r = 0; r < 4; ++r) {
                    const float x = M.m[r][0], z = M.m[r][2];
                    M.m[r][0] = x * c - z * sn;
                    M.m[r][2] = x * sn + z * c;
                }
                M.m[3][0] += px - (px * c - pz * sn);
                M.m[3][2] += pz - (px * sn + pz * c);
            }
            if ((g_hip[0] != 0.0f || g_hip[1] != 0.0f || g_hip[2] != 0.0f || g_hip[3] != 0.0f) && model.nodes[i].name[0] == 'B' &&
                strcmp(model.nodes[i].name, "Bip01 Pelvis") == 0) {
                // FIX-FIGURE-5: the hips turned about the vertical through the joint and shifted;
                // everything under them (spine, thighs) follows; feet are held by limb IK if asked.
                gta2::Mat4& M = (*out)[i];
                const float c = std::cos(g_hip[0]), sn = std::sin(g_hip[0]);
                const float px = M.m[3][0], pz = M.m[3][2];
                for (int r = 0; r < 4; ++r) {
                    const float x = M.m[r][0], z = M.m[r][2];
                    M.m[r][0] = x * c - z * sn;
                    M.m[r][2] = x * sn + z * c;
                }
                M.m[3][0] += px - (px * c - pz * sn) + g_hip[1];
                M.m[3][1] += g_hip[2];
                M.m[3][2] += pz - (px * sn + pz * c) + g_hip[3];
            }
            if (g_headTurn != 0.0f && model.nodes[i].name[0] == 'B') {
                if (strcmp(model.nodes[i].name, "Bip01 Neck") == 0) TurnAboutUp((*out)[i], 0.4f * g_headTurn);
                else if (strcmp(model.nodes[i].name, "Bip01 Head") == 0) TurnAboutUp((*out)[i], 0.6f * g_headTurn);
            }
            if (g_hideHead && model.nodes[i].name[0] == 'B' && strcmp(model.nodes[i].name, "Bip01 Head") == 0) {
                // FIX-COCKPIT-BODY: the head (and what hangs from it: hair, a hat) shrunk into its joint, for his
                // own figure seen from his eyes; the neck stays.
                gta2::Mat4& M = (*out)[i];
                for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) M.m[r][c] *= 0.02f;
            }
            done[i] = true;
        }
    }
    ApplyLimbIk(model, out);
    if (g_poseHook) g_poseHook(model, out, g_poseHookContext);
}

void NodeWorlds(const Model& model, const ModelAnimation* animation, float time, std::vector<gta2::Mat4>* out) {
    NodeWorldsBlend(model, animation, time, nullptr, 0.0f, 0.0f, out);
}

// The matrices a skin's joints apply this pose: inverse bind, then the joint's
// world (row vectors, so inverseBind * world).
void SkinMatrices(const Model& model, const ModelSkin& skin, const std::vector<gta2::Mat4>& worlds,
                  std::vector<gta2::Mat4>* out) {
    out->resize(skin.joints.size());
    for (size_t j = 0; j < skin.joints.size(); ++j) {
        const int node = skin.joints[j];
        if (node < 0 || node >= static_cast<int>(worlds.size())) { (*out)[j] = gta2::Identity(); continue; }
        (*out)[j] = Multiply(skin.inverseBind[j], worlds[node]);
    }
}

// Poses a skinned mesh on the CPU: every vertex blended by its four joints. Built for
// SSE2 under GCC (the rest of the DLL is plain i686 x87 code): the inner loop is the
// pedestrians' largest cost, 1.3 ms per new pose of a 13k-vertex avatar (PERF-2).
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((target("sse2"), optimize("O3")))
#endif
void SkinMesh(const ModelMesh& mesh, const std::vector<gta2::Mat4>& joints, std::vector<ModelVertex>* out) {
    out->resize(mesh.vertices.size());
    for (size_t i = 0; i < mesh.vertices.size(); ++i) {
        const ModelVertex& v = mesh.vertices[i];
        const ModelSkinWeight& w = mesh.weights[i];
        float px = 0, py = 0, pz = 0, nx = 0, ny = 0, nz = 0;
        for (int k = 0; k < 4; ++k) {
            const float wk = w.weight[k];
            if (wk <= 0.0f || w.joint[k] >= joints.size()) continue;
            const gta2::Mat4& m = joints[w.joint[k]];
            px += wk * (v.x * m.m[0][0] + v.y * m.m[1][0] + v.z * m.m[2][0] + m.m[3][0]);
            py += wk * (v.x * m.m[0][1] + v.y * m.m[1][1] + v.z * m.m[2][1] + m.m[3][1]);
            pz += wk * (v.x * m.m[0][2] + v.y * m.m[1][2] + v.z * m.m[2][2] + m.m[3][2]);
            nx += wk * (v.nx * m.m[0][0] + v.ny * m.m[1][0] + v.nz * m.m[2][0]);
            ny += wk * (v.nx * m.m[0][1] + v.ny * m.m[1][1] + v.nz * m.m[2][1]);
            nz += wk * (v.nx * m.m[0][2] + v.ny * m.m[1][2] + v.nz * m.m[2][2]);
        }
        const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
        if (len > 1e-6f) { nx /= len; ny /= len; nz /= len; }
        (*out)[i] = {px, py, pz, nx, ny, nz, v.u, v.v};
    }
}

void ComputeBounds(Model* model) {
    std::vector<gta2::Mat4> worlds;
    NodeWorlds(*model, nullptr, 0.0f, &worlds);
    for (size_t i = 0; i < model->nodes.size(); ++i) {
        const int mi = model->nodes[i].mesh;
        if (mi < 0 || mi >= static_cast<int>(model->meshes.size())) continue;
        const ModelMesh& mesh = model->meshes[mi];
        std::vector<ModelVertex> posed;
        if (mesh.skin >= 0) {
            std::vector<gta2::Mat4> joints;
            SkinMatrices(*model, model->skins[mesh.skin], worlds, &joints);
            SkinMesh(mesh, joints, &posed);
        }
        // A skinned mesh's vertices are in the skeleton's space, not its node's.
        const gta2::Mat4 w = mesh.skin >= 0 ? gta2::Identity() : worlds[i];
        for (const ModelVertex& v : (mesh.skin >= 0 ? posed : mesh.vertices)) {
            const float x = v.x * w.m[0][0] + v.y * w.m[1][0] + v.z * w.m[2][0] + w.m[3][0];
            const float y = v.x * w.m[0][1] + v.y * w.m[1][1] + v.z * w.m[2][1] + w.m[3][1];
            const float z = v.x * w.m[0][2] + v.y * w.m[1][2] + v.z * w.m[2][2] + w.m[3][2];
            model->boundsMin = {(std::min)(model->boundsMin.x, x), (std::min)(model->boundsMin.y, y), (std::min)(model->boundsMin.z, z)};
            model->boundsMax = {(std::max)(model->boundsMax.x, x), (std::max)(model->boundsMax.y, y), (std::max)(model->boundsMax.z, z)};
        }
    }
    // Which way is forward: the front wheels, if the nodes are named so.
    float front = 0.0f, back = 0.0f;
    int nf = 0, nb = 0;
    for (size_t i = 0; i < model->nodes.size(); ++i) {
        const char* name = model->nodes[i].name;
        if (strstr(name, "front")) { front += worlds[i].m[3][2]; ++nf; }
        if (strstr(name, "back") || strstr(name, "rear")) { back += worlds[i].m[3][2]; ++nb; }
    }
    if (nf && nb) model->forward = (front / nf) >= (back / nb) ? 1.0f : -1.0f;
}

// A manifest field, the cheap way: the file is small and written by our own
// importer, so the values are looked up by key without a JSON parser.
std::string Field(const std::string& text, const char* key) {
    const std::string k = std::string("\"") + key + "\"";
    size_t at = text.find(k);
    if (at == std::string::npos) return "";
    at = text.find(':', at);
    if (at == std::string::npos) return "";
    size_t start = text.find_first_not_of(" \t\n\r", at + 1);
    if (start == std::string::npos) return "";
    if (text[start] == '"') {
        const size_t end = text.find('"', start + 1);
        return end == std::string::npos ? "" : text.substr(start + 1, end - start - 1);
    }
    if (text[start] == '[') {
        const size_t end = text.find(']', start);
        return end == std::string::npos ? "" : text.substr(start, end - start + 1);
    }
    const size_t end = text.find_first_of(",}\n", start);
    return text.substr(start, end - start);
}

std::vector<std::string> Strings(const std::string& list) {
    std::vector<std::string> out;
    size_t at = 0;
    while ((at = list.find('"', at)) != std::string::npos) {
        const size_t end = list.find('"', at + 1);
        if (end == std::string::npos) break;
        out.push_back(list.substr(at + 1, end - at - 1));
        at = end + 1;
    }
    return out;
}

// A car model texture (the image-to-3D cars are named 0NN_...).
bool CarTextureName(const std::string& file) {
    return file.size() > 4 && isdigit(static_cast<unsigned char>(file[0])) && isdigit(static_cast<unsigned char>(file[1])) &&
           isdigit(static_cast<unsigned char>(file[2])) && file[3] == '_';
}

// VEHICLE-ART-2: the parametric car bodies (tools/vehicle_art2/carkit.py) name each texture
// after its surface: "_glass" is drawn blended over the rest (the body's glass meshes come last
// in the file), "_chrome" gets a tight bright highlight, rubber, seals, underbody and the cab's
// trim a dull one. Only car textures (a "NNN_" name); everything else draws as before.
enum CarSurface { kCarSurfDefault = 0, kCarSurfGlass, kCarSurfChrome, kCarSurfMatte };
int CarSurfaceFor(const std::string& file) {
    if (!CarTextureName(file)) return kCarSurfDefault;
    if (file.find("_glass") != std::string::npos) return kCarSurfGlass;
    if (file.find("_chrome") != std::string::npos) return kCarSurfChrome;
    if (file.find("_tyre") != std::string::npos || file.find("_seal") != std::string::npos ||
        file.find("_underbody") != std::string::npos || file.find("_interior") != std::string::npos ||
        file.find("_seat") != std::string::npos || file.find("_whitewall") != std::string::npos ||
        file.find("_rubber") != std::string::npos)
        return kCarSurfMatte;
    return kCarSurfDefault;
}

bool SoftPaintCaps(IDirect3DDevice9* device) {
    if (g_softPaintCaps < 0) {
        D3DCAPS9 caps = {};
        const bool ok = SUCCEEDED(device->GetDeviceCaps(&caps)) && (caps.PrimitiveMiscCaps & D3DPMISCCAPS_TSSARGTEMP) &&
                        (caps.TextureOpCaps & D3DTEXOPCAPS_LERP) && caps.MaxTextureBlendStages >= 3;
        g_softPaintCaps = ok ? 1 : 0;
        Log("models: soft car paint masks %s (setting %d, Remix %d, TEMP %d, LERP %d, stages %lu)",
            ok && g_softPaintSetting && !RemixApiAvailable() ? "on" : "off", g_softPaintSetting ? 1 : 0, RemixApiAvailable() ? 1 : 0,
            (caps.PrimitiveMiscCaps & D3DPMISCCAPS_TSSARGTEMP) ? 1 : 0, (caps.TextureOpCaps & D3DTEXOPCAPS_LERP) ? 1 : 0,
            static_cast<unsigned long>(caps.MaxTextureBlendStages));
    }
    return g_softPaintCaps == 1;
}

inline float SmoothStep(float a, float b, float x) {
    float t = (x - a) / (b - a);
    t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
    return t * t * (3.0f - 2.0f * t);
}

// Rewrites the alpha of a BGRA "_paint" picture (binary paint mask) as a soft coverage:
// the texels whose chromaticity is near the mask's own median paint chroma (or, for a
// coloured paint, lie along the same hue direction: its pale highlights and dark
// shadows) join it, weighted by brightness (chroma is noise in the near-black), and the
// result is blurred twice with a 3x3 box. tools/ prototype: docs/car-3d-pipeline.md.
void SoftenPaintMask(uint8_t* px, int w, int h) {
    const size_t n = static_cast<size_t>(w) * h;
    std::vector<float> cr, cg, cb, sat;
    cr.reserve(n / 4); cg.reserve(n / 4); cb.reserve(n / 4); sat.reserve(n / 4);
    for (size_t i = 0; i < n; ++i) {
        const uint8_t* p = px + i * 4;
        if (p[3] < 128) continue;
        const float b = p[0], g = p[1], r = p[2], s = r + g + b + 1.0f;
        const float mx = (std::max)(r, (std::max)(g, b)), mn = (std::min)(r, (std::min)(g, b));
        cr.push_back(r / s); cg.push_back(g / s); cb.push_back(b / s);
        sat.push_back((mx - mn) / (std::max)(mx, 1.0f));
    }
    if (cr.size() < 64) return;
    // FIX-CAR-TEX (pm70): a paint half made neutral by tools/car_paint_resplit.py (every lit paint
    // texel exactly grey, r == g == b) was already selected by the body's own hue; widening it by
    // chroma similarity to grey took every pale texel of the atlas (window glass, chrome, the plate,
    // white rims) into the tint: green glass with ragged island edges on the 040 Maurice. Such a mask
    // is only softened at its border (the blur below), never widened.
    size_t lit = 0, grey = 0;
    for (size_t i = 0; i < n; ++i) {
        const uint8_t* p = px + i * 4;
        if (p[3] < 128 || (p[0] < 16 && p[1] < 16 && p[2] < 16)) continue;
        ++lit;
        if (p[0] == p[1] && p[1] == p[2]) ++grey;
    }
    const bool neutralised = lit >= 64 && grey * 100 >= lit * 98;
    auto median = [](std::vector<float>& v) { std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end()); return v[v.size() / 2]; };
    const float ref[3] = {median(cr), median(cg), median(cb)};
    const bool coloured = median(sat) >= 0.2f;
    const float third = 1.0f / 3.0f;
    const float v[3] = {ref[0] - third, ref[1] - third, ref[2] - third};
    const float vv = (std::max)(1e-6f, v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    std::vector<float> m(n), t(n);
    for (size_t i = 0; i < n; ++i) {
        const uint8_t* p = px + i * 4;
        const float b = p[0], g = p[1], r = p[2], s = r + g + b + 1.0f;
        const float c[3] = {r / s, g / s, b / s};
        const float mx = (std::max)(r, (std::max)(g, b));
        const float d = std::fabs(c[0] - ref[0]) + std::fabs(c[1] - ref[1]) + std::fabs(c[2] - ref[2]);
        float wc = 1.0f - SmoothStep(0.06f, 0.14f, d);
        float wl;
        if (coloured) {
            const float k = ((c[0] - third) * v[0] + (c[1] - third) * v[1] + (c[2] - third) * v[2]) / vv;
            const float perp = std::fabs(c[0] - third - k * v[0]) + std::fabs(c[1] - third - k * v[1]) + std::fabs(c[2] - third - k * v[2]);
            wc = (std::max)(wc, SmoothStep(0.1f, 0.55f, k) * (1.0f - SmoothStep(0.03f, 0.07f, perp)));
            wl = SmoothStep(25.0f, 55.0f, mx);
        } else {
            wl = SmoothStep(55.0f, 105.0f, mx);
        }
        m[i] = (std::max)(p[3] >= 128 ? 1.0f : 0.0f, neutralised ? 0.0f : wc * wl);
    }
    for (int pass = 0; pass < 2; ++pass) {
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const size_t row = static_cast<size_t>(y) * w;
                t[row + x] = (m[row + (std::max)(0, x - 1)] + m[row + x] + m[row + (std::min)(w - 1, x + 1)]) * third;
            }
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                m[static_cast<size_t>(y) * w + x] = (t[static_cast<size_t>((std::max)(0, y - 1)) * w + x] + t[static_cast<size_t>(y) * w + x] +
                                                    t[static_cast<size_t>((std::min)(h - 1, y + 1)) * w + x]) * third;
    }
    for (size_t i = 0; i < n; ++i) px[i * 4 + 3] = static_cast<uint8_t>((std::min)(255.0f, m[i] * 255.0f + 0.5f));
}

std::set<std::string> g_charredPending;
void RefillCharredPending(IDirect3DDevice9* device);
double g_texNewMs = 0.0;
int g_texNew = 0;
bool g_modelGhost = false;   // FIX-PERF-VSWITCH: ModelsGhostDraws is drawing (no logs, no stats)
IDirect3DTexture9* BaseTextureForImpl(IDirect3DDevice9* device, const std::string& file);
IDirect3DTexture9* BaseTextureFor(IDirect3DDevice9* device, const std::string& file) {
    if (file.empty()) return nullptr;
    auto it = g_textures.find(file);
    if (it != g_textures.end()) {
        if (file[0] == 'w' && !g_charredPending.empty() && g_charredPending.count(file)) {
            RefillCharredPending(device);
            it = g_textures.find(file);
        }
        return it->second;
    }
    LARGE_INTEGER a, b;
    QueryPerformanceCounter(&a);
    IDirect3DTexture9* t = BaseTextureForImpl(device, file);
    QueryPerformanceCounter(&b);
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_texNewMs += 1000.0 * static_cast<double>(b.QuadPart - a.QuadPart) / static_cast<double>(f.QuadPart);
    ++g_texNew;
    return t;
}
// VEHICLE-ART-3: a wreck's charred copy of a car texture ("wreck|<file>", or "wreckp|<file>" for
// the rest half of a paint split, whose cut-out texels are taken from "<file>_paint.tga"; see
// car_bodies.cpp BuildWreck). The texel's own light and shade (panel lines, grille, the wheels)
// is kept as luminance over a burnt palette: soot, rust in blotches, grey ash on the flat tops
// the fire scoured; glass burnt out to black, chrome gone to a smoky grey, rubber kept. Opaque.
float CharNoise(float x, float y, uint32_t seed) {
    auto h = [seed](int i, int j) {
        uint32_t k = static_cast<uint32_t>(i) * 73856093u ^ static_cast<uint32_t>(j) * 19349663u ^ seed * 83492791u;
        k ^= k >> 13; k *= 0x5bd1e995u; k ^= k >> 15;
        return static_cast<float>(k & 0xFFFF) / 65535.0f;
    };
    const int i = static_cast<int>(std::floor(x)), j = static_cast<int>(std::floor(y));
    const float fx = x - i, fy = y - j;
    const float sx = fx * fx * (3.0f - 2.0f * fx), sy = fy * fy * (3.0f - 2.0f * fy);
    const float a = h(i, j) + (h(i + 1, j) - h(i, j)) * sx;
    const float b = h(i, j + 1) + (h(i + 1, j + 1) - h(i, j + 1)) * sx;
    return a + (b - a) * sy;
}
bool LockTexels(IDirect3DTexture9* t, D3DLOCKED_RECT* lr);   // FIX-PERF-5 (below)
void UnlockTexels(IDirect3DTexture9* t);
IDirect3DTexture9* BaseTextureFor(IDirect3DDevice9* device, const std::string& file);
// g_charredPending: the charred copies made before the body's glass mask was (refilled when it is).
// Fills `out` (created with the rest texture's size) from the source texels; false on a lock failure.
// `pending` is set when the glass mask of the texture is still being built.
bool FillCharred(IDirect3DDevice9* device, IDirect3DTexture9* out, const std::string& file, bool* pending, int* glassTexels) {
    const bool paired = file.compare(0, 7, "wreckp|") == 0;
    const std::string src = file.substr(paired ? 7 : 6);
    IDirect3DTexture9* rest = BaseTextureFor(device, src);
    IDirect3DTexture9* paint = paired ? BaseTextureFor(device, src.substr(0, src.size() - 4) + "_paint.tga") : nullptr;
    D3DSURFACE_DESC dr = {}, dp = {};
    if (!rest || FAILED(rest->GetLevelDesc(0, &dr)) || dr.Format != D3DFMT_A8R8G8B8) return false;
    if (paint && (FAILED(paint->GetLevelDesc(0, &dp)) || dp.Width != dr.Width || dp.Height != dr.Height || dp.Format != D3DFMT_A8R8G8B8)) paint = nullptr;
    auto has = [&src](const char* part) { return src.find(part) != std::string::npos; };
    const int kind = has("_glass") ? 1 : has("_chrome") ? 2 : (has("_tyre") || has("_rubber") || has("_whitewall") || has("_seal")) ? 3 : 0;
    // The windows baked into a generated body's texture: VEHICLE-GLASS's mask (255 = glass).
    std::vector<uint8_t> mask;
    int mr = 0;
    const int found = kind == 0 ? CarGlassMaskForTexture(src, &mask, &mr) : -1;
    *pending = found == 0;
    if (found != 1) mask.clear();
    const uint32_t seed = static_cast<uint32_t>(std::hash<std::string>{}(src) & 0xFFFFu);
    D3DLOCKED_RECT lr, lp, lo;
    const bool okR = LockTexels(rest, &lr);
    const bool okP = paint && LockTexels(paint, &lp);
    const bool okO = SUCCEEDED(out->LockRect(0, &lo, nullptr, 0));
    int glass = 0;
    if (okR && okO) {
        const int w = static_cast<int>(dr.Width), h = static_cast<int>(dr.Height);
        // The blotch field (about an eighth of the atlas a blotch) on a 128 grid, read bilinearly; the
        // shade by the texel's luminance from a table: a 1024 texture is charred in a few milliseconds.
        constexpr int kG = 128;
        static float field[kG + 1][kG + 1];
        static uint32_t fieldSeed = 0xFFFFFFFFu;
        if (fieldSeed != seed) {
            fieldSeed = seed;
            for (int j = 0; j <= kG; ++j)
                for (int i = 0; i <= kG; ++i) {
                    const float fx = i * (8.0f / kG), fy = j * (8.0f / kG);
                    field[j][i] = 0.62f * CharNoise(fx, fy, seed) + 0.28f * CharNoise(fx * 2.7f + 5.1f, fy * 2.7f + 1.3f, seed + 7) +
                                  0.10f * CharNoise(fx * 9.0f + 2.2f, fy * 9.0f + 8.4f, seed + 13);
                }
        }
        float shadeLut[256];
        for (int i = 0; i < 256; ++i) shadeLut[i] = (std::min)(1.3f, 0.50f + 0.95f * std::sqrt(i / 255.0f));
        const float gx = static_cast<float>(kG) / w, gy = static_cast<float>(kG) / h;
        for (int y = 0; y < h; ++y) {
            const uint32_t* r = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(lr.pBits) + y * lr.Pitch);
            const uint32_t* p = okP ? reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(lp.pBits) + y * lp.Pitch) : nullptr;
            uint32_t* o = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(lo.pBits) + y * lo.Pitch);
            const int my = mr ? (std::min)(mr - 1, y * mr / h) : 0;
            for (int x = 0; x < w; ++x) {
                uint32_t c = r[x];
                if (p && (c >> 24) < 128 && (p[x] >> 24) >= 8) c = p[x];
                const float cr = ((c >> 16) & 255) / 255.0f, cg = ((c >> 8) & 255) / 255.0f, cb = (c & 255) / 255.0f;
                const float lum = 0.30f * cr + 0.59f * cg + 0.11f * cb;
                const bool burntGlass = kind == 1 || (!mask.empty() && mask[static_cast<size_t>(my) * mr + (std::min)(mr - 1, x * mr / w)] >= 128);
                float out3[3];
                if (burntGlass) {
                    // The window gone: the dark of the burnt cabin behind it.
                    ++glass;
                    for (int k = 0; k < 3; ++k) out3[k] = (k == 0 ? 0.040f : k == 1 ? 0.034f : 0.030f) + 0.03f * lum;
                } else if (kind == 3) {
                    for (int k = 0; k < 3; ++k) out3[k] = (std::min)(0.15f, 0.045f + 0.30f * lum);
                } else {
                    const float px = x * gx, py = y * gy;
                    const int ix = (std::min)(kG - 1, static_cast<int>(px)), iy = (std::min)(kG - 1, static_cast<int>(py));
                    const float tx = px - ix, ty = py - iy;
                    const float n0 = field[iy][ix] + (field[iy][ix + 1] - field[iy][ix]) * tx;
                    const float n1 = field[iy + 1][ix] + (field[iy + 1][ix + 1] - field[iy + 1][ix]) * tx;
                    const float n = n0 + (n1 - n0) * ty;
                    // Rust where the paint burnt off (the blotches' peaks), grey ash in their troughs, soot elsewhere.
                    // Albedo from the wreck sprites (072-081: mean 32,25,20, highlights 60,48,35, an umber rust).
                    const float rust = kind == 2 ? 0.0f : (std::max)(0.0f, (std::min)(1.0f, (n - 0.56f) / 0.18f));
                    const float ash = (std::max)(0.0f, (std::min)(1.0f, (0.32f - n) / 0.12f)) * 0.40f;
                    // soot 22,19,17 -> rust 64,40,21; ash 54,52,49; chrome smoke 52,50,47
                    const float soot[3] = {0.086f, 0.075f, 0.067f}, rustC[3] = {0.25f, 0.155f, 0.082f}, ashC[3] = {0.21f, 0.205f, 0.19f},
                                smoke[3] = {0.205f, 0.195f, 0.185f};
                    // The texture's own shading kept: dark seams, lit edges (a near-black tyre stays black).
                    const float shade = shadeLut[(std::min)(255, static_cast<int>(lum * 255.0f + 0.5f))];
                    for (int k = 0; k < 3; ++k) {
                        float base = kind == 2 ? smoke[k] : soot[k] + (rustC[k] - soot[k]) * rust;
                        base += (ashC[k] - base) * ash;
                        out3[k] = base * shade;
                    }
                }
                const uint32_t R = static_cast<uint32_t>((std::min)(255.0f, out3[0] * 255.0f + 0.5f));
                const uint32_t G = static_cast<uint32_t>((std::min)(255.0f, out3[1] * 255.0f + 0.5f));
                const uint32_t B = static_cast<uint32_t>((std::min)(255.0f, out3[2] * 255.0f + 0.5f));
                o[x] = 0xFF000000u | (R << 16) | (G << 8) | B;
            }
        }
    }
    if (okO) out->UnlockRect(0);
    if (okP) UnlockTexels(paint);
    if (okR) UnlockTexels(rest);
    if (glassTexels) *glassTexels = glass;
    static int logged = 0;
    if (okR && okO && logged++ < 60)
        Log("models: charred wreck copy of %s%s (%ux%u, %s, %d glass texels%s)", src.c_str(), okP ? " + its paint" : "", dr.Width, dr.Height,
            kind == 1 ? "glass" : kind == 2 ? "chrome" : kind == 3 ? "rubber" : "body", glass, *pending ? ", glass mask pending" : "");
    return okR && okO;
}
IDirect3DTexture9* CharredTexture(IDirect3DDevice9* device, const std::string& file) {
    const bool paired = file.compare(0, 7, "wreckp|") == 0;
    IDirect3DTexture9* rest = BaseTextureFor(device, file.substr(paired ? 7 : 6));
    D3DSURFACE_DESC dr = {};
    if (!rest || FAILED(rest->GetLevelDesc(0, &dr)) || dr.Format != D3DFMT_A8R8G8B8) return nullptr;
    IDirect3DTexture9* out = nullptr;
    if (FAILED(device->CreateTexture(dr.Width, dr.Height, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &out, nullptr))) return nullptr;
    bool pending = false;
    if (!FillCharred(device, out, file, &pending, nullptr)) { out->Release(); return nullptr; }
    if (pending) g_charredPending.insert(file);
    g_textureBytes += static_cast<size_t>(dr.Width) * dr.Height * 4;
    return out;
}
// Once a second at most: the charred copies made before their glass mask, refilled when it is in.
void RefillCharredPending(IDirect3DDevice9* device) {
    static DWORD last = 0;
    if (g_charredPending.empty() || GetTickCount() - last < 1000) return;
    last = GetTickCount();
    for (auto it = g_charredPending.begin(); it != g_charredPending.end();) {
        auto t = g_textures.find(*it);
        bool pending = false;
        if (t == g_textures.end() || !t->second || !FillCharred(device, t->second, *it, &pending, nullptr) || !pending) it = g_charredPending.erase(it);
        else ++it;
    }
}

// FIX-WORLD-12 qav2: the sign plates (sign_stop, sign_oneway, the bus shelter's BUS plate) carry
// 256 px faces drawn a few dozen pixels across from the pavement; with the single level every model
// texture has, the linear sampler skipped 6-8 texels per pixel and the plate read as blocks with a
// smeared word. These plate textures get a full mip chain (box filter, alpha-weighted colour) and
// ModelDrawBlend samples them with a linear mip filter. Plain renderer only (Remix filters its own
// way and keys on the texture as it is). GTA2DX9_PROP_MIPS=0: one level as before (A/B).
bool PlateMipsWanted(const std::string& file) {
    static int on = -1;
    if (on < 0) { char v[8] = {}; on = (GetEnvironmentVariableA("GTA2DX9_PROP_MIPS", v, sizeof v) && v[0] == '0') ? 0 : 1; }
    if (!on || RemixApiAvailable()) return false;
    static const char* const kPrefixes[] = {"sign_", "bus_shelter", "pickup_health"};
    for (const char* p : kPrefixes) if (file.compare(0, strlen(p), p) == 0) return true;
    return false;
}

void FillMipChain(IDirect3DTexture9* texture, int w, int h) {
    const DWORD levels = texture->GetLevelCount();
    for (DWORD l = 1; l < levels; ++l) {
        const int pw = (std::max)(1, w >> (l - 1)), ph = (std::max)(1, h >> (l - 1));
        const int cw = (std::max)(1, w >> l), chh = (std::max)(1, h >> l);
        D3DLOCKED_RECT src, dst;
        if (FAILED(texture->LockRect(l - 1, &src, nullptr, D3DLOCK_READONLY))) return;
        if (FAILED(texture->LockRect(l, &dst, nullptr, 0))) { texture->UnlockRect(l - 1); return; }
        for (int y = 0; y < chh; ++y) {
            uint8_t* out = static_cast<uint8_t*>(dst.pBits) + y * dst.Pitch;
            for (int x = 0; x < cw; ++x) {
                float c[3] = {0, 0, 0}, a = 0, csum[3] = {0, 0, 0};
                int n = 0;
                for (int dy = 0; dy < 2; ++dy) for (int dx = 0; dx < 2; ++dx) {
                    const int sx = (std::min)(pw - 1, x * 2 + dx), sy = (std::min)(ph - 1, y * 2 + dy);
                    const uint8_t* t = static_cast<const uint8_t*>(src.pBits) + sy * src.Pitch + sx * 4;
                    const float ta = t[3] / 255.0f;
                    for (int k = 0; k < 3; ++k) { c[k] += t[k] * ta; csum[k] += t[k]; }
                    a += ta; ++n;
                }
                for (int k = 0; k < 3; ++k) out[x * 4 + k] = static_cast<uint8_t>((a > 1e-4f ? c[k] / a : csum[k] / n) + 0.5f);
                out[x * 4 + 3] = static_cast<uint8_t>(a / n * 255.0f + 0.5f);
            }
        }
        texture->UnlockRect(l);
        texture->UnlockRect(l - 1);
    }
}

// FIX-PERF-5: a model texture read from its file lives on the GPU only. In D3DPOOL_MANAGED both wined3d
// and the RTX Remix bridge client keep a CPU copy of every texture inside the 32-bit process (measured:
// the address space's private commit grows by the textures' size, ~500 MB, while the DLL's heap stays
// flat). Such a texture is now made in D3DPOOL_DEFAULT from a SYSTEMMEM staging copy (UpdateTexture),
// and the staging copy is released. The texels are the same (the same Remix hash); the device is never
// Reset (docs/stability.md), so nothing has to be re-uploaded. Reading such a texture back
// (LockTexels) reads its file again. A softened car paint mask stays MANAGED (its texels are not the file's).
// [renderer] model_textures_gpu_only=0 (or GTA2DX9_TEX_GPU_ONLY=0): every model texture MANAGED as before.
bool g_texGpuOnly = true;
std::map<IDirect3DTexture9*, std::string> g_texFile;              // GPU-only textures: their file
std::map<IDirect3DTexture9*, std::vector<uint8_t>> g_texReads;    // texels of a GPU-only texture being read
size_t g_texGpuOnlyBytes = 0;
int g_texGpuOnlyFailures = 0;

// Level 0 of a model texture for reading, as LockRect(0, lr, nullptr, D3DLOCK_READONLY) would give it.
bool LockTexels(IDirect3DTexture9* t, D3DLOCKED_RECT* lr) {
    if (!t) return false;
    auto f = g_texFile.find(t);
    if (f == g_texFile.end()) return SUCCEEDED(t->LockRect(0, lr, nullptr, D3DLOCK_READONLY));
    std::vector<uint8_t> tga;
    D3DSURFACE_DESC d;
    if (FAILED(t->GetLevelDesc(0, &d)) || !ReadAll(g_folder + "\\" + f->second, &tga) || tga.size() <= 18 || tga[2] != 2 || tga[16] != 32) return false;
    const int w = tga[12] | (tga[13] << 8), h = tga[14] | (tga[15] << 8);
    if (w != static_cast<int>(d.Width) || h != static_cast<int>(d.Height) || tga.size() < 18u + static_cast<size_t>(w) * h * 4) return false;
    const bool topDown = (tga[17] & 0x20) != 0;
    std::vector<uint8_t>& px = g_texReads[t];
    px.resize(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y) {
        const int src = topDown ? y : (h - 1 - y);
        memcpy(&px[static_cast<size_t>(y) * w * 4], &tga[18 + static_cast<size_t>(src) * w * 4], static_cast<size_t>(w) * 4);
    }
    lr->pBits = px.data();
    lr->Pitch = w * 4;
    return true;
}
void UnlockTexels(IDirect3DTexture9* t) {
    auto it = g_texReads.find(t);
    if (it != g_texReads.end()) { g_texReads.erase(it); return; }
    if (t) t->UnlockRect(0);
}

// VEHICLE-ART-26: the door card of a swung door's inside (car_bodies.cpp DoorInside), one picture for every body: u
// along the door from the hinge (0) to the latch (0.94), v from the belt (0) down to the sill (1); u past 0.96 is the
// seal grey of the door's edges. A neutral warm-grey vinyl that sits with any paint: kick plate, a panel with an inset
// border and two pleats, a window crank, an armrest with its lit top and shadow, a chrome pull at the latch end, a
// capping under the belt. Opaque, 256 x 256.
IDirect3DTexture9* DoorCardTexture(IDirect3DDevice9* device) {
    constexpr int kS = 256;
    IDirect3DTexture9* t = nullptr;
    if (FAILED(device->CreateTexture(kS, kS, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &t, nullptr))) return nullptr;
    D3DLOCKED_RECT lr;
    if (FAILED(t->LockRect(0, &lr, nullptr, 0))) { t->Release(); return nullptr; }
    for (int y = 0; y < kS; ++y) {
        uint32_t* row = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(lr.pBits) + y * lr.Pitch);
        const float v = 1.0f - (y + 0.5f) / kS;   // 0 at the sill, 1 at the belt
        for (int x = 0; x < kS; ++x) {
            const float u = (x + 0.5f) / kS / 0.94f;   // 0 hinge .. 1 latch
            const float grain = 0.035f * (CharNoise(x * 0.35f, y * 0.35f, 91) - 0.5f) + 0.02f * (CharNoise(x * 1.7f, y * 1.7f, 17) - 0.5f);
            float r = 0.0f, g = 0.0f, b = 0.0f;
            auto set = [&](float rr, float gg, float bb) { r = rr; g = gg; b = bb; };
            if (u > 1.045f) set(0.47f, 0.44f, 0.40f);                                            // a shell's upper door, inside
            else if (u > 1.02f) set(0.42f, 0.41f, 0.40f);                                              // the edges' seal
            else if (v < 0.11f) set(0.27f, 0.26f, 0.25f);                                         // kick plate
            else if (v < 0.125f) set(0.46f, 0.44f, 0.41f);                                         // its lit top edge
            else if (v > 0.90f) set(v > 0.975f ? 0.16f : 0.36f, v > 0.975f ? 0.16f : 0.34f, v > 0.975f ? 0.165f : 0.31f);   // capping, belt seal
            else if (v > 0.66f && v < 0.78f && u > 0.10f && u < 0.90f) {                           // armrest
                const float k = (v - 0.66f) / 0.12f;
                const float lit = k > 0.82f ? 0.62f : k < 0.18f ? 0.26f : 0.50f + 0.06f * k;
                set(lit, lit * 0.93f, lit * 0.85f);
            } else {                                                                               // vinyl panel
                float base = 0.45f;
                const float bu = (std::min)(u - 0.04f, 0.96f - u), bv = (std::min)(v - 0.16f, 0.62f - v);
                if (v < 0.64f && std::fabs((std::min)(bu, bv)) < 0.010f) base = 0.33f;            // the inset border
                if (v > 0.16f && v < 0.62f && (std::fabs(v - 0.31f) < 0.006f || std::fabs(v - 0.46f) < 0.006f)) base = 0.38f;   // pleats
                set(base, base * 0.92f, base * 0.84f);
            }
            // the pull handle at the latch end, over the armrest; the window crank by the hinge
            const float hu = (u - 0.83f) / 0.07f, hv = (v - 0.84f) / 0.025f;
            if (hu * hu + hv * hv < 1.0f) { const float c = 0.55f + 0.20f * (1.0f - hv * hv); set(c, c, c * 1.02f); }
            else if (hu * hu + hv * hv < 1.6f) set(0.10f, 0.10f, 0.10f);
            const float cu = (u - 0.30f) / 0.035f, cv = (v - 0.55f) / 0.055f;
            if (cu * cu + cv * cv < 1.0f) { const float c = 0.50f + 0.18f * cu; set(c, c, c); }
            else if (v > 0.55f && v < 0.60f && std::fabs(u - 0.30f - (v - 0.55f) * 1.6f) < 0.008f) set(0.55f, 0.55f, 0.56f);
            r += grain; g += grain; b += grain;
            const uint32_t R = static_cast<uint32_t>((std::max)(0.0f, (std::min)(1.0f, r)) * 255.0f + 0.5f);
            const uint32_t G = static_cast<uint32_t>((std::max)(0.0f, (std::min)(1.0f, g)) * 255.0f + 0.5f);
            const uint32_t B = static_cast<uint32_t>((std::max)(0.0f, (std::min)(1.0f, b)) * 255.0f + 0.5f);
            row[x] = 0xFF000000u | (R << 16) | (G << 8) | B;
        }
    }
    t->UnlockRect(0);
    g_textureBytes += static_cast<size_t>(kS) * kS * 4;
    Log("models: door card texture made (VEHICLE-ART-26)");
    return t;
}
IDirect3DTexture9* BaseTextureForImpl(IDirect3DDevice9* device, const std::string& file) {
    if (file == "doortrim|card") {
        IDirect3DTexture9* card = DoorCardTexture(device);
        g_textures[file] = card;
        return card;
    }
    if (file.compare(0, 6, "wreck|") == 0 || file.compare(0, 7, "wreckp|") == 0) {
        IDirect3DTexture9* charred = CharredTexture(device, file);
        if (!charred) Log("models: no charred copy of %s", file.c_str());
        g_textures[file] = charred;
        return charred;
    }
    IDirect3DTexture9* texture = nullptr;
    std::vector<uint8_t> tga;
    bool softened = false;
    if (!TakePrefetched(file, &tga, &softened)) { tga.clear(); softened = false; }
    const bool softWanted = g_softPaintSetting && !RemixApiAvailable() && file.size() > 10 &&
                            file.compare(file.size() - 10, 10, "_paint.tga") == 0 && CarTextureName(file) && SoftPaintCaps(device);
    if (softened && !softWanted) { tga.clear(); softened = false; }   // the reader's guess no longer holds: the file as it is
    if ((!tga.empty() || ReadAll(g_folder + "\\" + file, &tga)) && tga.size() > 18 && tga[2] == 2 && tga[16] == 32) {
        const int w = tga[12] | (tga[13] << 8), h = tga[14] | (tga[15] << 8);
        const bool topDown = (tga[17] & 0x20) != 0;
        if (w > 0 && h > 0 && tga.size() >= 18u + static_cast<size_t>(w) * h * 4 && softWanted) {
            if (!softened) SoftenPaintMask(&tga[18], w, h);
            g_softPaintTex.insert(file);
        }
        const bool mips = PlateMipsWanted(file);
        const bool sized = w > 0 && h > 0 && tga.size() >= 18u + static_cast<size_t>(w) * h * 4;
        const bool gpuOnly = sized && g_texGpuOnly && !g_softPaintTex.count(file);
        IDirect3DTexture9* staging = nullptr;   // FIX-PERF-5: the SYSTEMMEM copy a GPU-only texture is filled from
        if (gpuOnly && SUCCEEDED(device->CreateTexture(w, h, mips ? 0 : 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &staging, nullptr)) &&
            FAILED(device->CreateTexture(w, h, mips ? 0 : 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &texture, nullptr))) {
            texture = nullptr;
        }
        if (gpuOnly && (!staging || !texture)) {
            if (staging) { staging->Release(); staging = nullptr; }
            if (texture) { texture->Release(); texture = nullptr; }
            if (g_texGpuOnlyFailures++ < 3) Log("models: texture %s: no GPU-only texture, a managed one", file.c_str());
        }
        IDirect3DTexture9* fill = staging;
        if (sized && !staging && SUCCEEDED(device->CreateTexture(w, h, mips ? 0 : 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &texture, nullptr)))
            fill = texture;
        if (fill) {
            g_textureBytes += static_cast<size_t>(w) * h * 4;
            FrameLogNote(kFcModelTexture);
            D3DLOCKED_RECT lr;
            bool filled = false;
            if (SUCCEEDED(fill->LockRect(0, &lr, nullptr, 0))) {
                for (int y = 0; y < h; ++y) {
                    const int src = topDown ? y : (h - 1 - y);
                    memcpy(static_cast<uint8_t*>(lr.pBits) + y * lr.Pitch, &tga[18 + static_cast<size_t>(src) * w * 4], w * 4);
                }
                fill->UnlockRect(0);
                if (mips) FillMipChain(fill, w, h);
                filled = true;
            }
            if (staging) {
                if (filled && SUCCEEDED(device->UpdateTexture(staging, texture))) {
                    g_texFile[texture] = file;
                    g_texGpuOnlyBytes += static_cast<size_t>(w) * h * 4;
                } else {
                    texture->Release();
                    texture = nullptr;
                }
                staging->Release();
            }
        }
    }
    if (!texture) Log("models: texture %s could not be read", file.c_str());
    g_textures[file] = texture;
    return texture;
}

// REMIX-3D-QUALITY: the player's own figure in first person under Remix.
//
// From his own eyes he is not drawn (fpHideOwnBody), so under Remix he cast no
// shadow and had no reflection, where in the classic view his sprite does. Remix
// has the mechanism: an instance whose texture is in rtx.playerModelTextures gets
// the player-model ray mask - not seen by primary rays (rtx.playerModel.
// enableInPrimarySpace, off by default) but in shadows (enablePrimaryShadows, on).
// His avatar is also many civilians' avatar, so tagging its textures would hide
// them too: while the flag below is on, every model texture is swapped for a copy
// that differs in one bit of the first texel (invisible, but another hash), and
// the copies' hashes are what is tagged. The hash is Remix's own: XXH3_64bits of
// mip 0's bytes (dxvk-remix d3d9_common_texture.cpp), packed rows as uploaded.
bool g_playerTextures = false;
std::map<std::string, IDirect3DTexture9*> g_playerCopies;
std::vector<uint64_t> g_playerHashes;

void PushPlayerHashes() {
    std::string list;
    char one[24];
    for (uint64_t h : g_playerHashes) {
        snprintf(one, sizeof(one), "0x%016llX", static_cast<unsigned long long>(h));
        if (!list.empty()) list += ", ";
        list += one;
    }
    const bool ok = RemixSetConfig("rtx.playerModelTextures", list.c_str());
    Log("remix: own figure: %zu player-model texture%s tagged (%s), last %s", g_playerHashes.size(),
        g_playerHashes.size() == 1 ? "" : "s", ok ? "taken" : "REFUSED", one);
}

IDirect3DTexture9* PlayerCopyFor(IDirect3DDevice9* device, const std::string& file, IDirect3DTexture9* base) {
    auto it = g_playerCopies.find(file);
    if (it != g_playerCopies.end()) return it->second;
    IDirect3DTexture9* copy = nullptr;
    D3DSURFACE_DESC desc;
    if (base && SUCCEEDED(base->GetLevelDesc(0, &desc)) && desc.Format == D3DFMT_A8R8G8B8 &&
        SUCCEEDED(device->CreateTexture(desc.Width, desc.Height, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &copy, nullptr))) {
        const size_t row = static_cast<size_t>(desc.Width) * 4;
        std::vector<uint8_t> pixels(row * desc.Height);
        D3DLOCKED_RECT src, dst;
        bool done = false;
        if (LockTexels(base, &src)) {
            for (UINT y = 0; y < desc.Height; ++y)
                memcpy(&pixels[y * row], static_cast<const uint8_t*>(src.pBits) + y * src.Pitch, row);
            UnlockTexels(base);
            pixels[0] ^= 1u;   // blue's lowest bit of the first texel
            if (SUCCEEDED(copy->LockRect(0, &dst, nullptr, 0))) {
                for (UINT y = 0; y < desc.Height; ++y)
                    memcpy(static_cast<uint8_t*>(dst.pBits) + y * dst.Pitch, &pixels[y * row], row);
                copy->UnlockRect(0);
                done = true;
            }
        }
        if (done) {
            g_playerHashes.push_back(XXH3_64bits(pixels.data(), pixels.size()));
            {
                // Other ways the runtime could key this texture, logged for a QA check that tries
                // each under rtx.hideInstanceTextures (REMIX-3D-QUALITY, r3dq_7): XXH64, rows
                // bottom-up, red and blue swapped, and the empty texture (hashed before the fill).
                std::vector<uint8_t> alt(pixels.size());
                for (UINT y = 0; y < desc.Height; ++y) memcpy(&alt[y * row], &pixels[(desc.Height - 1 - y) * row], row);
                const uint64_t flipped = XXH3_64bits(alt.data(), alt.size());
                for (size_t k = 0; k + 3 < pixels.size(); k += 4) {
                    alt[k] = pixels[k + 2]; alt[k + 1] = pixels[k + 1]; alt[k + 2] = pixels[k]; alt[k + 3] = pixels[k + 3];
                }
                const uint64_t swapped = XXH3_64bits(alt.data(), alt.size());
                std::fill(alt.begin(), alt.end(), 0);
                const uint64_t empty = XXH3_64bits(alt.data(), alt.size());
                Log("remix: own figure hash candidates %s %ux%u: xxh3 0x%016llX xxh64 0x%016llX flipped 0x%016llX swapped 0x%016llX empty 0x%016llX",
                    file.c_str(), desc.Width, desc.Height, static_cast<unsigned long long>(g_playerHashes.back()),
                    static_cast<unsigned long long>(XXH64(pixels.data(), pixels.size(), 0)), static_cast<unsigned long long>(flipped),
                    static_cast<unsigned long long>(swapped), static_cast<unsigned long long>(empty));
            }
            PushPlayerHashes();
        } else {
            copy->Release();
            copy = nullptr;
        }
    }
    if (!copy) Log("remix: own figure: no player copy of %s (drawn with the shared texture)", file.c_str());
    g_playerCopies[file] = copy ? copy : base;
    if (copy) g_textureBytes += static_cast<size_t>(desc.Width) * desc.Height * 4;
    return g_playerCopies[file];
}

std::vector<std::pair<std::string, std::string>> g_headSwapPending;   // (body, combo) as loaded (names: the deque grows)
std::map<std::string, std::vector<const Model*>> g_headSwaps;

const std::string* g_swapFrom = nullptr;   // PEDS-FACES: this figure's texture swaps (ModelSetTextureSwaps)
const std::string* g_swapTo = nullptr;
int g_swapN = 0;

IDirect3DTexture9* TextureFor(IDirect3DDevice9* device, const std::string& fileIn) {
    const std::string* swapped = nullptr;
    for (int i = 0; i < g_swapN; ++i) if (g_swapFrom[i] == fileIn) { swapped = &g_swapTo[i]; break; }
    const std::string& file = swapped ? *swapped : fileIn;
    IDirect3DTexture9* base = BaseTextureFor(device, file);
    if (!g_playerTextures || !base) return base;
    return PlayerCopyFor(device, file, base);
}

}  // namespace

const Model::Loco* Model::LocoFor(const char* name) const {
    for (const Loco& l : loco) if (l.name == name) return &l;
    return nullptr;
}

float Model::Loco::PhaseAt(float t) const {
    if (phase.empty()) return 0.0f;
    const float x = (std::max)(0.0f, t * 15.0f);
    const size_t i = (std::min)(static_cast<size_t>(x), phase.size() - 1);
    const size_t j = (std::min)(i + 1, phase.size() - 1);
    const float f = (std::min)(1.0f, x - static_cast<float>(i));
    float a = phase[i], b = phase[j];
    if (b - a > 0.5f) b -= 1.0f;
    if (a - b > 0.5f) b += 1.0f;
    float p = a + (b - a) * f;
    return p - std::floor(p);
}

float Model::Loco::TimeAtDist(float d) const {
    for (size_t i = 1; i < dist.size(); ++i) {
        if (dist[i] >= d) {
            const float span = dist[i] - dist[i - 1];
            const float f = span > 1e-6f ? (d - dist[i - 1]) / span : 1.0f;
            return (static_cast<float>(i - 1) + (std::max)(0.0f, (std::min)(1.0f, f))) / 15.0f;
        }
    }
    return Length();
}

const ModelAnimation* Model::Animation(const char* name) const {
    const std::vector<ModelAnimation>& list = animOwner >= 0 && static_cast<size_t>(animOwner) < g_models.size() ? g_models[animOwner].animations : animations;
    for (const ModelAnimation& a : list) if (a.name == name) return &a;
    return nullptr;
}

void StartTexturePrefetch();
void MergeProps();

namespace {
int g_carSmooth = 1;
float g_carCreaseCos = 0.5f;
bool IsCarModelName(const std::string& n) {
    return n.size() > 4 && isdigit(static_cast<unsigned char>(n[0])) && isdigit(static_cast<unsigned char>(n[1])) &&
           isdigit(static_cast<unsigned char>(n[2])) && n[3] == '_';
}
// Angle-weighted face normals summed over every face at the same point (the UV seams split the
// image-to-3D bodies' vertices, ~80 % of them, each copy with its chart's own normal: 33 degrees
// apart at the median on 050), skipping faces past the crease from the corner's own face.
int SmoothCarNormals(ModelMesh& mesh) {
    const size_t nv = mesh.vertices.size(), nf = mesh.indices.size() / 3;
    if (nv < 3 || nf < 1 || mesh.skin >= 0) return 0;
    std::unordered_map<uint64_t, uint32_t> groupOf;
    std::vector<uint32_t> group(nv);
    for (size_t i = 0; i < nv; ++i) {
        const ModelVertex& v = mesh.vertices[i];
        auto q = [](float f) { return static_cast<uint64_t>(static_cast<int64_t>(std::lround(f * 20000.0f)) & 0x1FFFFF); };
        const uint64_t key = q(v.x) | (q(v.y) << 21) | (q(v.z) << 42);
        auto it = groupOf.emplace(key, static_cast<uint32_t>(groupOf.size())).first;
        group[i] = it->second;
    }
    std::vector<float> fn(nf * 3), fa(nf * 3);
    std::vector<std::vector<uint32_t>> facesAt(groupOf.size());
    for (size_t f = 0; f < nf; ++f) {
        const ModelVertex* p[3] = {&mesh.vertices[mesh.indices[f * 3]], &mesh.vertices[mesh.indices[f * 3 + 1]], &mesh.vertices[mesh.indices[f * 3 + 2]]};
        const float e1[3] = {p[1]->x - p[0]->x, p[1]->y - p[0]->y, p[1]->z - p[0]->z};
        const float e2[3] = {p[2]->x - p[0]->x, p[2]->y - p[0]->y, p[2]->z - p[0]->z};
        float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
        const float l = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (l < 1e-14f) { fn[f * 3] = fn[f * 3 + 1] = fn[f * 3 + 2] = 0.0f; continue; }
        // Keep the mesh's own facing (its stored normals), whatever the winding.
        float on[3] = {0, 0, 0};
        for (int c = 0; c < 3; ++c) { on[0] += p[c]->nx; on[1] += p[c]->ny; on[2] += p[c]->nz; }
        const float s = (n[0] * on[0] + n[1] * on[1] + n[2] * on[2]) < 0.0f ? -1.0f / l : 1.0f / l;
        for (int k = 0; k < 3; ++k) fn[f * 3 + k] = n[k] * s;
        for (int c = 0; c < 3; ++c) {
            const ModelVertex* a = p[c]; const ModelVertex* b = p[(c + 1) % 3]; const ModelVertex* d = p[(c + 2) % 3];
            float u[3] = {b->x - a->x, b->y - a->y, b->z - a->z}, w[3] = {d->x - a->x, d->y - a->y, d->z - a->z};
            const float lu = std::sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]), lw = std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
            const float cs = lu > 0 && lw > 0 ? (u[0] * w[0] + u[1] * w[1] + u[2] * w[2]) / (lu * lw) : 1.0f;
            fa[f * 3 + c] = std::acos((std::max)(-1.0f, (std::min)(1.0f, cs)));
            facesAt[group[mesh.indices[f * 3 + c]]].push_back(static_cast<uint32_t>(f * 3 + c));
        }
    }
    std::vector<float> acc(nv * 3, 0.0f);
    for (size_t f = 0; f < nf; ++f) {
        const float* n0 = &fn[f * 3];
        if (n0[0] == 0 && n0[1] == 0 && n0[2] == 0) continue;
        for (int c = 0; c < 3; ++c) {
            const uint32_t vi = mesh.indices[f * 3 + c];
            float sum[3] = {0, 0, 0};
            for (uint32_t corner : facesAt[group[vi]]) {
                const float* n1 = &fn[(corner / 3) * 3];
                if (n0[0] * n1[0] + n0[1] * n1[1] + n0[2] * n1[2] < g_carCreaseCos) continue;
                for (int k = 0; k < 3; ++k) sum[k] += n1[k] * fa[corner];
            }
            const float l = std::sqrt(sum[0] * sum[0] + sum[1] * sum[1] + sum[2] * sum[2]);
            if (l < 1e-12f) continue;
            // The corner's normal, weighted by the corner's angle into its vertex.
            for (int k = 0; k < 3; ++k) acc[vi * 3 + k] += sum[k] / l * fa[f * 3 + c];
        }
    }
    int changed = 0;
    for (size_t i = 0; i < nv; ++i) {
        const float l = std::sqrt(acc[i * 3] * acc[i * 3] + acc[i * 3 + 1] * acc[i * 3 + 1] + acc[i * 3 + 2] * acc[i * 3 + 2]);
        if (l < 1e-12f) continue;
        ModelVertex& v = mesh.vertices[i];
        v.nx = acc[i * 3] / l; v.ny = acc[i * 3 + 1] / l; v.nz = acc[i * 3 + 2] / l;
        ++changed;
    }
    return changed;
}
}  // namespace

void ModelSetCarSmoothing(int enabled, int creaseDeg) {
    g_carSmooth = enabled;
    g_carCreaseCos = std::cos((std::max)(5, (std::min)(creaseDeg, 179)) * 3.14159265f / 180.0f);
}

void ModelsLoad(const char* folder) {
    if (g_loaded) return;
    g_loaded = true;
    g_folder = folder;
    std::vector<uint8_t> raw;
    if (!ReadAll(g_folder + "\\manifest.json", &raw)) {
        Log("models: no %s\\manifest.json; cars and pedestrians keep the game's own look", folder);
        return;
    }
    const std::string text(raw.begin(), raw.end());
    // Every "name" in the models list.
    size_t at = text.find("\"models\"");
    // The list ends where the next top-level key begins (entries hold lists of
    // their own, so the first ']' is not it).
    size_t listEnd = std::string::npos;
    for (const char* key : {"\"cars\"", "\"pedestrian\"", "\"props\"", "\"imported\""}) {
        const size_t k = at == std::string::npos ? std::string::npos : text.find(key, at);
        if (k != std::string::npos && k < listEnd) listEnd = k;
    }
    while (at != std::string::npos && (at = text.find("\"name\"", at)) != std::string::npos && at < listEnd) {
        const std::string name = Field(text.substr(at), "name");
        // This entry's own text, up to the next one's name (for its optional fields).
        const size_t entryEnd = (std::min)(text.find("\"name\"", at + 6), listEnd);
        const std::string entry = text.substr(at, entryEnd == std::string::npos ? std::string::npos : entryEnd - at);
        at += 6;
        if (name.empty() || g_byName.count(name)) continue;
        Model model;
        model.name = name;
        {
            const std::string seat = Field(entry, "driver_seat");
            float v[4];
            if (!seat.empty() && sscanf(seat.c_str(), "[%f , %f , %f , %f]", &v[0], &v[1], &v[2], &v[3]) == 4 && v[3] > v[1]) {
                model.hasDriverSeat = true;
                for (int k = 0; k < 4; ++k) model.driverSeat[k] = v[k];
            }
        }
        if (!LoadModel(g_folder + "\\" + name + ".mesh", &model)) {
            Log("models: %s.mesh could not be read", name.c_str());
            continue;
        }
        {   // PEDS-VARIETY-3: a garment-detail variant plays its avatar's clips (its file carries none)
            const std::string of = Field(entry, "detail_of");
            const auto base = of.empty() ? g_byName.end() : g_byName.find(of);
            if (base != g_byName.end()) {
                model.animOwner = static_cast<int>(base->second);
                if (!Field(entry, "head_of").empty()) g_headSwapPending.push_back({of, name});
                std::vector<ModelAnimation>().swap(model.animations);
                static int logged = 0;
                if (logged++ < 3) Log("models: %s is a detail variant of %s (its clips, its own clothing maps)", name.c_str(), of.c_str());
            }
        }
        ComputeBounds(&model);
        // VEHICLE-ART-2's authored bodies (surface-named textures: _glass, _chrome, ...) have their
        // own normals and creases: only the image-to-3D bodies are welded.
        bool authored = false;
        for (const ModelMesh& mesh : model.meshes) authored = authored || CarSurfaceFor(mesh.texture) != kCarSurfDefault;
        if (g_carSmooth && IsCarModelName(name) && !authored) {
            int smoothed = 0;
            for (ModelMesh& mesh : model.meshes) smoothed += SmoothCarNormals(mesh);
            static int smoothLogs = 0;
            if (smoothLogs++ < 4) Log("models: %s: %d vertex normals welded across the UV seams (crease %.0f deg)", name.c_str(), smoothed,
                                      std::acos(g_carCreaseCos) * 180.0f / 3.14159265f);
        }
        for (const ModelMesh& mesh : model.meshes) {
            const size_t k = mesh.texture.find("_paint");
            if (k == std::string::npos) continue;
            model.splitPaint = true;
            g_paintRests.insert(mesh.texture.substr(0, k) + mesh.texture.substr(k + 6));
        }
        g_byName[name] = g_models.size();
        g_models.push_back(std::move(model));
        const Model& m = g_models.back();
        g_known.insert(&m);
        Log("models: %s: %zu nodes, %zu meshes, %zu animations, %.2f x %.2f x %.2f blocks, faces %s",
            m.name.c_str(), m.nodes.size(), m.meshes.size(), m.animations.size(), m.Width(), m.Height(), m.Length(),
            m.forward > 0 ? "+z" : "-z");
        if (m.hasDriverSeat)
            Log("models: %s: driver's seat x %.3f, cushion %.3f, z %+.3f, headliner %.3f (manifest)", m.name.c_str(), m.driverSeat[0],
                m.driverSeat[1], m.driverSeat[2], m.driverSeat[3]);
    }
    // The importer's flat report says which way each model faces, when the
    // manifest said so: "imported": [{"name": ..., "forward": "+z"}, ...].
    size_t rep = text.find("\"imported\"");
    while (rep != std::string::npos && (rep = text.find("\"name\"", rep)) != std::string::npos) {
        const size_t next = text.find("\"name\"", rep + 6);
        const std::string entry = text.substr(rep, next == std::string::npos ? std::string::npos : next - rep);
        const std::string name = Field(entry, "name");
        const std::string forward = Field(entry, "forward");
        auto it = g_byName.find(name);
        if (it != g_byName.end() && (forward == "+z" || forward == "-z")) g_models[it->second].forward = forward == "+z" ? 1.0f : -1.0f;
        const std::string stride = Field(entry, "stride");
        if (it != g_byName.end() && !stride.empty()) g_models[it->second].stride = static_cast<float>(atof(stride.c_str()));
        const std::string runStride = Field(entry, "run_stride");
        if (it != g_byName.end() && !runStride.empty()) g_models[it->second].runStride = static_cast<float>(atof(runStride.c_str()));
        // "loco": "name:d,d,...:ph,ph,...;name:..." (tools/locomotion_meta.py)
        const std::string loco = it != g_byName.end() ? Field(entry, "loco") : std::string();
        for (size_t s0 = 0; s0 < loco.size();) {
            size_t s1 = loco.find(';', s0);
            if (s1 == std::string::npos) s1 = loco.size();
            const std::string one = loco.substr(s0, s1 - s0);
            s0 = s1 + 1;
            const size_t c1 = one.find(':'), c2 = c1 == std::string::npos ? c1 : one.find(':', c1 + 1);
            if (c2 == std::string::npos) continue;
            Model::Loco l;
            l.name = one.substr(0, c1);
            auto floats = [](const std::string& list, std::vector<float>* out) {
                for (size_t a = 0; a < list.size();) {
                    size_t b = list.find(',', a);
                    if (b == std::string::npos) b = list.size();
                    if (b > a) out->push_back(static_cast<float>(atof(list.substr(a, b - a).c_str())));
                    a = b + 1;
                }
            };
            floats(one.substr(c1 + 1, c2 - c1 - 1), &l.dist);
            floats(one.substr(c2 + 1), &l.phase);
            if (l.dist.size() >= 2) g_models[it->second].loco.push_back(std::move(l));
        }
        // ASSET-PEDS: "ped_zones": 1, "zone_ref": 128, "zone_rgb_t"/"_b"/"_h": [r, g, b] (or null)
        if (it != g_byName.end() && Field(entry, "ped_zones") == "1") {
            Model& zm = g_models[it->second];
            zm.pedZones = true;
            const std::string ref = Field(entry, "zone_ref");
            if (!ref.empty()) zm.zoneRef = (std::max)(8.0f, static_cast<float>(atof(ref.c_str())));
            const char* keys[3] = {"\"zone_rgb_t\"", "\"zone_rgb_b\"", "\"zone_rgb_h\""};
            for (int z = 0; z < 3; ++z) {
                const size_t kz = entry.find(keys[z]);
                if (kz == std::string::npos) continue;
                const size_t colon = entry.find(':', kz);
                const size_t open = colon == std::string::npos ? colon : entry.find_first_not_of(" \t\r\n", colon + 1);
                if (open == std::string::npos || entry[open] != '[') continue;   // null: unknown
                float v[3] = {0, 0, 0};
                if (sscanf(entry.c_str() + open, "[%f,%f,%f", &v[0], &v[1], &v[2]) == 3 ||
                    sscanf(entry.c_str() + open, "[ %f , %f , %f", &v[0], &v[1], &v[2]) == 3)
                    for (int k = 0; k < 3; ++k) zm.zoneRgb[z][k] = v[k];
            }
        }
        // "paint_rgb": [r, g, b]
        const size_t paint = entry.find("\"paint_rgb\"");
        if (it != g_byName.end() && paint != std::string::npos) {
            const size_t open = entry.find('[', paint);
            if (open != std::string::npos) {
                float rgb[3] = {235.0f, 235.0f, 235.0f};
                if (sscanf(entry.c_str() + open, "[%f,%f,%f", &rgb[0], &rgb[1], &rgb[2]) == 3 ||
                    sscanf(entry.c_str() + open, "[ %f , %f , %f", &rgb[0], &rgb[1], &rgb[2]) == 3) {
                    for (int k = 0; k < 3; ++k) g_models[it->second].paintRgb[k] = (std::max)(8.0f, (std::min)(255.0f, rgb[k]));
                }
            }
        }
        rep += 6;
    }
    const size_t cars = text.find("\"cars\"");
    if (cars != std::string::npos) {
        const std::string block = text.substr(cars, text.find('}', cars) - cars + 1);
        g_carDefault = Strings(Field(block, "default"));
        // "cars": {"by_model": {"12": "taxi", ...}, "by_sprite": {"45": "taxi", ...}}
        const std::string rest = text.substr(cars);
        g_carByModel = NumberMap(rest, "by_model");
        g_carBySprite = NumberMap(rest, "by_sprite");
        for (auto it = g_carByModel.begin(); it != g_carByModel.end();) {
            if (!g_byName.count(it->second)) { Log("models: cars.by_model %d names '%s', which is not loaded", it->first, it->second.c_str()); it = g_carByModel.erase(it); }
            else ++it;
        }
        for (auto it = g_carBySprite.begin(); it != g_carBySprite.end();) {
            if (!g_byName.count(it->second)) { Log("models: cars.by_sprite %d names '%s', which is not loaded", it->first, it->second.c_str()); it = g_carBySprite.erase(it); }
            else ++it;
        }
        Log("models: cars mapped for %zu model numbers and %zu sprites", g_carByModel.size(), g_carBySprite.size());
    }
    g_pedestrian = Field(text, "pedestrian");
    for (const std::string& name : Strings(Field(text, "pedestrians")))
        if (g_byName.count(name)) g_pedestrians.push_back(name);
    if (g_pedestrians.empty() && g_byName.count(g_pedestrian)) g_pedestrians.push_back(g_pedestrian);
    // "ped_types": [{"name": "police", "remaps": [0, 1, 2, 3], "models": ["..."], "tint": 0}, ...]
    for (int i = 0; i < 64; ++i) { g_pedTypeByRemap[i] = -1; g_pedRemapColour[i][0] = g_pedRemapColour[i][1] = g_pedRemapColour[i][2] = 0.0f; }
    g_pedTypes.clear();
    {
        const size_t key = text.find("\"ped_types\"");
        size_t at = key == std::string::npos ? std::string::npos : text.find('[', key);
        while (at != std::string::npos) {
            const size_t open = text.find('{', at);
            const size_t closeList = text.find(']', at);
            if (open == std::string::npos || (closeList != std::string::npos && closeList < open)) break;
            const size_t close = text.find('}', open);
            if (close == std::string::npos) break;
            const std::string entry = text.substr(open, close - open + 1);
            PedType type;
            type.name = Field(entry, "name");
            type.tint = Field(entry, "tint") == "1" || Field(entry, "tint") == "true";
            if (!Field(entry, "scale").empty()) type.scale = (std::max)(0.5f, (std::min)(2.0f, static_cast<float>(atof(Field(entry, "scale").c_str()))));
            if (!Field(entry, "width").empty()) type.width = (std::max)(0.5f, (std::min)(2.0f, static_cast<float>(atof(Field(entry, "width").c_str()))));
            for (const std::string& name : Strings(Field(entry, "models")))
                if (g_byName.count(name)) type.models.push_back(name);
                else Log("models: ped type '%s' names '%s', which is not loaded", type.name.c_str(), name.c_str());
            const std::string remaps = Field(entry, "remaps");
            for (size_t i = 0; i < remaps.size();) {
                if (remaps[i] < '0' || remaps[i] > '9') { ++i; continue; }
                const int r = atoi(remaps.c_str() + i);
                while (i < remaps.size() && remaps[i] >= '0' && remaps[i] <= '9') ++i;
                if (r >= 0 && r < 64) { type.remaps.push_back(r); if (!type.models.empty()) g_pedTypeByRemap[r] = static_cast<int>(g_pedTypes.size()); }
            }
            g_pedTypes.push_back(type);
            at = close + 1;
            const size_t next = text.find_first_not_of(" \t\r\n,", at);
            if (next == std::string::npos || text[next] == ']') break;
        }
    }
    // FIX-AVATAR-IDENTITY: the protagonist's avatar ("pedestrian") is his alone. A manifest that
    // also deals it to the crowd (the plain list, a civilian type) put his face, hair and build on
    // passers-by and, when his own figure ever fell to a pick, someone else's clothes on him.
    // Kept out of every pick but his own type's (and a list that would be left empty).
    if (g_byName.count(g_pedestrian)) {
        int dropped = 0;
        auto drop = [&](std::vector<std::string>& list) {
            if (list.size() < 2) return;
            const size_t before = list.size();
            list.erase(std::remove(list.begin(), list.end(), g_pedestrian), list.end());
            dropped += static_cast<int>(before - list.size());
        };
        drop(g_pedestrians);
        for (PedType& type : g_pedTypes)
            if (std::find(type.remaps.begin(), type.remaps.end(), 25) == type.remaps.end()) drop(type.models);
        Log("models: player avatar '%s' (remap 25), kept out of %d crowd picks", g_pedestrian.c_str(), dropped);
    }
    // "ped_remap_colours": [[r, g, b], ...] by remap: the sprite's clothing colour.
    {
        const size_t key = text.find("\"ped_remap_colours\"");
        if (key != std::string::npos) {
            size_t at = text.find('[', key);
            int remap = 0;
            while (at != std::string::npos && remap < 64) {
                const size_t open = text.find('[', at + 1);
                if (open == std::string::npos) break;
                const size_t close = text.find(']', open);
                if (close == std::string::npos) break;
                const std::string triple = text.substr(open + 1, close - open - 1);
                float v[3] = {0, 0, 0};
                if (sscanf(triple.c_str(), "%f , %f , %f", &v[0], &v[1], &v[2]) == 3 || sscanf(triple.c_str(), "%f,%f,%f", &v[0], &v[1], &v[2]) == 3)
                    for (int k = 0; k < 3; ++k) g_pedRemapColour[remap][k] = v[k];
                ++remap;
                at = close;
                const size_t next = text.find_first_not_of(" \t\r\n,", at + 1);
                if (next == std::string::npos || text[next] == ']') break;
            }
        }
    }
    // ASSET-PEDS: "ped_outfits": [[top r g b, bottom r g b, hair r g b], ...] by remap
    // (tools/make_ped_manifest.py, from the sprite palettes); zeros keep the avatar's.
    for (int i = 0; i < 64; ++i) for (int k = 0; k < 9; ++k) g_pedOutfit[i][k] = 0.0f;
    {
        const size_t key = text.find("\"ped_outfits\"");
        int remap = 0;
        size_t at = key == std::string::npos ? std::string::npos : text.find('[', key);
        while (at != std::string::npos && remap < 64) {
            const size_t open = text.find('[', at + 1);
            if (open == std::string::npos) break;
            const size_t close = text.find(']', open);
            if (close == std::string::npos) break;
            const std::string row = text.substr(open + 1, close - open - 1);
            int k = 0;
            for (size_t p = 0; p < row.size() && k < 9;) {
                const size_t q = row.find(',', p);
                const std::string num = row.substr(p, q == std::string::npos ? std::string::npos : q - p);
                g_pedOutfit[remap][k++] = static_cast<float>(atof(num.c_str()));
                if (q == std::string::npos) break;
                p = q + 1;
            }
            ++remap;
            at = close;
            const size_t next = text.find_first_not_of(" \t\r\n,", at + 1);
            if (next == std::string::npos || text[next] == ']') break;
        }
        if (remap) Log("models: %d pedestrian outfits (ASSET-PEDS zones)", remap);
    }
    if (!g_pedTypes.empty()) {
        int mapped = 0;
        for (int i = 0; i < 64; ++i) if (g_pedTypeByRemap[i] >= 0) ++mapped;
        Log("models: %zu pedestrian types cover %d remaps", g_pedTypes.size(), mapped);
    }
    const size_t props = text.find("\"props\"");
    if (props != std::string::npos) {
        const std::string block = text.substr(props, text.find('}', props) - props + 1);
        // Every "role": "model" pair in the block, whatever the role is called,
        // so a new prop (the park trees' tree1..tree3, say) needs no change here.
        size_t at = block.find('{');
        while (at != std::string::npos) {
            const size_t q1 = block.find('"', at + 1);
            if (q1 == std::string::npos) break;
            const size_t q2 = block.find('"', q1 + 1);
            if (q2 == std::string::npos) break;
            const std::string role = block.substr(q1 + 1, q2 - q1 - 1);
            const size_t colon = block.find(':', q2);
            if (colon == std::string::npos) break;
            const size_t v1 = block.find('"', colon);
            if (v1 == std::string::npos) break;
            const size_t v2 = block.find('"', v1 + 1);
            if (v2 == std::string::npos) break;
            const std::string name = block.substr(v1 + 1, v2 - v1 - 1);
            if (!role.empty() && !name.empty()) g_props[role] = name;
            at = block.find(',', v2);
        }
    }
    Log("models: %zu loaded, %zu car models, pedestrian '%s' (%zu pedestrian models)", g_models.size(),
        g_carDefault.size(), g_pedestrian.c_str(), g_pedestrians.size());
    MergeProps();
    StartTexturePrefetch();
}

bool ModelsAvailable() { return !g_models.empty(); }
bool ModelIsKnown(const Model* model) { return model && g_known.count(model) != 0; }
double ModelFreeDerived(const Model* model) {
    if (!model || !g_known.count(model)) return 0.0;
    CarGlassForgetModel(*model);   // QA5090-LEAK: its glass splits and their buffers too
    double bytes = ModelReleaseBuffers(*model);
    Model& m = const_cast<Model&>(*model);
    for (ModelMesh& mesh : m.meshes) {
        g_dynamicMeshes.erase(&mesh);
        bytes += static_cast<double>(mesh.vertices.capacity() * sizeof(ModelVertex) + mesh.indices.capacity() * sizeof(uint32_t) +
                                     mesh.weights.capacity() * sizeof(ModelSkinWeight));
        std::vector<ModelVertex>().swap(mesh.vertices); std::vector<uint32_t>().swap(mesh.indices);
        std::vector<ModelSkinWeight>().swap(mesh.weights);
    }
    g_known.erase(model);
    return bytes;
}
void ModelRestNodeWorlds(const Model& model, std::vector<gta2::Mat4>* out) { NodeWorlds(model, nullptr, 0.0f, out); }
const Model* ModelRegisterDerived(Model&& model, bool dynamicBuffers) {
    g_models.push_back(std::move(model));
    const Model& m = g_models.back();
    g_known.insert(&m);
    if (dynamicBuffers) for (const ModelMesh& mesh : m.meshes) g_dynamicMeshes.insert(&mesh);
    return &m;
}

const Model* ModelForCar(int sprite) {
    // Only a model the manifest names for this very sprite: anything else is
    // built from the game's own artwork (car_bodies.cpp), which keeps every
    // car the car it is. The manifest's default list is no longer used.
    auto by = g_carBySprite.find(sprite);
    if (by == g_carBySprite.end()) return nullptr;
    auto it = g_byName.find(by->second);
    return it == g_byName.end() ? nullptr : &g_models[it->second];
}

const Model* ModelForVehicle(int modelNumber, int sprite) {
    auto by = g_carByModel.find(modelNumber);
    if (by != g_carByModel.end()) {
        auto it = g_byName.find(by->second);
        if (it != g_byName.end()) return &g_models[it->second];
    }
    return ModelForCar(sprite);
}

size_t ModelsTextureBytes(int* count) {
    if (count) *count = static_cast<int>(g_textures.size());
    return g_textureBytes;
}

// The torso twist for the next poses: radians about the model's up axis at
// "Bip01 Spine1", so a figure's upper body can face one way (the aim) while
// its legs walk another. Part of the pose cache key (quantised by the caller).
void ModelSetTorsoTwist(float radians) { g_torsoTwist = radians; }
void ModelSetHipShift(float twist, float dx, float dy, float dz) { g_hip[0] = twist; g_hip[1] = dx; g_hip[2] = dy; g_hip[3] = dz; }
void ModelSetPoseHook(ModelPoseHookFn fn, void* context, uint64_t key) {
    g_poseHook = fn;
    g_poseHookContext = context;
    g_poseHookKey = fn ? key : 0;
}
void ModelPoseWorlds(const Model& model, const ModelAnimation* animation, float time, const ModelAnimation* second,
                     float secondTime, float weight, std::vector<gta2::Mat4>* out) {
    const ModelPoseHookFn hook = g_poseHook;
    g_poseHook = nullptr;
    NodeWorldsBlend(model, animation, time, second, secondTime, weight, out);
    g_poseHook = hook;
}
void ModelSetOverlay(const ModelAnimation* clip, float time, float weight) {
    if (!clip || weight <= 1e-3f) { g_overlay = nullptr; g_overlayTime = 0.0f; g_overlayWeight = 0.0f; return; }
    g_overlay = clip; g_overlayTime = time; g_overlayWeight = weight;
}
void ModelSetLayers(const Model* model, const ModelAnimation* const* clips, const float* times, const float* weights, int count) {
    g_layerModel = nullptr; g_layerCount = 0;
    if (!model || count <= 0) return;
    for (int k = 0; k < count && g_layerCount < kModelLayers; ++k) {
        if (!clips[k] || weights[k] <= 1e-3f) continue;
        g_layerClip[g_layerCount] = clips[k]; g_layerTime[g_layerCount] = times[k];
        g_layerWeight[g_layerCount] = (std::min)(1.0f, weights[k]); ++g_layerCount;
    }
    if (g_layerCount) g_layerModel = model;
}
float ModelTorsoTwist() { return g_torsoTwist; }
void ModelSetHeadTurn(float radians) { g_headTurn = radians; }
void ModelSetHideHead(bool on) { g_hideHead = on; }
static void LimbIkRekey() {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](int32_t v) { h ^= static_cast<uint32_t>(v); h *= 1099511628211ull; };
    for (const LimbIk& l : g_limbIk) {
        if (!l.on || l.w <= 1e-3f) { mix(0); continue; }
        mix(1);
        for (int k = 0; k < 3; ++k) mix(static_cast<int32_t>(std::floor(l.t[k] * 400.0f + 0.5f)));
        for (int k = 0; k < 3; ++k) mix(static_cast<int32_t>(std::floor(l.pole[k] * 50.0f + 0.5f)));
        mix(static_cast<int32_t>(std::floor(l.w * 64.0f + 0.5f)));
    }
    g_limbIkKey = h;
}
void ModelSetLimbTarget(int limb, const float* target, const float* pole, float weight) {
    if (limb < 0 || limb > 3) return;
    LimbIk& l = g_limbIk[limb];
    if (!target || weight <= 1e-3f) { l.on = false; l.w = 0.0f; LimbIkRekey(); return; }
    l.on = true; l.w = weight;
    for (int k = 0; k < 3; ++k) { l.t[k] = target[k]; l.pole[k] = pole ? pole[k] : 0.0f; }
    LimbIkRekey();
}
bool ModelLimbResidual(int limb, float out[3]) {
    if (limb < 0 || limb > 3 || !g_limbIk[limb].on) return false;
    for (int k = 0; k < 3; ++k) out[k] = g_limbResidual[limb][k];
    return true;
}
void ModelClearLimbTargets() {
    for (LimbIk& l : g_limbIk) { l.on = false; l.w = 0.0f; }
    g_limbIkKey = 0;
}

void ModelSetZoneTints(const float* top, const float* bottom, const float* hair) {
    g_zoneOn = top != nullptr && bottom != nullptr;
    g_zoneHair = g_zoneOn && hair != nullptr;
    if (!g_zoneOn) return;
    const float* src[3] = {top, bottom, hair};
    for (int z = 0; z < 3; ++z)
        for (int k = 0; k < 3; ++k) g_zoneTint[z][k] = src[z] ? (std::max)(0.0f, (std::min)(2.0f, src[z][k])) : 1.0f;
}

// IDENTITY-SYSTEM: see model_store.h.
bool g_nodeTintOn = false;
char g_nodeTintPrefix[32] = {};
float g_nodeTint[3] = {1.0f, 1.0f, 1.0f};
void ModelSetNodeTint(const char* nodePrefix, const float* rgb) {
    g_nodeTintOn = nodePrefix && *nodePrefix && rgb;
    if (!g_nodeTintOn) return;
    snprintf(g_nodeTintPrefix, sizeof g_nodeTintPrefix, "%s", nodePrefix);
    for (int k = 0; k < 3; ++k) g_nodeTint[k] = (std::max)(0.0f, (std::min)(2.0f, rgb[k]));
}
bool ModelNodeTextureMean(IDirect3DDevice9* device, const Model& model, const char* nodePrefix, float rgb[3]) {
    static std::map<std::string, std::array<float, 4>> s_means;   // texture -> mean rgb, valid
    for (size_t i = 0; i < model.nodes.size(); ++i) {
        const int mi = model.nodes[i].mesh;
        if (mi < 0 || mi >= static_cast<int>(model.meshes.size())) continue;
        if (strncmp(model.nodes[i].name, nodePrefix, strlen(nodePrefix)) != 0) continue;
        const std::string& file = model.meshes[mi].texture;
        auto it = s_means.find(file);
        if (it == s_means.end()) {
            std::array<float, 4> m = {0.0f, 0.0f, 0.0f, 0.0f};
            if (IDirect3DTexture9* tex = TextureFor(device, file)) {
                D3DSURFACE_DESC desc;
                D3DLOCKED_RECT locked;
                if (SUCCEEDED(tex->GetLevelDesc(0, &desc)) && desc.Format == D3DFMT_A8R8G8B8 &&
                    LockTexels(tex, &locked)) {
                    double sum[3] = {0, 0, 0}; double n = 0;
                    for (UINT y = 0; y < desc.Height; ++y) {
                        const uint32_t* row = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(locked.pBits) + y * locked.Pitch);
                        for (UINT x = 0; x < desc.Width; ++x) {
                            if ((row[x] >> 24) < 128) continue;
                            sum[0] += (row[x] >> 16) & 255; sum[1] += (row[x] >> 8) & 255; sum[2] += row[x] & 255; n += 1;
                        }
                    }
                    UnlockTexels(tex);
                    if (n > 0) m = {static_cast<float>(sum[0] / n), static_cast<float>(sum[1] / n), static_cast<float>(sum[2] / n), 1.0f};
                }
            }
            it = s_means.emplace(file, m).first;
            Log("models: %s node %s texture %s mean %.0f,%.0f,%.0f", model.name.c_str(), nodePrefix, file.c_str(), m[0], m[1], m[2]);
        }
        if (it->second[3] <= 0.0f) return false;
        for (int k = 0; k < 3; ++k) rgb[k] = it->second[k];
        return true;
    }
    return false;
}

// IDENTITY-SYSTEM (docs/identity-system.md 2.4): under RTX Remix a figure's tinted cloth is not
// trusted to the stage-1 texture factor (pt-remix-third-figure-*: grey clay, then torso and legs
// not drawn): the identity record's tint is baked into a copy of the texture, so Remix sees an
// ordinary textured draw whose albedo is the record's colours. Cached by texture and tint (1/64).
bool g_bakeTints = false;
void ModelSetBakeTints(bool on) { g_bakeTints = on; }
// QA5090-HITCH4: ModelFigurePrepareOne asks the bakes below whether they exist without making them.
bool g_bakeProbe = false, g_bakeWouldMake = false;
// FIX-REMIX-BAKE-LRU (owner 11 Nov, RTX 5090: "people with no bodies", "distorted vehicles" a few minutes into a session):
// the merged figure/car pairs and the tint bakes below were capped at 256 entries and never freed. Every pedestrian outfit
// and every car paint is its own entry, so a long session filled the cache and every later person or car fell back to the
// alpha-tested two-draw pair, whose second draw Remix drops as a duplicate: torsos (the clothing half) and car paint panels
// vanished. The cap stays (each MANAGED copy also lives in the 32-bit game process: address space), but an entry not drawn
// for kBakeIdleMs is released to make room; only when every entry is in use does a bake still fall back.
constexpr ULONGLONG kBakeIdleMs = 3000;
struct BakeEntry { IDirect3DTexture9* tex = nullptr; ULONGLONG used = 0; };
template <class M> bool BakeMakeRoom(M& cache, size_t cap, const char* what) {
    if (cache.size() < cap) return true;
    const ULONGLONG now = GetTickCount64();
    size_t freed = 0;
    for (auto it = cache.begin(); it != cache.end();) {
        if (now - it->second.used > kBakeIdleMs) { if (it->second.tex) it->second.tex->Release(); it = cache.erase(it); ++freed; }
        else ++it;
    }
    static ULONGLONG lastLog = 0; static unsigned long total = 0; static unsigned long refused = 0;
    total += freed; if (cache.size() >= cap) ++refused;
    if (now - lastLog > 10000) { lastLog = now; Log("models: %s cache at cap %zu: %lu idle entries released so far, %lu bakes refused (all in use)", what, cap, total, refused); }
    return cache.size() < cap;
}
IDirect3DTexture9* BakedTint(IDirect3DDevice9* device, const std::string& file, const float tint[3]) {
    struct Key { std::string file; int t[3]; bool operator<(const Key& o) const {
        return std::tie(file, t[0], t[1], t[2]) < std::tie(o.file, o.t[0], o.t[1], o.t[2]); } };
    static std::map<Key, BakeEntry> s_baked;
    static IDirect3DDevice9* s_device = nullptr;
    if (s_device != device) { for (auto& b : s_baked) if (b.second.tex) b.second.tex->Release(); s_baked.clear(); s_device = device; }
    Key key{file, {static_cast<int>(std::lround(tint[0] * 64.0f)), static_cast<int>(std::lround(tint[1] * 64.0f)),
                   static_cast<int>(std::lround(tint[2] * 64.0f))}};
    auto it = s_baked.find(key);
    if (it != s_baked.end()) { it->second.used = GetTickCount64(); return it->second.tex; }
    if (g_bakeProbe) { g_bakeWouldMake = true; return nullptr; }   // QA5090-HITCH4: asked, not made
    if (!BakeMakeRoom(s_baked, 256, "tint bake")) return nullptr;   // every entry in use: the stage-1 factor then, as before
    IDirect3DTexture9* src = TextureFor(device, file);
    IDirect3DTexture9* out = nullptr;
    D3DSURFACE_DESC desc;
    if (src && SUCCEEDED(src->GetLevelDesc(0, &desc)) && desc.Format == D3DFMT_A8R8G8B8 &&
        SUCCEEDED(device->CreateTexture(desc.Width, desc.Height, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &out, nullptr))) {
        D3DLOCKED_RECT a, b;
        if (LockTexels(src, &a)) {
            if (SUCCEEDED(out->LockRect(0, &b, nullptr, 0))) {
                const float k[3] = {key.t[0] / 64.0f, key.t[1] / 64.0f, key.t[2] / 64.0f};
                for (UINT y = 0; y < desc.Height; ++y) {
                    const uint32_t* r = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(a.pBits) + y * a.Pitch);
                    uint32_t* w = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(b.pBits) + y * b.Pitch);
                    for (UINT x = 0; x < desc.Width; ++x) {
                        const uint32_t c = r[x];
                        const uint32_t cr = (std::min)(255u, static_cast<uint32_t>(((c >> 16) & 255) * k[0] + 0.5f));
                        const uint32_t cg = (std::min)(255u, static_cast<uint32_t>(((c >> 8) & 255) * k[1] + 0.5f));
                        const uint32_t cb = (std::min)(255u, static_cast<uint32_t>((c & 255) * k[2] + 0.5f));
                        w[x] = (c & 0xFF000000u) | (cr << 16) | (cg << 8) | cb;
                    }
                }
                out->UnlockRect(0);
            } else { out->Release(); out = nullptr; }
            UnlockTexels(src);
        } else { out->Release(); out = nullptr; }
    }
    s_baked[key] = BakeEntry{out, GetTickCount64()};
    static int logged = 0;
    if (logged++ < 40) Log("models: identity tint baked: %s x %.2f,%.2f,%.2f -> %s (%zu baked)", file.c_str(), key.t[0] / 64.0f, key.t[1] / 64.0f,
                           key.t[2] / 64.0f, out ? "ok" : "failed", s_baked.size());
    return out;
}

// FIX-FP-ARMS-4 (RTX 6000 Remix, 19 Nov: the machine gun's body near black): under Remix the albedo is the texture, nothing
// else (the fixed-function lights and the texture factor are not read), and the weapons' gunmetal / rubber / blued steel
// textures are 24..45 of 255 (tools/gen_weapons.py BLUED, RUBBER, STEEL: made for a lit fixed-function pipeline), so lit by a
// path-traced scene they come out black. ModelSetGunLift(t) scales the colour of the near-black, near-neutral texels of the
// "weapon_*" textures (luminance < 55 and saturation < 0.42, fading in over 10 / 0.12 below those) up to luminance t (24 -> t),
// keeping hue and the texture's relative variation; wood, olive, teal, orange and the light textures come out as they were.
// A baked copy per texture, so Remix sees an ordinary textured draw. 0: off. Cached by texture and t.
float g_gunLift = 0.0f;
bool g_gripSwap = false;
const std::string kGripRubber = "weapon_pistol_2.tga";
void ModelSetGripSwap(bool on) { g_gripSwap = on; }
void ModelSetGunLift(float gamma) { g_gunLift = gamma; }
IDirect3DTexture9* BakedLift(IDirect3DDevice9* device, const std::string& file, float gamma) {
    struct Key { std::string file; int g; bool operator<(const Key& o) const { return std::tie(file, g) < std::tie(o.file, o.g); } };
    static std::map<Key, BakeEntry> s_lift;
    static IDirect3DDevice9* s_device = nullptr;
    if (s_device != device) { for (auto& b : s_lift) if (b.second.tex) b.second.tex->Release(); s_lift.clear(); s_device = device; }
    // the rocket launcher's tube interior (its gunmetal texture) sits in the tube's own shadow: lifted further
    if (file == "weapon_rocket_launcher_1.tga") gamma *= 1.7f;
    Key key{file, static_cast<int>(std::lround(gamma * 64.0f))};   // (the floor, x64)
    auto it = s_lift.find(key);
    if (it != s_lift.end()) return it->second.tex;
    IDirect3DTexture9* src = TextureFor(device, file);
    IDirect3DTexture9* out = nullptr;
    D3DSURFACE_DESC desc;
    if (src && SUCCEEDED(src->GetLevelDesc(0, &desc)) && desc.Format == D3DFMT_A8R8G8B8 &&
        SUCCEEDED(device->CreateTexture(desc.Width, desc.Height, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &out, nullptr))) {
        D3DLOCKED_RECT a, b;
        const float target = key.g / 64.0f;
        if (LockTexels(src, &a)) {
            if (SUCCEEDED(out->LockRect(0, &b, nullptr, 0))) {
                for (UINT y = 0; y < desc.Height; ++y) {
                    const uint32_t* r = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(a.pBits) + y * a.Pitch);
                    uint32_t* w = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(b.pBits) + y * b.Pitch);
                    for (UINT x = 0; x < desc.Width; ++x) {
                        const uint32_t c = r[x];
                        float rgb[3] = {static_cast<float>((c >> 16) & 255), static_cast<float>((c >> 8) & 255), static_cast<float>(c & 255)};
                        const float lum = 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
                        const float mx = (std::max)(rgb[0], (std::max)(rgb[1], rgb[2])), mn = (std::min)(rgb[0], (std::min)(rgb[1], rgb[2]));
                        const float sat = mx > 0.0f ? (mx - mn) / mx : 0.0f;
                        // only the near-black, near-neutral texels (gunmetal, rubber, blued steel); wood, olive, teal, orange untouched
                        const float wl = (std::max)(0.0f, (std::min)(1.0f, (55.0f - lum) / 10.0f));
                        const float ws = (std::max)(0.0f, (std::min)(1.0f, (0.42f - sat) / 0.12f));
                        const float wgt = wl * ws;
                        const float f = wgt > 0.0f ? 1.0f + wgt * ((target - lum) / (std::max)(lum, 6.0f)) : 1.0f;
                        auto ch = [&](float v) { return static_cast<uint32_t>((std::min)(255.0f, (std::max)(0.0f, v * f + 0.5f))); };
                        w[x] = (c & 0xFF000000u) | (ch(rgb[0]) << 16) | (ch(rgb[1]) << 8) | ch(rgb[2]);
                    }
                }
                out->UnlockRect(0);
            } else { out->Release(); out = nullptr; }
            UnlockTexels(src);
        } else { out->Release(); out = nullptr; }
    }
    s_lift[key] = BakeEntry{out, GetTickCount64()};
    Log("models: gun lift baked: %s target %.0f -> %s", file.c_str(), key.g / 64.0f, out ? "ok" : "failed");
    return out;
}

// IDENTITY-SYSTEM: a figure's split pair under RTX Remix. The importer draws a person's clothing
// as a second mesh over the same triangles (ped zones "#pt"/"#pb", or the "_paint" half), each half
// alpha-tested. Remix takes the second draw of the same surface as a duplicate (docs/remix-materials.md,
// "Car paint"): the clothing half was never path traced (pt-remix-third-figure-*: grey clay, then a
// floating head, forearms and shoes). Under the bake the rest mesh is drawn once with one merged
// texture - its own texels, and where it is cut out the paint half's texels in the identity record's
// tint for that texel's zone (top / bottom, rasterised from the zone meshes' UVs) - and the paint
// meshes are not drawn. The plain renderer keeps the two halves (same colours: same texels, same tint).
namespace {
void RasterUv(std::vector<uint8_t>* map, int w, int h, const ModelMesh& mesh, uint8_t value) {
    for (size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
        float px[3], py[3];
        for (int k = 0; k < 3; ++k) {
            const ModelVertex& v = mesh.vertices[mesh.indices[t + k]];
            px[k] = v.u * w; py[k] = v.v * h;
        }
        const int x0 = (std::max)(0, static_cast<int>(std::floor((std::min)({px[0], px[1], px[2]})))) ,
                  x1 = (std::min)(w - 1, static_cast<int>(std::ceil((std::max)({px[0], px[1], px[2]}))));
        const int y0 = (std::max)(0, static_cast<int>(std::floor((std::min)({py[0], py[1], py[2]})))),
                  y1 = (std::min)(h - 1, static_cast<int>(std::ceil((std::max)({py[0], py[1], py[2]}))));
        const float d = (py[1] - py[2]) * (px[0] - px[2]) + (px[2] - px[1]) * (py[0] - py[2]);
        if (std::fabs(d) < 1e-6f) continue;
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                const float cx = x + 0.5f, cy = y + 0.5f;
                const float a = ((py[1] - py[2]) * (cx - px[2]) + (px[2] - px[1]) * (cy - py[2])) / d;
                const float b = ((py[2] - py[0]) * (cx - px[2]) + (px[0] - px[2]) * (cy - py[2])) / d;
                const float c = 1.0f - a - b;
                const float e = -0.02f;   // a texel's width of slack on the edges
                if (a >= e && b >= e && c >= e) (*map)[static_cast<size_t>(y) * w + x] = value;
            }
    }
}
}  // namespace

// FIX-CAR-IDENTITY-4: like RasterUv, but each texel takes how much its triangle faces up (the face normal's
// y after the node's rest transform, 0 for faces turned sideways or down; the max where triangles share texels):
// the weight a texel has in the car seen from above, as the game's sprite shows it.
void RasterUvUp(std::vector<float>* map, int w, int h, const ModelMesh& mesh, const gta2::Mat4& world) {
    for (size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
        float px[3], py[3], p[3][3];
        for (int k = 0; k < 3; ++k) {
            const ModelVertex& v = mesh.vertices[mesh.indices[t + k]];
            px[k] = v.u * w; py[k] = v.v * h;
            for (int c = 0; c < 3; ++c) p[k][c] = v.x * world.m[0][c] + v.y * world.m[1][c] + v.z * world.m[2][c] + world.m[3][c];
        }
        const float ax = p[1][0] - p[0][0], ay = p[1][1] - p[0][1], az = p[1][2] - p[0][2];
        const float bx = p[2][0] - p[0][0], by = p[2][1] - p[0][1], bz = p[2][2] - p[0][2];
        const float nx = ay * bz - az * by, ny = az * bx - ax * bz, nz = ax * by - ay * bx;
        const float nl = std::sqrt(nx * nx + ny * ny + nz * nz);
        if (nl < 1e-12f) continue;
        // The winding is not trusted (mirrored nodes): the vertex normals say which side is out.
        const ModelVertex& v0 = mesh.vertices[mesh.indices[t]];
        const float vny = v0.nx * world.m[0][1] + v0.ny * world.m[1][1] + v0.nz * world.m[2][1];
        float up = std::fabs(ny) / nl;
        if (vny <= 0.0f) up = 0.0f;
        if (up <= 0.05f) continue;
        const int x0 = (std::max)(0, static_cast<int>(std::floor((std::min)({px[0], px[1], px[2]})))),
                  x1 = (std::min)(w - 1, static_cast<int>(std::ceil((std::max)({px[0], px[1], px[2]}))));
        const int y0 = (std::max)(0, static_cast<int>(std::floor((std::min)({py[0], py[1], py[2]})))),
                  y1 = (std::min)(h - 1, static_cast<int>(std::ceil((std::max)({py[0], py[1], py[2]}))));
        const float d = (py[1] - py[2]) * (px[0] - px[2]) + (px[2] - px[1]) * (py[0] - py[2]);
        if (std::fabs(d) < 1e-6f) continue;
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                const float cx = x + 0.5f, cy = y + 0.5f;
                const float a = ((py[1] - py[2]) * (cx - px[2]) + (px[2] - px[1]) * (cy - py[2])) / d;
                const float b = ((py[2] - py[0]) * (cx - px[2]) + (px[0] - px[2]) * (cy - py[2])) / d;
                const float c = 1.0f - a - b;
                const float e = -0.02f;
                float& m = (*map)[static_cast<size_t>(y) * w + x];
                if (a >= e && b >= e && c >= e && up > m) m = up;
            }
    }
}

bool FigurePairPaintSkipped(const Model& model, const ModelMesh& mesh) {
    if (!g_bakeTints || mesh.texture.size() < 11 || mesh.texture.compare(mesh.texture.size() - 10, 10, "_paint.tga") != 0) return false;
    const std::string rest = mesh.texture.substr(0, mesh.texture.size() - 10) + ".tga";
    for (const ModelMesh& m : model.meshes) if (m.texture == rest) return true;   // drawn in the rest mesh's merged texture
    return false;
}

bool LayerPrimFor(IDirect3DDevice9* device, const std::string& file);
struct FigureZoneSplit;
const FigureZoneSplit* FigureZoneSplitFor(IDirect3DDevice9* device, const Model& model, const ModelMesh& mesh);
IDirect3DTexture9* FigurePairMergedBake(IDirect3DDevice9* device, const Model& model, const ModelMesh& mesh);
IDirect3DTexture9* FigurePairMerged(IDirect3DDevice9* device, const Model& model, const ModelMesh& mesh) {
    if (!g_bakeTints || !g_paintRests.count(mesh.texture)) return nullptr;
    // FIX-REMIX-3: the layer's pair prim, tinted per zone - when the zones could be split (else the bake).
    if (LayerPrimFor(device, mesh.texture)) {
        const bool tinted = (g_zoneOn && model.pedZones) || g_paintTintOn;
        if (!tinted || FigureZoneSplitFor(device, model, mesh)) return nullptr;
    }
    return FigurePairMergedBake(device, model, mesh);
}
IDirect3DTexture9* FigurePairMergedBake(IDirect3DDevice9* device, const Model& model, const ModelMesh& mesh) {
    if (!g_bakeTints || !g_paintRests.count(mesh.texture)) return nullptr;
    if (RemixApiAvailable() && !mesh.texture.empty() && isdigit(static_cast<unsigned char>(mesh.texture[0]))) {
        static int s_n = 0;
        if (s_n++ < 20) Log("models: Remix car pair %s drawn as a merged bake (model %s)", mesh.texture.c_str(), model.name.c_str());
    }
    const std::string paintFile = mesh.texture.substr(0, mesh.texture.size() - 4) + "_paint.tga";
    // The tints: per zone (top, bottom) for a zoned avatar, one for a tinted one, none for an untinted split.
    float tint[2][3] = {{1, 1, 1}, {1, 1, 1}};
    const bool zones = g_zoneOn && model.pedZones;
    if (zones) { for (int z = 0; z < 2; ++z) for (int k = 0; k < 3; ++k) tint[z][k] = g_zoneTint[z][k]; }
    else if (g_paintTintOn) { for (int z = 0; z < 2; ++z) for (int k = 0; k < 3; ++k) tint[z][k] = g_paintTint[k]; }
    int q[6];
    for (int z = 0; z < 2; ++z) for (int k = 0; k < 3; ++k) q[z * 3 + k] = static_cast<int>(std::lround(tint[z][k] * 64.0f));
    struct Key { const Model* m; std::string file; int q[6]; bool operator<(const Key& o) const {
        return std::tie(m, file, q[0], q[1], q[2], q[3], q[4], q[5]) < std::tie(o.m, o.file, o.q[0], o.q[1], o.q[2], o.q[3], o.q[4], o.q[5]); } };
    static std::map<Key, BakeEntry> s_merged;
    static std::map<std::pair<const Model*, std::string>, std::vector<uint8_t>> s_zoneMaps;
    static IDirect3DDevice9* s_device = nullptr;
    if (s_device != device) { for (auto& b : s_merged) if (b.second.tex) b.second.tex->Release(); s_merged.clear(); s_device = device; }
    Key key{&model, mesh.texture, {q[0], q[1], q[2], q[3], q[4], q[5]}};
    auto it = s_merged.find(key);
    if (it != s_merged.end()) { it->second.used = GetTickCount64(); return it->second.tex; }
    if (g_bakeProbe) { g_bakeWouldMake = true; return nullptr; }   // QA5090-HITCH4: asked, not made
    if (!BakeMakeRoom(s_merged, 256, "figure/car pair merge")) return nullptr;
    IDirect3DTexture9* rest = TextureFor(device, mesh.texture);
    IDirect3DTexture9* paint = TextureFor(device, paintFile);
    IDirect3DTexture9* out = nullptr;
    D3DSURFACE_DESC dr, dp;
    if (rest && paint && SUCCEEDED(rest->GetLevelDesc(0, &dr)) && SUCCEEDED(paint->GetLevelDesc(0, &dp)) && dr.Format == D3DFMT_A8R8G8B8 &&
        dp.Format == D3DFMT_A8R8G8B8 && dr.Width == dp.Width && dr.Height == dp.Height &&
        SUCCEEDED(device->CreateTexture(dr.Width, dr.Height, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &out, nullptr))) {
        const int w = static_cast<int>(dr.Width), h = static_cast<int>(dr.Height);
        // The texel zones: 1 top, 2 bottom, from the zone meshes' triangles in UV space.
        std::vector<uint8_t>& zmap = s_zoneMaps[{&model, paintFile}];
        if (zones && zmap.empty()) {
            zmap.assign(static_cast<size_t>(w) * h, 0);
            for (const ModelNode& node : model.nodes) {
                if (node.mesh < 0 || node.mesh >= static_cast<int>(model.meshes.size())) continue;
                const ModelMesh& zm = model.meshes[node.mesh];
                if (zm.texture != paintFile) continue;
                if (strstr(node.name, "#pt")) RasterUv(&zmap, w, h, zm, 1);
                else if (strstr(node.name, "#pb")) RasterUv(&zmap, w, h, zm, 2);
            }
        }
        D3DLOCKED_RECT lr, lp, lo;
        const bool okR = LockTexels(rest, &lr);
        const bool okP = LockTexels(paint, &lp);
        const bool okO = SUCCEEDED(out->LockRect(0, &lo, nullptr, 0));
        if (okR && okP && okO) {
            for (int y = 0; y < h; ++y) {
                const uint32_t* r = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(lr.pBits) + y * lr.Pitch);
                const uint32_t* p = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(lp.pBits) + y * lp.Pitch);
                uint32_t* o = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(lo.pBits) + y * lo.Pitch);
                for (int x = 0; x < w; ++x) {
                    if ((r[x] >> 24) >= 128 || (p[x] >> 24) < 128) { o[x] = r[x]; continue; }
                    const int z = zones ? (zmap[static_cast<size_t>(y) * w + x] == 2 ? 1 : 0) : 0;
                    const uint32_t c = p[x];
                    const uint32_t cr = (std::min)(255u, static_cast<uint32_t>(((c >> 16) & 255) * q[z * 3 + 0] / 64.0f + 0.5f));
                    const uint32_t cg = (std::min)(255u, static_cast<uint32_t>(((c >> 8) & 255) * q[z * 3 + 1] / 64.0f + 0.5f));
                    const uint32_t cb = (std::min)(255u, static_cast<uint32_t>((c & 255) * q[z * 3 + 2] / 64.0f + 0.5f));
                    o[x] = 0xFF000000u | (cr << 16) | (cg << 8) | cb;
                }
            }
        }
        if (okO) out->UnlockRect(0);
        if (okP) UnlockTexels(paint);
        if (okR) UnlockTexels(rest);
        if (!(okR && okP && okO)) { out->Release(); out = nullptr; }
    }
    s_merged[key] = BakeEntry{out, GetTickCount64()};
    static int logged = 0;
    if (logged++ < 40) Log("models: identity figure pair merged for Remix: %s + %s, top x %.2f,%.2f,%.2f bottom x %.2f,%.2f,%.2f -> %s", mesh.texture.c_str(),
                           paintFile.c_str(), q[0] / 64.0f, q[1] / 64.0f, q[2] / 64.0f, q[3] / 64.0f, q[4] / 64.0f, q[5] / 64.0f, out ? "ok" : "failed");
    return out;
}

// FIX-REMIX-3 (remix-figure-baked-textures-miss-layer-prims): the merged and tint-baked copies above
// are new textures with new hashes, so the gta2hd layer's prims (keyed on the textures as uploaded:
// XXH3-64 of mip 0, model_store BaseTextureFor) never replaced them and every figure path traced with
// the legacy material: flat roughness, no cloth or skin normals. The layer's pair prim for a figure
// (tools/remix_model_materials.py) already carries the whole body: albedo = the rest texels plus the
// untinted paint texels, opaque, and the maps per texel. So where the layer has a prim for a figure's
// rest texture, the rest mesh is drawn with that texture, unmodified, and the record's tints go on as
// the stage-1 texture factor (which Remix applies: rtx.enableMultiStageTextureFactorBlending, proven on
// car paint), each zone in its own draw over its own triangles (the paint meshes' triangles, matched by
// UV): skin and hair untinted, the top in the shirt's tint, the bottom in the trousers'. The draws cover
// disjoint triangles, so Remix still sees one draw per surface (the duplicate rule that hid the clothing).
// The merged bake stays for a texture without a prim (no layer installed, a model the layer lacks).
// The plain renderer never comes here (g_bakeTints is on only under the Remix API).
// GTA2DX9_REMIX_LAYER_TINT=0 keeps the merged bake everywhere (A/B).
namespace {
std::unordered_set<uint64_t> g_layerPrims;
bool g_layerPrimsRead = false;
int g_layerTint = -1;

void ReadLayerPrims() {
    g_layerPrimsRead = true;
    char env[8] = {};
    g_layerTint = GetEnvironmentVariableA("GTA2DX9_REMIX_LAYER_TINT", env, sizeof env) && env[0] == '0' ? 0 : 1;
    // The layer's own material list: every `over "mat_<16 hex digits>"` prim in mod.usda (the file Remix reads;
    // model_prims.txt is only the build tool's list of its own prims, and a probe layer has none).
    char path[MAX_PATH] = "";
    GetModuleFileNameA(nullptr, path, MAX_PATH);
    char* slash = strrchr(path, '\\');
    strcpy(slash ? slash + 1 : path, "rtx-remix\\mods\\gta2hd\\mod.usda");
    FILE* f = fopen(path, "rb");
    if (!f) {
        Log("models: Remix layer: no %s, figures keep the merged bake (no layer materials)", path);
        return;
    }
    std::string text;
    char chunk[65536];
    size_t n;
    while ((n = fread(chunk, 1, sizeof chunk, f)) > 0) text.append(chunk, n);
    fclose(f);
    for (size_t at = text.find("\"mat_"); at != std::string::npos; at = text.find("\"mat_", at + 5)) {
        if (at + 5 + 16 >= text.size() || text[at + 5 + 16] != '"') continue;
        const std::string hex = text.substr(at + 5, 16);
        char* end = nullptr;
        const unsigned long long h = strtoull(hex.c_str(), &end, 16);
        if (end == hex.c_str() + 16) g_layerPrims.insert(static_cast<uint64_t>(h));
    }
    Log("models: Remix layer: %zu material prims (%s); figures with a prim are drawn with their own texture and the "
        "record's tints as a factor%s", g_layerPrims.size(), path, g_layerTint ? "" : " - OFF (GTA2DX9_REMIX_LAYER_TINT=0)");
}
}  // namespace

bool LayerPrimFor(IDirect3DDevice9* device, const std::string& file) {
    if (!g_bakeTints) return false;
    if (!g_layerPrimsRead) ReadLayerPrims();
    if (!g_layerTint || g_layerPrims.empty()) return false;
    static std::map<std::string, bool> s_known;
    auto it = s_known.find(file);
    if (it != s_known.end()) return it->second;
    bool yes = false;
    uint64_t h = 0;
    IDirect3DTexture9* t = BaseTextureFor(device, file);
    D3DSURFACE_DESC desc;
    D3DLOCKED_RECT lr;
    if (t && SUCCEEDED(t->GetLevelDesc(0, &desc)) && desc.Format == D3DFMT_A8R8G8B8 &&
        LockTexels(t, &lr)) {
        const size_t row = static_cast<size_t>(desc.Width) * 4;
        std::vector<uint8_t> pixels(row * desc.Height);
        for (UINT y = 0; y < desc.Height; ++y) memcpy(&pixels[y * row], static_cast<const uint8_t*>(lr.pBits) + y * lr.Pitch, row);
        UnlockTexels(t);
        h = XXH3_64bits(pixels.data(), pixels.size());
        yes = g_layerPrims.count(h) != 0;
    }
    s_known[file] = yes;
    static int logged = 0;
    if (logged++ < 60) Log("models: Remix layer prim for %s (0x%016llX): %s", file.c_str(), static_cast<unsigned long long>(h),
                           yes ? "yes, layer material + tint factor" : "no, merged bake");
    return yes;
}

// The rest mesh's triangles grouped by what their texels are: [skin: the rest's own texels only][top cloth, or the
// one paint tint][bottom cloth][mixed]. Which paint mesh (zone) a triangle belongs to is matched by its UVs (the paint
// half shares the rest's UV layout); whether it is cloth is read from the texels it covers, because a paint mesh
// covers whole limbs (hands included) and the cloth / skin edge runs through its triangles: a triangle whose texels
// are nearly all one kind (98 %) takes that bucket, one that straddles an edge takes the kind covering more of it
// (or, as an A/B, the "mixed" bucket drawn with the per-texel merged bake). out/fr3_noon1: with whole paint
// triangles tinted, hands came out in the shirt's colour.
struct FigureZoneSplit {
    IDirect3DIndexBuffer9* ib = nullptr;
    std::vector<uint32_t> idx;
    UINT start[4] = {0, 0, 0, 0}, count[4] = {0, 0, 0, 0};   // in triangles
    bool failed = false;
};

const FigureZoneSplit* FigureZoneSplitFor(IDirect3DDevice9* device, const Model& model, const ModelMesh& mesh) {
    static std::map<std::pair<const Model*, const ModelMesh*>, FigureZoneSplit> s_splits;
    static IDirect3DDevice9* s_device = nullptr;
    if (s_device != device) {
        for (auto& e : s_splits) if (e.second.ib) e.second.ib->Release();
        s_splits.clear();
        s_device = device;
    }
    auto found = s_splits.find({&model, &mesh});
    if (found != s_splits.end()) return found->second.failed ? nullptr : &found->second;
    FigureZoneSplit& z = s_splits[{&model, &mesh}];
    const std::string paintFile = mesh.texture.substr(0, mesh.texture.size() - 4) + "_paint.tga";
    const bool zones = model.pedZones;
    using Key = std::array<int32_t, 6>;
    auto keyOf = [](const ModelMesh& m, size_t t) {
        std::array<std::pair<int32_t, int32_t>, 3> uv;
        for (int k = 0; k < 3; ++k) {
            const ModelVertex& v = m.vertices[m.indices[t + k]];
            uv[k] = {static_cast<int32_t>(std::lround(v.u * 8192.0f)), static_cast<int32_t>(std::lround(v.v * 8192.0f))};
        }
        std::sort(uv.begin(), uv.end());
        return Key{uv[0].first, uv[0].second, uv[1].first, uv[1].second, uv[2].first, uv[2].second};
    };
    std::map<Key, uint8_t> zoneOf;
    for (const ModelNode& node : model.nodes) {
        if (node.mesh < 0 || node.mesh >= static_cast<int>(model.meshes.size())) continue;
        const ModelMesh& pm = model.meshes[node.mesh];
        if (pm.texture != paintFile) continue;
        const uint8_t zone = zones && strstr(node.name, "#pb") ? 2 : 1;
        for (size_t t = 0; t + 2 < pm.indices.size(); t += 3) zoneOf.emplace(keyOf(pm, t), zone);
    }
    // The two halves' alpha (opaque: >= 128), as uploaded.
    auto alphaOf = [&](const std::string& file, int* w, int* h) {
        std::vector<uint8_t> a;
        IDirect3DTexture9* t = BaseTextureFor(device, file);
        D3DSURFACE_DESC d;
        D3DLOCKED_RECT lr;
        if (t && SUCCEEDED(t->GetLevelDesc(0, &d)) && d.Format == D3DFMT_A8R8G8B8 && LockTexels(t, &lr)) {
            *w = static_cast<int>(d.Width); *h = static_cast<int>(d.Height);
            a.resize(static_cast<size_t>(*w) * *h);
            for (int y = 0; y < *h; ++y) {
                const uint32_t* r = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(lr.pBits) + y * lr.Pitch);
                for (int x = 0; x < *w; ++x) a[static_cast<size_t>(y) * *w + x] = (r[x] >> 24) >= 128;
            }
            UnlockTexels(t);
        }
        return a;
    };
    int rw = 0, rh = 0, pw = 0, ph = 0;
    const std::vector<uint8_t> restA = alphaOf(mesh.texture, &rw, &rh), paintA = alphaOf(paintFile, &pw, &ph);
    const bool texels = !restA.empty() && rw == pw && rh == ph;
    // Cloth and skin texels under a triangle (UV space; its centroid when it covers no texel centre).
    auto census = [&](size_t t, int* skin, int* cloth) {
        *skin = *cloth = 0;
        if (!texels) return;
        float px[3], py[3];
        for (int k = 0; k < 3; ++k) {
            const ModelVertex& v = mesh.vertices[mesh.indices[t + k]];
            px[k] = (v.u - std::floor(v.u)) * rw; py[k] = (v.v - std::floor(v.v)) * rh;
        }
        auto at = [&](int x, int y) {
            x = (std::max)(0, (std::min)(rw - 1, x)); y = (std::max)(0, (std::min)(rh - 1, y));
            const size_t i = static_cast<size_t>(y) * rw + x;
            if (paintA[i] && !restA[i]) ++*cloth; else if (restA[i]) ++*skin;
        };
        const float d = (py[1] - py[2]) * (px[0] - px[2]) + (px[2] - px[1]) * (py[0] - py[2]);
        if (std::fabs(d) > 1e-6f) {
            const int x0 = static_cast<int>(std::floor((std::min)({px[0], px[1], px[2]})));
            const int x1 = static_cast<int>(std::ceil((std::max)({px[0], px[1], px[2]})));
            const int y0 = static_cast<int>(std::floor((std::min)({py[0], py[1], py[2]})));
            const int y1 = static_cast<int>(std::ceil((std::max)({py[0], py[1], py[2]})));
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x) {
                    const float cx = x + 0.5f, cy = y + 0.5f;
                    const float a = ((py[1] - py[2]) * (cx - px[2]) + (px[2] - px[1]) * (cy - py[2])) / d;
                    const float b = ((py[2] - py[0]) * (cx - px[2]) + (px[0] - px[2]) * (cy - py[2])) / d;
                    if (a >= -0.02f && b >= -0.02f && 1.0f - a - b >= -0.02f) at(x, y);
                }
        }
        if (*skin + *cloth == 0) at(static_cast<int>((px[0] + px[1] + px[2]) / 3.0f), static_cast<int>((py[0] + py[1] + py[2]) / 3.0f));
    };
    // A triangle on a cloth / skin edge, or one holding an untinted detail inside the cloth (a zip, a print), takes
    // the prim and the tint of the kind that covers more of it: one material over the whole figure. Drawn instead
    // with the merged bake (GTA2DX9_REMIX_FIGURE_EDGES=bake) its colours are exact per texel, but its legacy material
    // next to the prim's made a visible patchwork of triangles on busy clothes (out/fr3_noon2, a grey hoodie).
    static int edgeBakeEnv = -1;
    if (edgeBakeEnv < 0) { char v[16] = {}; edgeBakeEnv = GetEnvironmentVariableA("GTA2DX9_REMIX_FIGURE_EDGES", v, sizeof v) && !strcmp(v, "bake") ? 1 : 0; }
    const bool edgeBake = edgeBakeEnv == 1;
    std::vector<uint32_t> bucket[4];
    for (size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
        auto it = zoneOf.find(keyOf(mesh, t));
        int b = it == zoneOf.end() ? 0 : it->second;
        if (b != 0 && texels) {
            int skin = 0, cloth = 0;
            census(t, &skin, &cloth);
            const int all = skin + cloth;
            if (all > 0 && skin * 50 <= all) b = it->second;          // cloth (98 %)
            else if (all > 0 && cloth * 50 <= all) b = 0;             // skin under a paint triangle (hands, neck)
            else if (!edgeBake) b = cloth >= skin ? it->second : 0;   // straddles an edge: the kind that covers more of it
            else b = 3;                                               // straddles an edge: the merged bake (A/B)
        } else if (b != 0) {
            b = 3;   // no texels to read: the bake, which is exact
        }
        bucket[b].insert(bucket[b].end(), mesh.indices.begin() + t, mesh.indices.begin() + t + 3);
    }
    UINT at = 0;
    for (int b = 0; b < 4; ++b) {
        z.start[b] = at;
        z.count[b] = static_cast<UINT>(bucket[b].size() / 3);
        at += z.count[b];
        z.idx.insert(z.idx.end(), bucket[b].begin(), bucket[b].end());
    }
    const UINT bytes = static_cast<UINT>(z.idx.size() * sizeof(uint32_t));
    void* data = nullptr;
    if (bytes && SUCCEEDED(device->CreateIndexBuffer(bytes, D3DUSAGE_WRITEONLY, D3DFMT_INDEX32, D3DPOOL_MANAGED, &z.ib, nullptr)) &&
        SUCCEEDED(z.ib->Lock(0, bytes, &data, 0)) && data) {
        memcpy(data, z.idx.data(), bytes);
        z.ib->Unlock();
    } else if (z.ib) {
        z.ib->Release();
        z.ib = nullptr;
    }
    static int logged = 0;
    if (logged++ < 60) Log("models: figure zones for Remix: %s %s: %u skin, %u %s, %u bottom, %u on a cloth/skin edge (merged bake) "
                           "triangles (%zu paint triangles matched)", model.name.c_str(), mesh.texture.c_str(), z.count[0], z.count[1],
                           zones ? "top" : "tinted", z.count[2], z.count[3], zoneOf.size());
    if (zoneOf.empty() || !z.ib) z.failed = true;   // nothing matched, or no buffer: the merged bake instead
    return z.failed ? nullptr : &z;
}

void ModelSetPlayerTextures(bool on) { g_playerTextures = on; }

bool ModelPrepareOneTexture(IDirect3DDevice9* device, const Model& model) {
    for (const ModelMesh& mesh : model.meshes) {
        if (mesh.texture.empty() || g_textures.count(mesh.texture)) continue;
        TextureFor(device, mesh.texture);
        return true;
    }
    return false;
}
int ModelPrepareOneTextureRead(IDirect3DDevice9* device, const Model& model) {
    bool waiting = false;
    for (const ModelMesh& mesh : model.meshes) {
        if (mesh.texture.empty() || g_textures.count(mesh.texture)) continue;
        // a file the reader thread has not brought yet (a made texture, "doortrim|card", "wreck|...", is never read)
        if (mesh.texture.find('|') == std::string::npos && !PrefetchReady(mesh.texture)) { PrefetchUrgent(mesh.texture); waiting = true; continue; }
        TextureFor(device, mesh.texture);
        return 1;
    }
    return waiting ? -1 : 0;
}

// QA5090-HITCH4: the first-use budget a frame, shared by the car bodies (HullMayShow) and the pedestrian figures:
// textures, buffers and Remix figure bakes made ahead of a first draw.
namespace {
uint32_t g_firstUseFrame = 0;
double g_firstUseLeft = 0.0;
}  // namespace
double ModelFirstUseLeft(uint32_t frame) {
    if (frame != g_firstUseFrame) { g_firstUseFrame = frame; g_firstUseLeft = kModelFirstUseMsPerFrame; }
    return g_firstUseLeft;
}
void ModelFirstUseSpend(double ms) { g_firstUseLeft -= ms; }
bool ModelFirstUseHoldOn() {   // QA5090-HITCH5: GTA2DX9_FIRST_USE_HOLD=0: no car or person held (made at its first draw, as before)
    static const int on = [] { char v[8] = {}; return GetEnvironmentVariableA("GTA2DX9_FIRST_USE_HOLD", v, sizeof v) && v[0] == '0' ? 0 : 1; }();
    return on != 0;
}

// QA5090-HITCH4: one item of a figure's first draw made now, under the tints and texture swaps the caller has set
// (ModelSetBakeTints / ModelSetZoneTints / ModelSetPaintTint / ModelSetTextureSwaps, as its draw will): a texture
// (the swapped name; a file the reader has not brought is asked for urgently and waited for unless `force`), a mesh's
// buffers, or under Remix the identity pair's merged bake for these tints (~11 ms each on the 5090: the "merged tint
// bake" every new person cost at its first draw). 1 one item made, 0 all there, -1 waiting on the reader.
int ModelFigurePrepareOne(IDirect3DDevice9* device, const Model& model, bool force) {
    bool waiting = false;
    for (const ModelMesh& mesh : model.meshes) {
        if (mesh.texture.empty()) continue;
        const std::string* file = &mesh.texture;
        for (int i = 0; i < g_swapN; ++i) if (g_swapFrom[i] == mesh.texture) { file = &g_swapTo[i]; break; }
        if (g_textures.count(*file)) continue;
        if (!force && file->find('|') == std::string::npos && !PrefetchReady(*file)) { PrefetchUrgent(*file); waiting = true; continue; }
        TextureFor(device, mesh.texture);
        return 1;
    }
    if (waiting) return -1;
    int made = 0;
    ModelPrepareBuffers(device, model, 1, &made);
    if (made) return 1;
    if (g_bakeTints) {
        // the bakes ModelDraw would make for these tints, in its order: the pair's merged texture, else a zone's or the
        // paint's tint bake (when no layer prim carries the tint as a factor)
        for (size_t i = 0; i < model.nodes.size(); ++i) {
            const int mi = model.nodes[i].mesh;
            if (mi < 0 || mi >= static_cast<int>(model.meshes.size())) continue;
            const ModelMesh& mesh = model.meshes[mi];
            if (mesh.indices.size() < 3 || FigurePairPaintSkipped(model, mesh)) continue;
            auto bake = [&](auto&& make) {
                g_bakeProbe = true; g_bakeWouldMake = false;
                IDirect3DTexture9* got = make();
                g_bakeProbe = false;
                if (g_bakeWouldMake) {
                    make();
                    g_bakeProbe = true; g_bakeWouldMake = false;   // QA5090-HITCH5: made, or refused (cache full of
                    make();                                        // bakes in use: the draw falls back, nothing to wait for)
                    g_bakeProbe = false;
                    return g_bakeWouldMake ? 0 : 1;
                }
                return got ? 2 : 0;
            };
            int r = g_paintRests.count(mesh.texture) ? bake([&] { return FigurePairMerged(device, model, mesh); }) : 0;
            if (r == 1) return 1;
            if (r == 2) continue;
            if (g_zoneOn && model.pedZones) {
                const char* nn = model.nodes[i].name;
                const int zone = strstr(nn, "#pt") ? 0 : strstr(nn, "#pb") ? 1
                               : (g_zoneHair && mesh.texture.find("_opacity") != std::string::npos) ? 2 : -1;
                if (zone >= 0 && !LayerPrimFor(device, mesh.texture) && bake([&] { return BakedTint(device, mesh.texture, g_zoneTint[zone]); }) == 1) return 1;
            } else if (g_paintTintOn && mesh.texture.find("_paint") != std::string::npos && !LayerPrimFor(device, mesh.texture)) {
                if (bake([&] { return BakedTint(device, mesh.texture, g_paintTint); }) == 1) return 1;
            }
        }
    }
    return 0;
}

void ModelSetPaintTint(const float* rgb) {
    g_paintTintOn = rgb != nullptr;
    if (rgb) for (int i = 0; i < 3; ++i) g_paintTint[i] = (std::max)(0.0f, (std::min)(2.0f, rgb[i]));
}

// FIX-REMIX-MATERIALS-5 (ptrx6-remix-third-white-sedan-chalky): the plain renderer multiplies the sRGB
// texel by the paint tint (stage 1: MODULATE2X of a factor of tint / 2). How RTX Remix applies the stage-1
// factor to its linear albedo is measured with [devtools] remix_tint_mode (re-read once a second, Remix only):
// 0 the plain renderer's factor, 1 the factor at full scale (tint x 255: right when Remix decodes the factor
// as an sRGB colour and drops the 2X), 2 the tint to the 2.2 power at half scale (right when it keeps the
// 2X and takes the factor as linear).
namespace {
char g_modelDevIni[MAX_PATH] = {};
int g_remixTintMode = 1;
bool g_remixTintRest = true;
DWORD g_remixTintReadAt = 0;
}
void ModelSetDevIni(const char* ini) {
    if (ini) { strncpy(g_modelDevIni, ini, sizeof(g_modelDevIni) - 1); g_modelDevIni[sizeof(g_modelDevIni) - 1] = 0; }
}
// VEHICLE-ART-28: the kit bodies' glass by day. Their "_glass" panes are a dark tint (30,38,46 at alpha ~0.6-0.75)
// lit like paint: a vertical pane comes out ~(14,17,21) over a near-black cabin, so cabins and the limousines' long
// glasshouses read as black bands next to the x4 sprite's grey glass (~(52,50,56)). A pane by day is mostly the
// sky it reflects: [devtools] glass_lift adds that reflection, in percent of the renderer's time-of-day ambient
// (car_bodies' D3DRS_AMBIENT, 0x5A x the hour's tint: it fades by itself at dusk and night); glass_alpha scales the
// pane's opacity in percent (lower: more of the seat rows behind it). Plain renderer only (Remix draws its own glass
// material). Re-read once a second.
int g_glassLift = 70, g_glassAlpha = 100;
// VEHICLE-ART-29: the cabin seen through the kit glass. With the lift the panes reached the sprites' glass grey but
// the cabin behind them stayed near-black: the pane's own opacity (tex_glass alpha ~0.76) let ~a quarter of a cabin
// through, and that cabin is "interior_dark" (12,12,12) lit like paint. Two fixes, one key each:
// - glass_see (percent, 100 = the old SRCALPHA blend): the pane is drawn premultiplied (ONE, INVSRCALPHA), its
//   transmission set by its opacity x glass_see and its sky reflection (the lift) added on top at full weight, so a
//   clearer pane shows the cabin without losing the grey of the reflection (real side glass passes ~70-80 %).
// - cabin_lift (percent of the time-of-day ambient, 0 = off): the light coming in through the glasshouse, added to
//   the "_interior" / "_seat" surfaces (lit like paint they had only the hull's outside lighting): seats, dash and the
//   far side's trim read as a lit space by day and fade with the ambient at dusk and night. No new geometry.
int g_glassSee = 45, g_cabinLift = 90;
// cabin_cull: the kit bodies' cabin is a closed inner shell ("interior_dark", the body inset ~6 cm, outward normals)
// and the cars draw with culling off, so the shell's near wall stood between the glass and the seats: the window
// showed a flat dark wall whatever the pane did. 1 culls the shell's faces that look toward the eye (its winding
// read from the world matrix's handedness, so mirrored placements keep it), leaving the far wall's inside, the seats
// and the dash; 2 the opposite winding (a probe); 0 = as before.
int g_cabinCull = 1;
// VEHICLE-ART-30 liner_see: 0 (default) leaves the liner bodies (000/013/014/016/047/083) out of glass_see, cabin_lift
// and cabin_cull (see ModelDrawBlend); 1 treats them like the other kit bodies (A/B).
int g_linerSee = 0;
// VEHICLE-ART-30 glass_tint: the premultiplied pane's reflection is the neutral ambient x glass_lift, and with the
// lit pane scaled by its opacity x glass_see the tex_glass blue was nearly gone (ART-29 residual). glass_tint (percent,
// 0 = neutral) scales the reflection's red / green / blue by (1 - 0.06t, 1 - 0.03t, 1 + 0.06t), t = tint / 100.
int g_glassTint = 200;
int g_glassPremulCaps = -1;
DWORD g_glassLiftReadAt = 0;
static bool GlassLiftOn() {
    if (g_modelDevIni[0]) {
        const DWORD now = GetTickCount();
        if (g_glassLiftReadAt == 0 || now - g_glassLiftReadAt > 1000) {
            g_glassLiftReadAt = now ? now : 1;
            const int lift = GetPrivateProfileIntA("devtools", "glass_lift", 70, g_modelDevIni);
            const int alpha = GetPrivateProfileIntA("devtools", "glass_alpha", 100, g_modelDevIni);
            const int see = GetPrivateProfileIntA("devtools", "glass_see", 45, g_modelDevIni);
            const int cabin = GetPrivateProfileIntA("devtools", "cabin_lift", 90, g_modelDevIni);
            const int ccull = GetPrivateProfileIntA("devtools", "cabin_cull", 1, g_modelDevIni);
            if (ccull != g_cabinCull) Log("models: kit cabin cull %d", ccull);
            g_cabinCull = (std::max)(0, (std::min)(ccull, 2));
            const int liner = GetPrivateProfileIntA("devtools", "liner_see", 0, g_modelDevIni);
            if (liner != g_linerSee) Log("models: kit glass on liner bodies %d", liner);
            g_linerSee = liner;
            const int tint = GetPrivateProfileIntA("devtools", "glass_tint", 200, g_modelDevIni);
            if (tint != g_glassTint) Log("models: kit glass tint %d %%", tint);
            g_glassTint = (std::max)(0, (std::min)(tint, 300));
            if (lift != g_glassLift || alpha != g_glassAlpha || see != g_glassSee || cabin != g_cabinLift)
                Log("models: kit glass lift %d %%, alpha %d %%, see %d %%, cabin lift %d %%", lift, alpha, see, cabin);
            g_glassLift = (std::max)(0, (std::min)(lift, 400));
            g_glassAlpha = (std::max)(0, (std::min)(alpha, 100));
            g_glassSee = (std::max)(0, (std::min)(see, 100));
            g_cabinLift = (std::max)(0, (std::min)(cabin, 400));
        }
    }
    return (g_glassLift != 0 || g_glassAlpha != 100 || g_glassSee != 100 || g_cabinLift != 0 || g_cabinCull != 0) && !RemixApiAvailable();
}
int ModelCabinLiftPercent() { return GlassLiftOn() ? g_cabinLift : 0; }
// VEHICLE-ART-29: a kit body's cabin surfaces (seats, dash, the inner shell).
static bool CarCabinTexture(const std::string& file) {
    // Not the light "interior_liner" of 000/013/014/016/047/083 (117,110,97 with normals leaning up, already made to read
    // through the glass): lifted it went near white and the panes read milky (out/va29_t3, va29_r0).
    return CarTextureName(file) && (g_linerSee != 0 || file.find("_liner") == std::string::npos) &&
           (file.find("_interior") != std::string::npos || file.find("_seat") != std::string::npos);
}
static bool GlassPremulCaps(IDirect3DDevice9* device) {
    if (g_glassPremulCaps < 0) {
        D3DCAPS9 caps = {};
        g_glassPremulCaps = SUCCEEDED(device->GetDeviceCaps(&caps)) && (caps.TextureOpCaps & D3DTEXOPCAPS_MULTIPLYADD) &&
                            caps.MaxTextureBlendStages >= 3 ? 1 : 0;
        Log("models: kit glass premultiplied blend %s (MULTIPLYADD %d)", g_glassPremulCaps ? "available" : "not available",
            (caps.TextureOpCaps & D3DTEXOPCAPS_MULTIPLYADD) ? 1 : 0);
    }
    return g_glassPremulCaps == 1;
}
static DWORD PaintFactor(const float* t) {
    const bool remix = RemixApiAvailable();
    static bool s_logged = false;
    if (!s_logged) { s_logged = true; Log("models: paint factor in use (Remix %d, devtools ini %s)", remix ? 1 : 0, g_modelDevIni[0] ? "set" : "unset"); }
    if (remix && g_modelDevIni[0]) {
        const DWORD now = GetTickCount();
        if (g_remixTintReadAt == 0 || now - g_remixTintReadAt > 1000) {
            g_remixTintReadAt = now ? now : 1;
            const int mode = GetPrivateProfileIntA("devtools", "remix_tint_mode", 1, g_modelDevIni);
            if (mode != g_remixTintMode) Log("models: Remix paint factor mode %d", mode);
            g_remixTintMode = mode;
            const bool rest = GetPrivateProfileIntA("devtools", "remix_tint_rest", 1, g_modelDevIni) != 0;
            if (rest != g_remixTintRest) Log("models: Remix tint on the rest half %s", rest ? "on" : "off");
            g_remixTintRest = rest;
        }
    }
    const int mode = remix ? g_remixTintMode : 0;
    DWORD out = 0xFF000000u;
    for (int k = 0; k < 3; ++k) {
        float v = (std::max)(0.0f, (std::min)(2.0f, t[k]));
        float b = v * 127.5f;
        if (mode == 1) b = (std::min)(255.0f, v * 255.0f);
        else if (mode == 2) b = (std::min)(255.0f, std::pow(v, 2.2f) * 127.5f);
        out |= static_cast<DWORD>(b) << (16 - 8 * k);
    }
    return out;
}

std::map<std::string, const Model*> g_propMerged;   // role -> the merged copy (MergeStatic)

// A rigid, unanimated model as one mesh per texture, its node transforms baked into the
// vertices: the same triangles, the same picture, but a street lamp is 2 draws instead of
// 8 and a hydrant 2-3 instead of 20 (PERF-2: props were ~800 of ~1550 draw calls a frame).
// Null when the model is skinned or animated, or merging would not save a draw.
const Model* MergeStatic(const Model& model) {
    if (model.skinned || !model.animations.empty() || model.animOwner >= 0) return nullptr;
    std::vector<gta2::Mat4> worlds;
    ModelRestNodeWorlds(model, &worlds);
    Model merged;
    merged.name = model.name + "#merged";
    merged.boundsMin = model.boundsMin;
    merged.boundsMax = model.boundsMax;
    merged.forward = model.forward;
    for (int k = 0; k < 3; ++k) merged.paintRgb[k] = model.paintRgb[k];
    merged.splitPaint = model.splitPaint;
    std::map<std::string, size_t> byTexture;
    size_t drawsBefore = 0;
    for (size_t i = 0; i < model.nodes.size(); ++i) {
        const int mi = model.nodes[i].mesh;
        if (mi < 0 || mi >= static_cast<int>(model.meshes.size())) continue;
        const ModelMesh& src = model.meshes[mi];
        if (src.indices.size() < 3) continue;
        ++drawsBefore;
        auto at = byTexture.find(src.texture);
        if (at == byTexture.end()) {
            at = byTexture.emplace(src.texture, merged.meshes.size()).first;
            merged.meshes.emplace_back();
            merged.meshes.back().texture = src.texture;
        }
        ModelMesh& dst = merged.meshes[at->second];
        const gta2::Mat4& w = worlds[i];
        const uint32_t base = static_cast<uint32_t>(dst.vertices.size());
        for (const ModelVertex& v : src.vertices) {
            ModelVertex o = v;
            o.x = v.x * w.m[0][0] + v.y * w.m[1][0] + v.z * w.m[2][0] + w.m[3][0];
            o.y = v.x * w.m[0][1] + v.y * w.m[1][1] + v.z * w.m[2][1] + w.m[3][1];
            o.z = v.x * w.m[0][2] + v.y * w.m[1][2] + v.z * w.m[2][2] + w.m[3][2];
            float nx = v.nx * w.m[0][0] + v.ny * w.m[1][0] + v.nz * w.m[2][0];
            float ny = v.nx * w.m[0][1] + v.ny * w.m[1][1] + v.nz * w.m[2][1];
            float nz = v.nx * w.m[0][2] + v.ny * w.m[1][2] + v.nz * w.m[2][2];
            const float n = std::sqrt(nx * nx + ny * ny + nz * nz);
            if (n > 1e-8f) { nx /= n; ny /= n; nz /= n; }
            o.nx = nx; o.ny = ny; o.nz = nz;
            dst.vertices.push_back(o);
        }
        for (uint32_t idx : src.indices) dst.indices.push_back(base + idx);
    }
    if (merged.meshes.empty() || merged.meshes.size() >= drawsBefore) return nullptr;
    for (size_t mi = 0; mi < merged.meshes.size(); ++mi) {
        ModelNode node = {};
        snprintf(node.name, sizeof node.name, "merged%zu", mi);
        node.parent = -1;
        node.rotation[3] = 1.0f;
        node.scale = {1.0f, 1.0f, 1.0f};
        node.mesh = static_cast<int>(mi);
        merged.nodes.push_back(node);
    }
    Log("models: prop %s merged for drawing, %zu draws -> %zu", model.name.c_str(), drawsBefore, merged.meshes.size());
    return ModelRegisterDerived(std::move(merged));
}

void MergeProps() {
    for (const auto& role : g_props) {
        auto m = g_byName.find(role.second);
        if (m == g_byName.end()) continue;
        if (const Model* merged = MergeStatic(g_models[m->second])) g_propMerged[role.first] = merged;
    }
}

const Model* ModelForProp(const char* role) {
    auto merged = g_propMerged.find(role);
    if (merged != g_propMerged.end()) return merged->second;
    auto it = g_props.find(role);
    if (it == g_props.end()) return nullptr;
    auto m = g_byName.find(it->second);
    return m == g_byName.end() ? nullptr : &g_models[m->second];
}

const Model* ModelByName(const char* name) {
    auto m = g_byName.find(name ? name : "");
    return m == g_byName.end() ? nullptr : &g_models[m->second];
}
const char* ModelsFolder() { return g_folder.c_str(); }

void SetMapLamps(const std::vector<gta2::Vec3>& lamps) { g_mapLamps = lamps; g_mapLampPosts.clear(); }
const std::vector<gta2::Vec3>& MapLamps() { return g_mapLamps; }
void SetMapLampPosts(const std::vector<gta2::Vec3>& posts) { g_mapLampPosts = posts; }
const std::vector<gta2::Vec3>& MapLampPosts() { return g_mapLampPosts; }

bool LampPostScale(const Model& lamp, float lampY, float floor, float* scale) {
    // A GTA2 street lamp sits well above the road; the post stands under it, its
    // top a little over the lamp (the lamp is the bulb inside the lantern).
    const float above = lampY - floor;
    if (above > 3.5f || above < 0.3f) return false;
    *scale = (above + 0.3f) / (std::max)(lamp.Height(), 0.1f);
    return true;
}

bool LampPostHead(const Model& lamp, const gta2::Vec3& at, float floor, LampHead* out) {
    // The lantern of the lamp model, in its own space, measured once. tools/gen_objects.py
    // build_lamp writes the post (with the dish, roof and bulb on its atlas) and then the
    // glass: two meshes, the glass the second. Anything else has no lantern to speak of.
    struct Lantern { bool valid = false; float cx = 0, cy = 0, cz = 0, radius = 0, dishBottom = 0; };
    static const Model* s_model = nullptr;
    static Lantern s_lantern;
    if (s_model != &lamp) {
        s_model = &lamp;
        s_lantern = Lantern();
        std::vector<gta2::Mat4> worlds;
        NodeWorlds(lamp, nullptr, 0.0f, &worlds);
        auto posed = [&](int meshIndex, std::vector<gta2::Vec3>* pts) {
            for (size_t i = 0; i < lamp.nodes.size(); ++i) {
                if (lamp.nodes[i].mesh != meshIndex || lamp.meshes[meshIndex].skin >= 0) continue;
                const gta2::Mat4& w = worlds[i];
                for (const ModelVertex& v : lamp.meshes[meshIndex].vertices) {
                    pts->push_back({v.x * w.m[0][0] + v.y * w.m[1][0] + v.z * w.m[2][0] + w.m[3][0],
                                    v.x * w.m[0][1] + v.y * w.m[1][1] + v.z * w.m[2][1] + w.m[3][1],
                                    v.x * w.m[0][2] + v.y * w.m[1][2] + v.z * w.m[2][2] + w.m[3][2]});
                }
            }
        };
        std::vector<gta2::Vec3> glass, post;
        if (lamp.meshes.size() == 2) { posed(1, &glass); posed(0, &post); }
        if (!glass.empty() && !post.empty()) {
            gta2::Vec3 lo = glass[0], hi = glass[0];
            for (const gta2::Vec3& p : glass) {
                lo = {(std::min)(lo.x, p.x), (std::min)(lo.y, p.y), (std::min)(lo.z, p.z)};
                hi = {(std::max)(hi.x, p.x), (std::max)(hi.y, p.y), (std::max)(hi.z, p.z)};
            }
            Lantern l;
            l.cx = 0.5f * (lo.x + hi.x); l.cy = 0.5f * (lo.y + hi.y); l.cz = 0.5f * (lo.z + hi.z);
            l.radius = 0.5f * (std::min)(hi.x - lo.x, hi.z - lo.z);
            // The dish the glass stands on: the post's widest part just under the glass.
            l.dishBottom = lo.y;
            const float band = 0.1f * lamp.Height();
            for (const gta2::Vec3& p : post) {
                if (p.y < lo.y - band || p.y > lo.y) continue;
                if (std::hypot(p.x - l.cx, p.z - l.cz) < 0.5f * l.radius) continue;
                l.dishBottom = (std::min)(l.dishBottom, p.y);
            }
            l.valid = l.radius > 0.0f;
            s_lantern = l;
            Log("lamp post: lantern glass %.3f across at %.2f of %.2f, dish from %.2f", 2.0f * l.radius, l.cy,
                lamp.Height(), l.dishBottom);
        }
    }
    float scale = 0.0f;
    if (!s_lantern.valid || !LampPostScale(lamp, at.y, floor, &scale)) return false;
    // The draw: yaw 0 (DrawProps), the foot on the floor.
    const float base = floor - lamp.boundsMin.y * scale;
    out->centre = {at.x + s_lantern.cx * scale, base + s_lantern.cy * scale, at.z + s_lantern.cz * scale};
    out->glassRadius = s_lantern.radius * scale;
    out->dishBottom = base + s_lantern.dishBottom * scale;
    return true;
}

const Model* ModelForPedestrian() {
    auto it = g_byName.find(g_pedestrian);
    return it == g_byName.end() ? nullptr : &g_models[it->second];
}

static uint32_t ScrambleSeed(uint32_t seed) {
    seed ^= seed >> 16;
    seed *= 0x7feb352dU;
    seed ^= seed >> 15;
    seed *= 0x846ca68bU;
    seed ^= seed >> 16;
    return seed;
}

const Model* ModelForPedestrian(uint32_t seed, int remap) {
    static bool seen[65] = {};
    const int slot = remap >= 0 && remap < 64 ? remap : 64;
    if (remap >= 0 && remap < 64 && g_pedTypeByRemap[remap] >= 0) {
        const PedType& type = g_pedTypes[g_pedTypeByRemap[remap]];
        if (!type.models.empty()) {
            // FIX-FIGURE-6 (pm24: a gang of five, three with one head): dealt round the type's pool by
            // the seed (the game's ped id) instead of a hash of it. A gang or a queue is spawned
            // together, with consecutive ids, so its members now take the pool's avatars in turn (a
            // pool of three: at most two of five share a head); the type's own offset keeps two
            // types from starting on the same index. Scattered ids stay as mixed as before.
            const Model* model = &g_models[g_byName[type.models[(seed + ScrambleSeed(static_cast<uint32_t>(remap) + 1u)) % type.models.size()]]];
            if (!seen[slot]) { seen[slot] = true; Log("models: pedestrian remap %d -> type '%s' (first: %s%s)", remap, type.name.c_str(), model->name.c_str(), type.tint ? ", tinted" : ""); }
            return model;
        }
    }
    if (!seen[slot]) { seen[slot] = true; Log("models: pedestrian remap %d -> no type, plain list", remap); }
    return ModelForPedestrian(seed);
}

void PedRemapsSetPalettes(const std::vector<int>& physicalByRemap) {
    g_pedRemapByPalette.clear();
    for (size_t r = 0; r < physicalByRemap.size(); ++r)
        if (physicalByRemap[r] >= 0 && !g_pedRemapByPalette.count(physicalByRemap[r])) g_pedRemapByPalette[physicalByRemap[r]] = static_cast<int>(r);
    Log("models: %zu pedestrian remap palettes known", g_pedRemapByPalette.size());
}

int g_pedRemapOverride = -1;
void PedRemapOverride(int mode) { g_pedRemapOverride = mode; }
int PedRemapEffective(int remap, uint32_t seed) {
    if (g_pedRemapOverride >= 0 && g_pedRemapOverride < 64) return g_pedRemapOverride;
    if (g_pedRemapOverride == -2) {
        static const int kTyped[] = {0, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 22, 27, 52};
        return kTyped[ScrambleSeed(seed) % (sizeof(kTyped) / sizeof(kTyped[0]))];
    }
    return remap;
}

int PedRemapForPalette(int physicalPalette) {
    const auto it = g_pedRemapByPalette.find(physicalPalette);
    return it == g_pedRemapByPalette.end() ? -1 : it->second;
}

bool PedRemapTint(int remap, const Model& model, float rgb[3]) {
    if (remap < 0 || remap >= 64 || g_pedTypeByRemap[remap] < 0) return false;
    if (!g_pedTypes[g_pedTypeByRemap[remap]].tint) return false;
    const float* c = g_pedRemapColour[remap];
    if (c[0] + c[1] + c[2] < 1.0f) return false;
    for (int k = 0; k < 3; ++k) rgb[k] = (std::max)(0.0f, (std::min)(2.0f, c[k] / (std::max)(8.0f, model.paintRgb[k])));
    return true;
}

bool PedTypeBuild(int remap, float* scale, float* width) {
    *scale = *width = 1.0f;
    if (remap < 0 || remap >= 64 || g_pedTypeByRemap[remap] < 0) return false;
    const PedType& t = g_pedTypes[g_pedTypeByRemap[remap]];
    *scale = t.scale; *width = t.width;
    return t.scale != 1.0f || t.width != 1.0f;
}

bool PedRemapHasType(int remap) { return remap >= 0 && remap < 64 && g_pedTypeByRemap[remap] >= 0; }

void ModelSetTextureSwaps(const std::string* from, const std::string* to, int n) {
    g_swapFrom = from; g_swapTo = to; g_swapN = n > 0 ? n : 0;
}

int ModelHeadSwaps(const std::string& body, const Model** out, int max) {
    if (!g_headSwapPending.empty()) {
        for (const auto& p : g_headSwapPending) {
            const auto it = g_byName.find(p.second);
            if (it != g_byName.end()) g_headSwaps[p.first].push_back(&g_models[it->second]);
        }
        Log("models: %zu head-swap combinations on %zu bodies", g_headSwapPending.size(), g_headSwaps.size());
        g_headSwapPending.clear();
    }
    const auto it = g_headSwaps.find(body);
    if (it == g_headSwaps.end()) return 0;
    int n = 0;
    for (const Model* m : it->second) { if (n >= max) break; out[n++] = m; }
    return n;
}

bool ModelTextureFileExists(const std::string& file) {
    static std::map<std::string, bool> s_known;
    const auto it = s_known.find(file);
    if (it != s_known.end()) return it->second;
    const bool ok = GetFileAttributesA((g_folder + "\\" + file).c_str()) != INVALID_FILE_ATTRIBUTES;
    s_known[file] = ok;
    return ok;
}

const float* PedRemapOutfit(int remap) { return remap >= 0 && remap < 64 ? g_pedOutfit[remap] : nullptr; }

bool PedRemapIsCivilian(int remap) {
    if (!PedRemapHasType(remap)) return true;
    return g_pedTypes[g_pedTypeByRemap[remap]].name.compare(0, 8, "civilian") == 0;
}

bool PedZoneTints(int remap, const Model& model, float tints[3][3], bool* hairTint) {
    if (hairTint) *hairTint = false;
    if (!model.pedZones || remap < 0 || remap >= 64 || g_pedTypeByRemap[remap] < 0) return false;
    if (!g_pedTypes[g_pedTypeByRemap[remap]].tint) return false;
    const float* o = g_pedOutfit[remap];
    for (int z = 0; z < 2; ++z) {
        const float* want = o[z * 3] + o[z * 3 + 1] + o[z * 3 + 2] >= 1.0f ? o + z * 3 : model.zoneRgb[z];
        for (int k = 0; k < 3; ++k) tints[z][k] = (std::max)(0.0f, (std::min)(2.0f, want[k] / (std::max)(8.0f, model.zoneRef)));
    }
    // ASSET-PEDS-3 (qav14): the hair cards (_opacity) are never tinted on their own. Every Rocketbox
    // avatar paints its hair into the head map, which no tint reaches (the head is one texture with the
    // face); tinting the cards alone put the sprite's hair colour on the strands and eyelashes around a
    // head of the avatar's own hair: remaps 47-51's lilac grey (159,139,159) ringed f004's blonde bun
    // with a purple fringe. One head, one hair colour: the cards keep the avatar's own colour, as the
    // head map does. A sprite hair colour reaches an avatar through a baked variant whose head map
    // carries it (ASSET-PEDS-2: _hr, _hb, _k; tools/ped_identity/recolor_hair.py), not through this tint.
    const bool hair = false;
    for (int k = 0; k < 3; ++k) tints[2][k] = hair ? (std::max)(0.0f, (std::min)(2.0f, o[6 + k] / (std::max)(8.0f, model.zoneRgb[2][k]))) : 1.0f;
    if (hairTint) *hairTint = hair;
    return true;
}

const Model* ModelForPedestrian(uint32_t seed) {
    if (g_pedestrians.empty()) return nullptr;
    // Scramble the seed so near-by values (addresses, indices) spread out.
    seed ^= seed >> 16;
    seed *= 0x7feb352dU;
    seed ^= seed >> 15;
    seed *= 0x846ca68bU;
    seed ^= seed >> 16;
    return &g_models[g_byName[g_pedestrians[seed % g_pedestrians.size()]]];
}

// Where ModelDraw's time goes this frame: node worlds + posing (skinning),
// buffer fills (a skinned mesh's pose written to its managed buffer), the whole
// of ModelDraw; then counts of draws and skinned draws.
double g_modelStats[6] = {};
LARGE_INTEGER g_modelFreq = {};
double ModelMs(const LARGE_INTEGER& a, const LARGE_INTEGER& b) {
    if (!g_modelFreq.QuadPart) QueryPerformanceFrequency(&g_modelFreq);
    return 1000.0 * static_cast<double>(b.QuadPart - a.QuadPart) / static_cast<double>(g_modelFreq.QuadPart);
}
int g_newPosesThisFrame = 0;   // see PoseFor
void ModelsBeginFrame() { g_drawn = 0; g_newPosesThisFrame = 0; for (double& v : g_modelStats) v = 0.0; }

size_t g_warmCursor = 0;
std::vector<std::string> g_warmList;

// Binds `texture` in a two-triangle draw with colour and depth writes off: no
// pixel changes, but wined3d loads the texture into GL for it, which is the
// 20-100 ms a first use would otherwise cost in the middle of play.
void WarmTexture(IDirect3DDevice9* device, IDirect3DTexture9* texture) {
    if (!device || !texture) return;
    struct V { float x, y, z, rhw, u, v; };
    const V quad[4] = {{0.0f, 0.0f, 0.5f, 1.0f, 0.0f, 0.0f}, {2.0f, 0.0f, 0.5f, 1.0f, 1.0f, 0.0f},
                       {0.0f, 2.0f, 0.5f, 1.0f, 0.0f, 1.0f}, {2.0f, 2.0f, 0.5f, 1.0f, 1.0f, 1.0f}};
    DWORD colorWrite = 0xF, zWrite = TRUE, zEnable = TRUE, fvf = 0;
    device->GetRenderState(D3DRS_COLORWRITEENABLE, &colorWrite);
    device->GetRenderState(D3DRS_ZWRITEENABLE, &zWrite);
    device->GetRenderState(D3DRS_ZENABLE, &zEnable);
    device->GetFVF(&fvf);
    device->SetRenderState(D3DRS_COLORWRITEENABLE, 0);
    device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    device->SetRenderState(D3DRS_ZENABLE, FALSE);
    device->SetTexture(0, texture);
    device->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(V));
    device->SetTexture(0, nullptr);
    device->SetFVF(fvf);
    device->SetRenderState(D3DRS_COLORWRITEENABLE, colorWrite);
    device->SetRenderState(D3DRS_ZWRITEENABLE, zWrite);
    device->SetRenderState(D3DRS_ZENABLE, zEnable);
}

int ModelsDrawnThisFrame() { return g_drawn; }
const double* ModelDrawStats() { return g_modelStats; }

// The posed vertices of each skinned mesh, kept from one draw to the next: many
// pedestrians share a model, and two at the same point of the same animation
// cost one skinning, not two. Several poses are kept (walk cycles quantised by
// the caller land on the same keys), the least recently used dropped first.
struct PoseKey {
    const Model* model = nullptr;
    const ModelAnimation* animation = nullptr;
    const ModelAnimation* second = nullptr;
    float time = -1.0f, secondTime = -1.0f, weight = 0.0f, twist = 0.0f, head = 0.0f;
    float hip[4] = {};   // FIX-FIGURE-5 ModelSetHipShift
    const ModelAnimation* overlay = nullptr;
    float overlayTime = 0.0f, overlayWeight = 0.0f;
    int layers = 0;      // ANIM-BLEND-AUDIT: ModelSetLayers
    const ModelAnimation* layer[kModelLayers] = {};
    float layerT[kModelLayers] = {}, layerW[kModelLayers] = {};
    bool LayersEqual(const PoseKey& o) const {
        if (layers != o.layers) return false;
        for (int k = 0; k < layers; ++k)
            if (layer[k] != o.layer[k] || std::fabs(layerT[k] - o.layerT[k]) >= 1e-4f || std::fabs(layerW[k] - o.layerW[k]) >= 1e-3f) return false;
        return true;
    }
    uint64_t ik = 0;   // ANIM-VEHICLE-ENTRY: the limb targets (LimbIkRekey)
    uint64_t hook = 0;   // QB-27: a ragdoll's pose (its id and generation), 0 for a clip pose
    bool operator==(const PoseKey& o) const {
        return model == o.model && hook == o.hook && ik == o.ik && LayersEqual(o) && animation == o.animation && second == o.second && overlay == o.overlay &&
               std::fabs(overlayTime - o.overlayTime) < 1e-4f && std::fabs(overlayWeight - o.overlayWeight) < 1e-3f &&
               std::fabs(time - o.time) < 1e-4f &&
               std::fabs(secondTime - o.secondTime) < 1e-4f && std::fabs(weight - o.weight) < 1e-3f &&
               std::fabs(twist - o.twist) < 1e-3f && std::fabs(head - o.head) < 1e-3f &&
               std::fabs(hip[0] - o.hip[0]) < 1e-4f && std::fabs(hip[1] - o.hip[1]) < 1e-5f && std::fabs(hip[2] - o.hip[2]) < 1e-5f && std::fabs(hip[3] - o.hip[3]) < 1e-5f;
    }
};
struct PosedCache {
    PoseKey key;
    uint64_t id = 0;   // unique per cached pose: what the vertex buffers remember holding
    unsigned used = 0;
    std::vector<std::vector<ModelVertex>> meshes;
};
constexpr size_t kPoseCacheMax = 160;   // ~5k vertices x 32 bytes x 160 = 26 MB at most
std::vector<PosedCache> g_poses;
uint64_t g_poseNext = 1;
unsigned g_poseClock = 0;
const PosedCache* g_posedNow = nullptr;   // the pose the draw in progress uses

// The vertex and index buffers of one mesh. Meshes used to be drawn straight
// from memory (DrawIndexedPrimitiveUP), which has wined3d copy every vertex
// into its upload heap each frame; with the larger props that heap ran dry and
// the copy went to a null pointer. Managed buffers are filled once for a rigid
// mesh and rewritten only when a skinned mesh's pose changes.
struct MeshBuffers {
    IDirect3DVertexBuffer9* vb = nullptr;
    IDirect3DIndexBuffer9* ib = nullptr;
    uint64_t pose = 0;    // the cached pose held by vb, skinned meshes only
    bool failed = false;  // creation failed once: draw from memory instead
};
std::map<const ModelMesh*, MeshBuffers> g_buffers;
// FIX-PERF-6: a rigid mesh's buffers live on the GPU only (D3DPOOL_DEFAULT, write-only, filled once):
// in D3DPOOL_MANAGED wined3d (and the RTX Remix bridge client, and the Windows runtime) keep a CPU copy
// of every buffer inside the game's 32-bit address space, beside the mesh's own vertices in the store.
// Same vertices, so the same Remix geometry hashes; the device is never Reset (docs/stability.md).
// [renderer] model_buffers_gpu_only=0 (or GTA2DX9_BUF_GPU_ONLY=0): MANAGED as before; -1 (default): on only
// outside Wine. Under Wine 9's wined3d the default-pool static buffers made the command thread slower per draw:
// third-person frames over 50 ms 23.9 % (perf6_abW1) and 21.3-33.5 % (abX1/abX2, with the eviction) against
// 3.6-15.4 % managed (abY1/abY2, interleaved, same build). On Windows (the 5090 box, plain or Remix) DEFAULT
// write-only is D3D9's ordinary static-buffer path; untested there.
bool g_bufGpuOnly = false;
size_t g_bufGpuOnlyCount = 0;
double g_bufGpuOnlyBytes = 0;

bool FillVertices(IDirect3DVertexBuffer9* vb, const ModelVertex* verts, size_t count, DWORD flags = 0) {
    void* data = nullptr;
    if (FAILED(vb->Lock(0, static_cast<UINT>(count * sizeof(ModelVertex)), &data, flags)) || !data) return false;
    memcpy(data, verts, count * sizeof(ModelVertex));
    vb->Unlock();
    return true;
}

// A skinned mesh's posed vertices, one vertex buffer per cached pose. Rewriting
// a managed buffer that was drawn from this frame makes wined3d wait for the
// GL stream to drain and upload the whole buffer again, which cost 25 ms per
// pedestrian on the software driver (203 ms a frame for eight people). These
// are dynamic buffers in the default pool, written once with DISCARD when the
// pose is first seen and kept while the pose stays in the cache; the oldest go
// when there are too many. Released with the device (ModelsReleaseDevice).
struct SkinBuffer {
    IDirect3DVertexBuffer9* vb = nullptr;
    unsigned used = 0;
};
struct SkinKey {
    const ModelMesh* mesh;
    uint64_t pose;
    bool operator<(const SkinKey& o) const { return mesh != o.mesh ? mesh < o.mesh : pose < o.pose; }
};
std::map<SkinKey, SkinBuffer> g_skinBuffers;
// Buffers of evicted poses, by size, kept for the next new pose of that size: creating
// a default-pool buffer is a driver round trip, and a crowd needs ~5 new ones a frame
// (PERF-2). Rewritten with DISCARD, so reuse never waits on a draw in flight.
std::multimap<UINT, IDirect3DVertexBuffer9*> g_skinFree;
unsigned g_skinClock = 0;
constexpr size_t kSkinBuffersMax = 256;   // ~70 KB each on average: ~18 MB (was 96, which a crowd cycling 24 walk poses thrashed)

IDirect3DVertexBuffer9* SkinBufferFor(IDirect3DDevice9* device, const ModelMesh& mesh, const ModelVertex* verts,
                                      uint64_t pose) {
    ++g_skinClock;
    const SkinKey key{&mesh, pose};
    auto it = g_skinBuffers.find(key);
    if (it != g_skinBuffers.end()) {
        it->second.used = g_skinClock;
        return it->second.vb;
    }
    if (g_skinBuffers.size() >= kSkinBuffersMax) {
        auto oldest = g_skinBuffers.begin();
        for (auto i = g_skinBuffers.begin(); i != g_skinBuffers.end(); ++i) if (i->second.used < oldest->second.used) oldest = i;
        if (oldest->second.vb) {
            D3DVERTEXBUFFER_DESC desc;
            if (SUCCEEDED(oldest->second.vb->GetDesc(&desc)) && g_skinFree.size() < 32) g_skinFree.emplace(desc.Size, oldest->second.vb);
            else oldest->second.vb->Release();
        }
        g_skinBuffers.erase(oldest);
    }
    IDirect3DVertexBuffer9* vb = nullptr;
    const UINT vbytes = static_cast<UINT>(mesh.vertices.size() * sizeof(ModelVertex));
    auto spare = g_skinFree.lower_bound(vbytes);   // the same size, or a larger one (the spares made ahead are the largest)
    if (spare != g_skinFree.end()) {
        vb = spare->second;
        g_skinFree.erase(spare);
    } else {
        if (FAILED(device->CreateVertexBuffer(vbytes, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &vb, nullptr)) ||
            !vb) {
            return nullptr;
        }
        FrameLogNote(kFcSkinBuffer);
    }
    if (!FillVertices(vb, verts, mesh.vertices.size(), D3DLOCK_DISCARD)) {
        vb->Release();
        return nullptr;
    }
    g_skinBuffers[key] = {vb, g_skinClock};
    return vb;
}

// The buffers of a mesh, created and filled on first use; null when the device
// would not give them (the caller then draws from memory).
MeshBuffers* BuffersFor(IDirect3DDevice9* device, const ModelMesh& mesh, bool skinned, const ModelVertex* verts,
                        uint64_t pose) {
    MeshBuffers& b = g_buffers[&mesh];
    if (b.failed) return nullptr;
    if (!b.vb) {
        const UINT vbytes = static_cast<UINT>(mesh.vertices.size() * sizeof(ModelVertex));
        const UINT ibytes = static_cast<UINT>(mesh.indices.size() * sizeof(uint32_t));
        // A mesh made while the game runs (a car's dented copy or door split) is
        // first drawn mid-frame: locking a new managed buffer there makes wined3d
        // wait for the frame's queued GL work (50-210 ms a copy, PERF-3), so those
        // get dynamic default-pool buffers written with DISCARD, which do not wait.
        const bool dynamic = !skinned && g_dynamicMeshes.count(&mesh) != 0;
        const DWORD usage = dynamic ? (D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY) : D3DUSAGE_WRITEONLY;
        const D3DPOOL pool = (dynamic || g_bufGpuOnly) ? D3DPOOL_DEFAULT : D3DPOOL_MANAGED;
        const DWORD lockFlags = dynamic ? D3DLOCK_DISCARD : 0;
        if (FAILED(device->CreateVertexBuffer(vbytes, usage, 0, pool, &b.vb, nullptr)) ||
            FAILED(device->CreateIndexBuffer(ibytes, usage, D3DFMT_INDEX32, pool, &b.ib,
                                             nullptr))) {
            if (b.vb) b.vb->Release();
            if (b.ib) b.ib->Release();
            b.vb = nullptr;
            b.ib = nullptr;
            b.failed = true;
            Log("models: no buffers for a mesh of %u vertices, drawing it from memory",
                static_cast<unsigned>(mesh.vertices.size()));
            return nullptr;
        }
        void* idata = nullptr;
        if (FAILED(b.ib->Lock(0, ibytes, &idata, lockFlags)) || !idata) {
            b.failed = true;
            return nullptr;
        }
        memcpy(idata, mesh.indices.data(), ibytes);
        b.ib->Unlock();
        if (!FillVertices(b.vb, verts, mesh.vertices.size(), lockFlags)) {
            b.failed = true;
            return nullptr;
        }
        b.pose = pose;
        if (!dynamic && pool == D3DPOOL_DEFAULT) { ++g_bufGpuOnlyCount; g_bufGpuOnlyBytes += static_cast<double>(vbytes) + ibytes; }
        FrameLogNote(kFcModelBuffers);
    } else if (skinned && b.pose != pose) {
        // The managed buffer keeps the first pose it was given; later poses come
        // from SkinBufferFor (see there), so this rewrite is never reached.
        if (!FillVertices(b.vb, verts, mesh.vertices.size())) return nullptr;
        b.pose = pose;
    }
    return &b;
}

// FIX-PERF-3: the rigid buffers of a model's drawn meshes made now, at most `budget` new ones; *made gets
// how many were. True when every one exists (or failed for good: drawn from memory then, as ModelDraw does).
// FIX-PERF-6: gives back the D3D buffers of a model's meshes (an idle derived car copy); BuffersFor makes
// them again on the next draw. Returns the bytes released.
double ModelReleaseBuffers(const Model& model) {
    double bytes = 0.0;
    for (const ModelMesh& mesh : model.meshes) {
        auto it = g_buffers.find(&mesh);
        if (it == g_buffers.end()) continue;
        D3DVERTEXBUFFER_DESC vd;
        D3DINDEXBUFFER_DESC id;
        if (it->second.vb) { if (SUCCEEDED(it->second.vb->GetDesc(&vd))) bytes += vd.Size; it->second.vb->Release(); }
        if (it->second.ib) { if (SUCCEEDED(it->second.ib->GetDesc(&id))) bytes += id.Size; it->second.ib->Release(); }
        g_buffers.erase(it);
    }
    return bytes;
}

bool ModelPrepareBuffers(IDirect3DDevice9* device, const Model& model, int budget, int* made) {
    int n = 0;
    bool all = true;
    for (const ModelNode& node : model.nodes) {
        const int mi = node.mesh;
        if (mi < 0 || mi >= static_cast<int>(model.meshes.size())) continue;
        const ModelMesh& mesh = model.meshes[static_cast<size_t>(mi)];
        if (mesh.indices.size() < 3) continue;
        auto it = g_buffers.find(&mesh);
        if (it != g_buffers.end() && (it->second.vb || it->second.failed)) continue;
        if (n >= budget) { all = false; break; }
        BuffersFor(device, mesh, false, mesh.vertices.data(), 0);
        ++n;
    }
    if (made) *made = n;
    return all;
}

// New poses skinned this frame, and the most a frame may skin (PERF-2: a crowd in
// Residential needed up to 14 new poses in one frame, 18 ms). Past the budget a
// figure takes the cached pose of the same model and clips nearest in time, a few
// hundredths of a second of the cycle off for that one frame.
constexpr int kNewPoseBudget = 5;

// The cached pose for a key, skinned now if it was not there.
const PosedCache& PoseFor(const Model& model, const PoseKey& key, const std::vector<gta2::Mat4>& worlds) {
    ++g_poseClock;
    for (PosedCache& p : g_poses) {
        if (p.key == key) {
            p.used = g_poseClock;
            return p;
        }
    }
    if (g_newPosesThisFrame >= kNewPoseBudget) {
        PosedCache* nearest = nullptr;
        float best = 0.12f;   // seconds of the clip: beyond this, skin it anyway
        for (PosedCache& p : g_poses) {
            if (p.key.model != key.model || p.key.animation != key.animation || p.key.second != key.second ||
                p.key.overlay != key.overlay || p.key.hook != key.hook) continue;
            if (std::fabs(p.key.weight - key.weight) > 0.15f || std::fabs(p.key.twist - key.twist) > 0.05f || std::fabs(p.key.head - key.head) > 0.1f ||
                std::fabs(p.key.overlayWeight - key.overlayWeight) > 0.15f) continue;
            const float d = std::fabs(p.key.time - key.time) + std::fabs(p.key.secondTime - key.secondTime) +
                            std::fabs(p.key.overlayTime - key.overlayTime);
            if (d < best) { best = d; nearest = &p; }
        }
        if (nearest) {
            nearest->used = g_poseClock;
            return *nearest;
        }
    }
    ++g_newPosesThisFrame;
    if (key.hook) {
        // A ragdoll's earlier poses are never drawn again: dropped, not left to age out.
        for (size_t i = 0; i < g_poses.size();) {
            if (g_poses[i].key.hook && (g_poses[i].key.hook >> 24) == (key.hook >> 24)) {
                g_poses[i] = std::move(g_poses.back());
                g_poses.pop_back();
            } else {
                ++i;
            }
        }
    }
    if (g_poses.size() >= kPoseCacheMax) {
        size_t oldest = 0;
        for (size_t i = 1; i < g_poses.size(); ++i) if (g_poses[i].used < g_poses[oldest].used) oldest = i;
        g_poses.erase(g_poses.begin() + static_cast<ptrdiff_t>(oldest));
    }
    g_poses.emplace_back();
    PosedCache& p = g_poses.back();
    p.key = key;
    p.id = g_poseNext++;
    p.used = g_poseClock;
    FrameLogNote(kFcNewPose);
    std::vector<std::vector<gta2::Mat4>> joints(model.skins.size());
    for (size_t sk = 0; sk < model.skins.size(); ++sk) SkinMatrices(model, model.skins[sk], worlds, &joints[sk]);
    p.meshes.resize(model.meshes.size());
    for (size_t mi = 0; mi < model.meshes.size(); ++mi) {
        const ModelMesh& mesh = model.meshes[mi];
        if (mesh.skin >= 0) SkinMesh(mesh, joints[mesh.skin], &p.meshes[mi]);
        else p.meshes[mi].clear();
    }
    return p;
}

namespace {
void ResetSoftStages(IDirect3DDevice9* device) {
    device->SetTextureStageState(1, D3DTSS_RESULTARG, D3DTA_CURRENT);
    device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    device->SetTextureStageState(2, D3DTSS_COLOROP, D3DTOP_DISABLE);
    device->SetTextureStageState(2, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
}
}  // namespace

void ModelSetSoftPaintMasks(bool on) { g_softPaintSetting = on; }
void ModelSetBuffersGpuOnly(int mode) {
    char buf[8] = {};
    if (GetEnvironmentVariableA("GTA2DX9_BUF_GPU_ONLY", buf, sizeof buf)) mode = atoi(buf);
    const HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    const bool wine = ntdll && GetProcAddress(ntdll, "wine_get_version") != nullptr;
    g_bufGpuOnly = mode < 0 ? !wine : mode != 0;
    Log("models: model_buffers_gpu_only=%d -> %s (%s)", mode, g_bufGpuOnly ? "default pool, no CPU copy" : "managed pool",
        wine ? "under Wine" : "not under Wine");
}
void ModelSetTexturesGpuOnly(bool on) {
    char buf[8] = {};
    if (GetEnvironmentVariableA("GTA2DX9_TEX_GPU_ONLY", buf, sizeof buf)) on = buf[0] != '0';
    g_texGpuOnly = on;
}

// FIX-CAR-RENDER: a 64x64 luminance map (box mean, 0..255) and paint-mask map of a
// model texture, read from its file on the CPU (no device), cached for the process.
namespace {
struct LumaMap { int w = 0, h = 0; std::vector<uint8_t> luma, mask; };
std::map<std::string, LumaMap> g_lumaMaps;
std::mutex g_lumaLock;   // FIX-PERF-3: warmed on the car wear thread too (never erased: pointers stay)
const LumaMap* LumaFor(const std::string& file) {
    std::lock_guard<std::mutex> lock(g_lumaLock);
    auto it = g_lumaMaps.find(file);
    if (it != g_lumaMaps.end()) return it->second.w ? &it->second : nullptr;
    LumaMap& m = g_lumaMaps[file];
    std::vector<uint8_t> tga;
    if (!ReadAll(g_folder + "\\" + file, &tga) || tga.size() <= 18 || tga[2] != 2 || tga[16] != 32) return nullptr;
    const int w = tga[12] | (tga[13] << 8), h = tga[14] | (tga[15] << 8);
    if (w <= 0 || h <= 0 || tga.size() < 18u + static_cast<size_t>(w) * h * 4) return nullptr;
    const bool topDown = (tga[17] & 0x20) != 0;
    constexpr int kN = 64;
    std::vector<float> sum(kN * kN, 0.0f), msum(kN * kN, 0.0f), cnt(kN * kN, 0.0f);
    for (int y = 0; y < h; ++y) {
        const int src = topDown ? y : (h - 1 - y);
        const uint8_t* row = &tga[18 + static_cast<size_t>(src) * w * 4];
        const int cy = y * kN / h;
        for (int x = 0; x < w; ++x) {
            const uint8_t* px = row + x * 4;
            const int c = cy * kN + x * kN / w;
            sum[c] += 0.114f * px[0] + 0.587f * px[1] + 0.299f * px[2];
            msum[c] += px[3];
            cnt[c] += 1.0f;
        }
    }
    m.w = kN; m.h = kN; m.luma.resize(kN * kN); m.mask.resize(kN * kN);
    for (int i = 0; i < kN * kN; ++i) {
        m.luma[i] = static_cast<uint8_t>(cnt[i] > 0 ? sum[i] / cnt[i] : 0);
        m.mask[i] = static_cast<uint8_t>(cnt[i] > 0 ? msum[i] / cnt[i] : 0);
    }
    return &m;
}
}  // namespace

void ModelTextureSampleWarm(const Model& model) {
    for (const ModelMesh& mesh : model.meshes) LumaFor(mesh.texture);
}

bool ModelTextureSample(const std::string& file, float u, float v, float* luma, float* alpha) {
    const LumaMap* m = LumaFor(file);
    if (!m) return false;
    u -= std::floor(u); v -= std::floor(v);
    const int x = (std::min)(m->w - 1, static_cast<int>(u * m->w)), y = (std::min)(m->h - 1, static_cast<int>(v * m->h));
    if (luma) *luma = m->luma[static_cast<size_t>(y) * m->w + x];
    if (alpha) *alpha = m->mask[static_cast<size_t>(y) * m->w + x];
    return true;
}
bool ModelSoftPaintActive() { return g_softPaintSetting && g_softPaintCaps == 1 && !RemixApiAvailable(); }

void ModelDraw(IDirect3DDevice9* device, const Model& model, const gta2::Mat4& placement,
               const ModelAnimation* animation, float time) {
    ModelDrawBlend(device, model, placement, animation, time, nullptr, 0.0f, 0.0f);
}

namespace {
bool g_modelDrawsHeld = false;   // FIX-PERF-7
const char* g_meshFilterPart = nullptr;   // QA5090-HITCH (ModelSetMeshFilter)
int g_meshFilterMode = 0;
bool MeshFilteredOut(const ModelMesh& mesh) {
    if (!g_meshFilterMode || !g_meshFilterPart) return false;
    return (mesh.texture.find(g_meshFilterPart) != std::string::npos) != (g_meshFilterMode == 2);
}
}  // namespace
void ModelSetMeshFilter(const char* part, int mode) { g_meshFilterPart = part; g_meshFilterMode = part ? mode : 0; }
void ModelHoldDraws(bool on) { g_modelDrawsHeld = on; }
bool ModelDrawsHeld() { return g_modelDrawsHeld; }

void ModelDrawBlend(IDirect3DDevice9* device, const Model& model, const gta2::Mat4& placement,
                    const ModelAnimation* animation, float time, const ModelAnimation* second,
                    float secondTime, float weight) {
    if (g_modelDrawsHeld) return;   // FIX-PERF-7: a car the view cull found unseen
    if (!second || weight <= 1e-3f) { second = nullptr; secondTime = 0.0f; weight = 0.0f; }
    LARGE_INTEGER t0, t1, t2;
    QueryPerformanceCounter(&t0);
    const double probeTex0 = g_texNewMs, probeFill0 = g_modelStats[1];
    const int probeTexN0 = g_texNew;
    std::vector<gta2::Mat4> worlds;
    NodeWorldsBlend(model, animation, time, second, secondTime, weight, &worlds);
    // The posed meshes, from the cache when this pose was skinned before.
    const PosedCache* posed = nullptr;
    if (model.skinned) {
        PoseKey key;
        key.model = &model;
        key.animation = animation;
        key.second = second;
        key.time = time;
        key.secondTime = secondTime;
        key.weight = weight;
        key.twist = g_torsoTwist;
        for (int k = 0; k < 4; ++k) key.hip[k] = g_hip[k];
        key.head = g_headTurn + (g_hideHead ? 100.0f : 0.0f);   // (FIX-COCKPIT-BODY: a hidden head is another pose)
        key.ik = g_limbIkKey;
        key.overlay = g_overlay;
        key.overlayTime = g_overlay ? g_overlayTime : 0.0f;
        key.overlayWeight = g_overlay ? g_overlayWeight : 0.0f;
        if (g_layerModel == &model) {
            key.layers = g_layerCount;
            for (int k = 0; k < g_layerCount; ++k) { key.layer[k] = g_layerClip[k]; key.layerT[k] = g_layerTime[k]; key.layerW[k] = g_layerWeight[k]; }
        }
        key.hook = g_poseHookKey;
        posed = &PoseFor(model, key, worlds);
    }
    QueryPerformanceCounter(&t1);
    const LARGE_INTEGER tPosed = t1;
    g_modelStats[0] += ModelMs(t0, t1);
    g_modelStats[3] += 1.0;
    if (model.skinned) g_modelStats[4] += 1.0;
    IDirect3DTexture9* bound = nullptr;
    bool first = true;
    bool mipOn = false, mipSaved = false;
    DWORD mipPrev = D3DTEXF_NONE, mipPrevMin = D3DTEXF_LINEAR, mipPrevAniso = 1, mipPrevBias = 0;
    bool streams = false;
    bool softStages = false;
    int carSurf = kCarSurfDefault;
    // VEHICLE-ART-29: a body with the light "interior_liner" (000/013/014/016/047/083) keeps its glass and cabin as
    // before (glass_see, cabin_cull, cabin_lift off for it): that liner was made to read through the old pane, and with
    // a clearer pane and its far wall exposed the windows read flat pale grey (out/va29_r1).
    bool linerBody = false;
    for (const ModelMesh& lm : model.meshes)
        if (!MeshFilteredOut(lm) && lm.texture.find("_interior_liner") != std::string::npos) { linerBody = g_linerSee == 0; break; }
    bool carSurfSaved = false;
    D3DMATERIAL9 carSurfMaterial = {};
    DWORD carSurfState[5] = {};
    {
        // Once per model: the placement it is first drawn with, so a model that
        // comes out the wrong size or way up can be traced to its matrix.
        static std::set<const Model*> logged;
        if (!g_modelGhost && logged.size() < 96 && logged.insert(&model).second) {
            const gta2::Mat4& w = placement;
            Log("model draw: %s rows (%.3f %.3f %.3f) (%.3f %.3f %.3f) (%.3f %.3f %.3f) at %.2f,%.2f,%.2f nodes %zu bounds %.2f..%.2f y",
                model.name.c_str(), w.m[0][0], w.m[0][1], w.m[0][2], w.m[1][0], w.m[1][1], w.m[1][2], w.m[2][0], w.m[2][1], w.m[2][2],
                w.m[3][0], w.m[3][1], w.m[3][2], model.nodes.size(), model.boundsMin.y, model.boundsMax.y);
        }
    }
    if (g_meshFilterMode != 2) CarGlassCutQueue(model, placement);   // VEHICLE-GLASS: a car hull in cut mode draws its glass later
    // FIX-CAR-SHADING-1: car_bodies' weight on this car (0 for everything that is not a car body).
    const bool coat = CarCoatWeight() > 0.0f && !g_modelGhost;
    for (size_t i = 0; i < model.nodes.size(); ++i) {
        const int mi = model.nodes[i].mesh;
        if (mi < 0 || mi >= static_cast<int>(model.meshes.size())) continue;
        const ModelMesh& mesh = model.meshes[mi];
        if (mesh.indices.size() < 3) continue;
        if (MeshFilteredOut(mesh)) continue;   // QA5090-HITCH: ModelSetMeshFilter
        // Soft paint: the rest half of a softened split is not drawn (the paint half is the whole surface).
        bool softPaint = false;
        if (!g_softPaintTex.empty() && model.splitPaint) {
            if (mesh.texture.find("_paint") != std::string::npos) {
                TextureFor(device, mesh.texture);
                softPaint = g_softPaintTex.count(mesh.texture) != 0;
            } else if (g_paintRests.count(mesh.texture)) {
                const std::string paintTex = mesh.texture.substr(0, mesh.texture.size() - 4) + "_paint.tga";
                TextureFor(device, paintTex);
                if (g_softPaintTex.count(paintTex)) continue;
            }
        }
        if (softStages && !softPaint) {
            ResetSoftStages(device);
            softStages = false;
        }
        // IDENTITY-SYSTEM: a figure's split pair under the bake (Remix): the rest mesh carries both halves.
        if (FigurePairPaintSkipped(model, mesh)) continue;
        // VEHICLE-ART-2: a parametric car's glass, chrome and rubber (see CarSurfaceFor).
        {
            const int surf = CarSurfaceFor(mesh.texture);
            if (surf != carSurf) {
                if (!carSurfSaved) {
                    device->GetMaterial(&carSurfMaterial);
                    device->GetRenderState(D3DRS_ALPHABLENDENABLE, &carSurfState[0]);
                    device->GetRenderState(D3DRS_SRCBLEND, &carSurfState[1]);
                    device->GetRenderState(D3DRS_DESTBLEND, &carSurfState[2]);
                    device->GetRenderState(D3DRS_ZWRITEENABLE, &carSurfState[3]);
                    device->GetRenderState(D3DRS_ALPHATESTENABLE, &carSurfState[4]);
                    carSurfSaved = true;
                }
                D3DMATERIAL9 m = carSurfMaterial;
                if (surf == kCarSurfGlass) { m.Specular = {1.0f, 1.0f, 1.0f, 1.0f}; m.Power = 90.0f; }
                else if (surf == kCarSurfChrome) { m.Specular = {1.0f, 1.0f, 1.0f, 1.0f}; m.Power = 60.0f; }
                else if (surf == kCarSurfMatte) { m.Specular = {0.06f, 0.06f, 0.06f, 1.0f}; m.Power = 8.0f; }
                device->SetMaterial(&m);
                const bool glass = surf == kCarSurfGlass;
                device->SetRenderState(D3DRS_ALPHABLENDENABLE, glass ? TRUE : carSurfState[0]);
                device->SetRenderState(D3DRS_SRCBLEND, glass ? D3DBLEND_SRCALPHA : carSurfState[1]);
                device->SetRenderState(D3DRS_DESTBLEND, glass ? D3DBLEND_INVSRCALPHA : carSurfState[2]);
                device->SetRenderState(D3DRS_ZWRITEENABLE, glass ? FALSE : carSurfState[3]);
                device->SetRenderState(D3DRS_ALPHATESTENABLE, glass ? FALSE : carSurfState[4]);
                carSurf = surf;
            }
        }
        IDirect3DTexture9* merged = FigurePairMerged(device, model, mesh);
        // FIX-FP-ARMS-4: the pistol hold's grip panels in the rubber texture, not walnut (wood showing between the fingers).
        const std::string& texName = (g_gripSwap && mesh.texture == "weapon_pistol_1.tga") ? kGripRubber : mesh.texture;
        IDirect3DTexture9* texture = merged ? merged : TextureFor(device, texName);
        if (!merged && g_gunLift > 0.0f && texName.compare(0, 7, "weapon_") == 0) {
            if (IDirect3DTexture9* lifted = BakedLift(device, texName, g_gunLift)) texture = lifted;
        }
        if (first || texture != bound) {
            device->SetTexture(0, texture);
            // FIX-WORLD-12: a plate texture with its mip chain (PlateMipsWanted) samples the chain.
            const bool mipped = texture && texture->GetLevelCount() > 1;
            if (mipped != mipOn) {
                if (!mipSaved) {
                    device->GetSamplerState(0, D3DSAMP_MIPFILTER, &mipPrev);
                    device->GetSamplerState(0, D3DSAMP_MINFILTER, &mipPrevMin);
                    device->GetSamplerState(0, D3DSAMP_MAXANISOTROPY, &mipPrevAniso);
                    device->GetSamplerState(0, D3DSAMP_MIPMAPLODBIAS, &mipPrevBias);
                    mipSaved = true;
                }
                // Anisotropic where the device has it: a plate seen at a slant (a stop sign down the
                // pavement) otherwise takes the mip of its short axis and the word blurs.
                static int aniso = -1;
                if (aniso < 0) {
                    D3DCAPS9 caps = {};
                    aniso = (SUCCEEDED(device->GetDeviceCaps(&caps)) && (caps.TextureFilterCaps & D3DPTFILTERCAPS_MINFANISOTROPIC))
                                ? static_cast<int>((std::min)(8ul, static_cast<unsigned long>(caps.MaxAnisotropy))) : 0;
                }
                const float bias = -0.4f;
                device->SetSamplerState(0, D3DSAMP_MIPFILTER, mipped ? D3DTEXF_LINEAR : mipPrev);
                device->SetSamplerState(0, D3DSAMP_MINFILTER, mipped && aniso > 1 ? D3DTEXF_ANISOTROPIC : mipPrevMin);
                device->SetSamplerState(0, D3DSAMP_MAXANISOTROPY, mipped && aniso > 1 ? static_cast<DWORD>(aniso) : mipPrevAniso);
                device->SetSamplerState(0, D3DSAMP_MIPMAPLODBIAS, mipped ? *reinterpret_cast<const DWORD*>(&bias) : mipPrevBias);
                mipOn = mipped;
            }
            bound = texture;
            first = false;
        }
        // IDENTITY-SYSTEM: the nodes named by ModelSetNodeTint (the first-person sleeves) in the
        // player record's shirt colour, a factor over their own texture.
        if (g_nodeTintOn) {
            if (strncmp(model.nodes[i].name, g_nodeTintPrefix, strlen(g_nodeTintPrefix)) == 0) {
                const DWORD t = 0xFF000000u | (static_cast<DWORD>(g_nodeTint[0] * 127.5f) << 16) |
                                (static_cast<DWORD>(g_nodeTint[1] * 127.5f) << 8) | static_cast<DWORD>(g_nodeTint[2] * 127.5f);
                device->SetRenderState(D3DRS_TEXTUREFACTOR, t);
                device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_MODULATE2X);
                device->SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_CURRENT);
                device->SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_TFACTOR);
                device->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
                device->SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_CURRENT);
            } else {
                device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
            }
        } else
        // ASSET-PEDS: a zoned pedestrian's top, bottom and hair, each its own factor.
        if (g_zoneOn && model.pedZones) {
            const char* nn = model.nodes[i].name;
            const int zone = strstr(nn, "#pt") ? 0 : strstr(nn, "#pb") ? 1
                           : (g_zoneHair && mesh.texture.find("_opacity") != std::string::npos) ? 2 : -1;
            IDirect3DTexture9* baked = zone >= 0 && g_bakeTints && !LayerPrimFor(device, mesh.texture) ? BakedTint(device, mesh.texture, g_zoneTint[zone]) : nullptr;
            if (baked) {
                device->SetTexture(0, baked);
                bound = baked;
                device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
            } else if (zone >= 0) {
                const float* zt = g_zoneTint[zone];
                const DWORD t = 0xFF000000u | (static_cast<DWORD>(zt[0] * 127.5f) << 16) |
                                (static_cast<DWORD>(zt[1] * 127.5f) << 8) | static_cast<DWORD>(zt[2] * 127.5f);
                device->SetRenderState(D3DRS_TEXTUREFACTOR, t);
                device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_MODULATE2X);
                device->SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_CURRENT);
                device->SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_TFACTOR);
                device->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
                device->SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_CURRENT);
            } else {
                device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
            }
        } else if (softPaint) {
            // colour = lit texel * lerp(1, 2 * factor, coverage): stage 1 puts the tinted
            // colour in TEMP, stage 2 blends CURRENT toward it by the texture's coverage
            // alpha. Opaque (the coverage is not a cut-out).
            const float* tn = g_paintTintOn ? g_paintTint : nullptr;
            const DWORD t = tn ? (0xFF000000u | (static_cast<DWORD>(tn[0] * 127.5f) << 16) |
                                  (static_cast<DWORD>(tn[1] * 127.5f) << 8) | static_cast<DWORD>(tn[2] * 127.5f))
                               : 0xFF808080u;
            device->SetRenderState(D3DRS_TEXTUREFACTOR, t);
            device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_MODULATE2X);
            device->SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_CURRENT);
            device->SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_TFACTOR);
            device->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
            device->SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_CURRENT);
            device->SetTextureStageState(1, D3DTSS_RESULTARG, D3DTA_TEMP);
            device->SetTextureStageState(2, D3DTSS_COLOROP, D3DTOP_LERP);
            device->SetTextureStageState(2, D3DTSS_COLORARG0, D3DTA_CURRENT | D3DTA_ALPHAREPLICATE);
            device->SetTextureStageState(2, D3DTSS_COLORARG1, D3DTA_TEMP);
            device->SetTextureStageState(2, D3DTSS_COLORARG2, D3DTA_CURRENT);
            device->SetTextureStageState(2, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
            device->SetTextureStageState(2, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
            device->SetTextureStageState(3, D3DTSS_COLOROP, D3DTOP_DISABLE);
            softStages = true;
        } else
        // A car's paint: the second stage multiplies the painted meshes by the tint.
        if (g_paintTintOn) {
            const bool paint = mesh.texture.find("_paint") != std::string::npos;
            IDirect3DTexture9* baked = paint && g_bakeTints && !LayerPrimFor(device, mesh.texture) ? BakedTint(device, mesh.texture, g_paintTint) : nullptr;
            if (paint && RemixApiAvailable()) {
                static std::set<std::string> s_seen;
                if (s_seen.size() < 40 && s_seen.insert(mesh.texture).second)
                    Log("models: Remix car paint %s: %s (bake flag %d)", mesh.texture.c_str(), baked ? "baked copy" : "texture factor", g_bakeTints ? 1 : 0);
            }
            if (baked) {
                device->SetTexture(0, baked);
                bound = baked;
                device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
            } else if (paint) {
                // The factor is half the tint and the stage doubles it, so a repaint
                // brighter than the model's own paint still gets there.
                const DWORD t = PaintFactor(g_paintTint);
                device->SetRenderState(D3DRS_TEXTUREFACTOR, t);
                device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_MODULATE2X);
                device->SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_CURRENT);
                device->SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_TFACTOR);
                device->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
                device->SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_CURRENT);
            } else if (RemixApiAvailable() && g_remixTintRest && g_paintRests.count(mesh.texture)) {
                // FIX-REMIX-MATERIALS-5 (ptrx6 white chalky sedan): under Remix both halves of a split pair carry
                // one merged whole-car material, and the runtime keeps ONE of the two identical draws, not always
                // the paint half: when it kept this rest half the car path traced in the paint texels' untinted
                // near-white (seen in out/fm5_parts_before, the 010 at 22:00). The same factor on both draws makes
                // either one the car's paint. [devtools] remix_tint_rest=0 for the old way.
                device->SetRenderState(D3DRS_TEXTUREFACTOR, PaintFactor(g_paintTint));
                device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_MODULATE2X);
                device->SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_CURRENT);
                device->SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_TFACTOR);
                device->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
                device->SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_CURRENT);
            } else {
                device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
            }
        }
        // VEHICLE-ART-28: the kit glass lift (GlassLiftOn): stage 1 adds the sky's reflection (the ambient x the lift)
        // to the lit pane and scales its alpha. Glass carries no paint tint, so stage 1 is free here.
        bool glassLifted = false, glassPremul = false;
        if (carSurf == kCarSurfGlass && !g_modelGhost && !linerBody && GlassLiftOn() && g_glassSee < 100 && GlassPremulCaps(device)) {
            // VEHICLE-ART-29 glass_see: colour = reflection + lit pane x its alpha x k, alpha = its alpha x k (k =
            // glass_alpha x glass_see), drawn ONE / INVSRCALPHA. The reflection is the lift at full weight, so over a dark
            // cabin the pane keeps ART-28's grey.
            DWORD amb = 0;
            device->GetRenderState(D3DRS_AMBIENT, &amb);
            auto ch = [&](int sh) { return static_cast<DWORD>((std::min)(255, static_cast<int>((amb >> sh) & 0xFF) * g_glassLift / 100)); };
            const DWORD k = static_cast<DWORD>(g_glassAlpha * g_glassSee * 255 / 10000);
            // VEHICLE-ART-30 glass_tint: the sky's blue on the reflection (red x (1 - 0.06t), green x (1 - 0.03t), blue x (1 + 0.06t)).
            auto tn = [&](DWORD c, int per10000) { return static_cast<DWORD>((std::max)(0, (std::min)(255, static_cast<int>(c) * (10000 + per10000 * g_glassTint / 100) / 10000))); };
            device->SetRenderState(D3DRS_TEXTUREFACTOR, (k << 24) | (tn(ch(16), -600) << 16) | (tn(ch(8), -300) << 8) | tn(ch(0), 600));
            device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_MODULATE);
            device->SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_CURRENT);
            device->SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_CURRENT | D3DTA_ALPHAREPLICATE);
            device->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
            device->SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_CURRENT);
            device->SetTextureStageState(1, D3DTSS_ALPHAARG2, D3DTA_TFACTOR);
            device->SetTextureStageState(2, D3DTSS_COLOROP, D3DTOP_MULTIPLYADD);
            device->SetTextureStageState(2, D3DTSS_COLORARG0, D3DTA_TFACTOR);
            device->SetTextureStageState(2, D3DTSS_COLORARG1, D3DTA_CURRENT);
            device->SetTextureStageState(2, D3DTSS_COLORARG2, D3DTA_TFACTOR | D3DTA_ALPHAREPLICATE);
            device->SetTextureStageState(2, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
            device->SetTextureStageState(2, D3DTSS_ALPHAARG1, D3DTA_CURRENT);
            device->SetTextureStageState(3, D3DTSS_COLOROP, D3DTOP_DISABLE);
            device->SetTextureStageState(3, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
            device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
            glassLifted = glassPremul = true;
        } else if (carSurf == kCarSurfGlass && !g_modelGhost && GlassLiftOn()) {
            DWORD amb = 0;
            device->GetRenderState(D3DRS_AMBIENT, &amb);
            auto ch = [&](int sh) { return static_cast<DWORD>((std::min)(255, static_cast<int>((amb >> sh) & 0xFF) * g_glassLift / 100)); };
            const DWORD a = static_cast<DWORD>(g_glassAlpha * 255 / 100);
            device->SetRenderState(D3DRS_TEXTUREFACTOR, (a << 24) | (ch(16) << 16) | (ch(8) << 8) | ch(0));
            device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_ADD);
            device->SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_CURRENT);
            device->SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_TFACTOR);
            device->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
            device->SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_CURRENT);
            device->SetTextureStageState(1, D3DTSS_ALPHAARG2, D3DTA_TFACTOR);
            device->SetTextureStageState(2, D3DTSS_COLOROP, D3DTOP_DISABLE);
            device->SetTextureStageState(2, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
            glassLifted = true;
        } else if (carSurf == kCarSurfMatte && !g_modelGhost && !linerBody && GlassLiftOn() && g_cabinLift > 0 && CarCabinTexture(mesh.texture)) {
            // VEHICLE-ART-29 cabin_lift: the daylight through the glasshouse on the seats, dash and inner shell.
            DWORD amb = 0;
            device->GetRenderState(D3DRS_AMBIENT, &amb);
            auto ch = [&](int sh) { return static_cast<DWORD>((std::min)(255, static_cast<int>((amb >> sh) & 0xFF) * g_cabinLift / 100)); };
            device->SetRenderState(D3DRS_TEXTUREFACTOR, 0xFF000000u | (ch(16) << 16) | (ch(8) << 8) | ch(0));
            device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_ADD);
            device->SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_CURRENT);
            device->SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_TFACTOR);
            device->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
            device->SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_CURRENT);
            device->SetTextureStageState(2, D3DTSS_COLOROP, D3DTOP_DISABLE);
            device->SetTextureStageState(2, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
            glassLifted = true;
        }
        const bool skinned = mesh.skin >= 0 && posed && posed->meshes.size() > static_cast<size_t>(mi) &&
                             posed->meshes[mi].size() == mesh.vertices.size();
        const gta2::Mat4 world = skinned ? placement : Multiply(worlds[i], placement);
        D3DMATRIX m;
        memcpy(&m, world.m, sizeof(m));
        device->SetTransform(D3DTS_WORLD, &m);
        // VEHICLE-ART-29 cabin_cull (GlassLiftOn reads it): the inner shell's near wall out of the way.
        DWORD cabinCullPrev = 0;
        bool cabinCulled = false;
        if (g_cabinCull && carSurf == kCarSurfMatte && !g_modelGhost && !linerBody && GlassLiftOn() &&
            mesh.texture.find("_interior") != std::string::npos && CarTextureName(mesh.texture)) {
            const float* w = &world.m[0][0];
            const float det = w[0] * (w[5] * w[10] - w[6] * w[9]) - w[1] * (w[4] * w[10] - w[6] * w[8]) + w[2] * (w[4] * w[9] - w[5] * w[8]);
            const bool ccw = (det > 0.0f) != (g_cabinCull == 1);
            device->GetRenderState(D3DRS_CULLMODE, &cabinCullPrev);
            device->SetRenderState(D3DRS_CULLMODE, ccw ? D3DCULL_CCW : D3DCULL_CW);
            cabinCulled = true;
        }
        const ModelVertex* verts = skinned ? posed->meshes[mi].data() : mesh.vertices.data();
        QueryPerformanceCounter(&t1);
        // Rigid: the mesh's own managed buffers. Skinned: the index buffer from
        // those, the vertices from the per-pose dynamic buffer.
        MeshBuffers* b = BuffersFor(device, mesh, false, mesh.vertices.data(), 0);
        IDirect3DVertexBuffer9* vb = b ? b->vb : nullptr;
        if (b && skinned) vb = SkinBufferFor(device, mesh, verts, posed->id);
        QueryPerformanceCounter(&t2);
        g_modelStats[1] += ModelMs(t1, t2);
        // VEHICLE-GLASS: in cut mode the body's glass texels are alpha-tested away (the mask on the
        // first free stage multiplies the alpha); the glass pass draws them later.
        int glassStage = 0;
        UINT glassKeep = 0;   // VEHICLE-GLASS-2: under Remix the hull is cut by geometry (its panes left out)
        IDirect3DVertexBuffer9* glassVb = nullptr;   // VEHICLE-GLASS-3: the hull split along the outline has its own vertices
        UINT glassVerts = 0;
        IDirect3DIndexBuffer9* glassIb = (b && vb && !skinned) ? CarGlassCutIndexBuffer(device, mesh, &glassKeep, &glassVb, &glassVerts) : nullptr;
        IDirect3DTexture9* coatMask = nullptr;   // FIX-CAR-SHADING-1: the coat pass cuts the same glass
        if (IDirect3DTexture9* glassMask = glassIb ? nullptr : CarGlassCutMask(mesh.texture)) {
            coatMask = glassMask;
            DWORD op1 = D3DTOP_DISABLE;
            device->GetTextureStageState(1, D3DTSS_COLOROP, &op1);
            glassStage = softPaint ? 3 : op1 != D3DTOP_DISABLE ? 2 : 1;
            device->SetTexture(glassStage, glassMask);
            device->SetTextureStageState(glassStage, D3DTSS_TEXCOORDINDEX, 0);
            device->SetTextureStageState(glassStage, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
            device->SetTextureStageState(glassStage, D3DTSS_COLORARG1, D3DTA_CURRENT);
            device->SetTextureStageState(glassStage, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
            device->SetTextureStageState(glassStage, D3DTSS_ALPHAARG1, D3DTA_CURRENT);
            device->SetTextureStageState(glassStage, D3DTSS_ALPHAARG2, D3DTA_TEXTURE);
            device->SetTextureStageState(glassStage, D3DTSS_RESULTARG, D3DTA_CURRENT);
            device->SetSamplerState(glassStage, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
            device->SetSamplerState(glassStage, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
            device->SetSamplerState(glassStage, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
            device->SetSamplerState(glassStage, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
            device->SetSamplerState(glassStage, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
            device->SetTextureStageState(glassStage + 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
            device->SetTextureStageState(glassStage + 1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
        }
        // FIX-REMIX-3: a figure's rest mesh under Remix with the layer's pair prim: one draw per zone.
        const FigureZoneSplit* split = nullptr;
        if (g_bakeTints && !merged && g_paintRests.count(mesh.texture) && ((g_zoneOn && model.pedZones) || g_paintTintOn) &&
            LayerPrimFor(device, mesh.texture))
            split = FigureZoneSplitFor(device, model, mesh);
        if (split && split->ib && b && vb) {
            device->SetStreamSource(0, vb, 0, sizeof(ModelVertex));
            device->SetIndices(split->ib);
            for (int zb = 0; zb < 4; ++zb) {
                if (!split->count[zb]) continue;
                if (zb == 3) {
                    // The edge triangles: the merged bake (its own hash, the legacy material), exact per texel.
                    IDirect3DTexture9* bake = FigurePairMergedBake(device, model, mesh);
                    if (!bake) continue;
                    device->SetTexture(0, bake);
                    bound = bake;
                    device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
                    device->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, static_cast<UINT>(mesh.vertices.size()), split->start[zb] * 3,
                                                 split->count[zb]);
                    continue;
                }
                const float* zt = zb == 0 ? nullptr : (g_zoneOn && model.pedZones) ? g_zoneTint[zb - 1] : g_paintTint;
                if (zt) {
                    const DWORD t = zt == g_paintTint ? PaintFactor(zt)
                                  : 0xFF000000u | (static_cast<DWORD>(zt[0] * 127.5f) << 16) |
                                    (static_cast<DWORD>(zt[1] * 127.5f) << 8) | static_cast<DWORD>(zt[2] * 127.5f);
                    device->SetRenderState(D3DRS_TEXTUREFACTOR, t);
                    device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_MODULATE2X);
                    device->SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_CURRENT);
                    device->SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_TFACTOR);
                    device->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
                    device->SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_CURRENT);
                } else {
                    device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
                }
                device->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, static_cast<UINT>(mesh.vertices.size()), split->start[zb] * 3,
                                             split->count[zb]);
            }
            device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
            streams = true;
        } else if (b && vb) {
            device->SetStreamSource(0, glassVb ? glassVb : vb, 0, sizeof(ModelVertex));
            device->SetIndices(glassIb ? glassIb : b->ib);
            device->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, glassVb ? glassVerts : static_cast<UINT>(mesh.vertices.size()), 0,
                                         glassIb ? glassKeep : static_cast<UINT>(mesh.indices.size() / 3));
            streams = true;
            if (coat && carSurf == kCarSurfDefault) {
                CarCoatDraw cd;
                cd.vb = glassVb ? glassVb : vb;
                cd.verts = glassVb ? glassVerts : static_cast<UINT>(mesh.vertices.size());
                cd.prims = glassIb ? glassKeep : static_cast<UINT>(mesh.indices.size() / 3);
                cd.glassMask = coatMask;
                cd.body = bound;
                cd.softPaint = softPaint;
                cd.paint = mesh.texture.find("_paint") != std::string::npos;
                cd.tint = g_paintTintOn && (cd.paint || softPaint) ? g_paintTint : nullptr;
                CarCoatOverlay(device, world, cd);
            }
        } else {
            device->DrawIndexedPrimitiveUP(D3DPT_TRIANGLELIST, 0, static_cast<UINT>(mesh.vertices.size()),
                                           static_cast<UINT>(mesh.indices.size() / 3), mesh.indices.data(),
                                           D3DFMT_INDEX32, verts, sizeof(ModelVertex));
            if (coat && carSurf == kCarSurfDefault) {
                CarCoatDraw cd;
                cd.upVerts = verts;
                cd.upIndices = mesh.indices.data();
                cd.stride = sizeof(ModelVertex);
                cd.verts = static_cast<UINT>(mesh.vertices.size());
                cd.prims = static_cast<UINT>(mesh.indices.size() / 3);
                cd.glassMask = coatMask;
                cd.body = bound;
                cd.softPaint = softPaint;
                cd.paint = mesh.texture.find("_paint") != std::string::npos;
                cd.tint = g_paintTintOn && (cd.paint || softPaint) ? g_paintTint : nullptr;
                CarCoatOverlay(device, world, cd);
            }
        }
        if (glassLifted) {
            device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
            device->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
        }
        if (cabinCulled) device->SetRenderState(D3DRS_CULLMODE, cabinCullPrev);
        if (glassPremul) {
            device->SetTextureStageState(2, D3DTSS_COLOROP, D3DTOP_DISABLE);
            device->SetTextureStageState(2, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
            device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        }
        if (glassStage) {
            device->SetTextureStageState(glassStage, D3DTSS_COLOROP, D3DTOP_DISABLE);
            device->SetTextureStageState(glassStage, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
            device->SetTexture(glassStage, nullptr);
        }
    }
    if (streams) {
        // Leave the device as the UP draws elsewhere expect it: no stream bound.
        device->SetStreamSource(0, nullptr, 0, 0);
        device->SetIndices(nullptr);
    }
    if (carSurfSaved) {
        device->SetMaterial(&carSurfMaterial);
        device->SetRenderState(D3DRS_ALPHABLENDENABLE, carSurfState[0]);
        device->SetRenderState(D3DRS_SRCBLEND, carSurfState[1]);
        device->SetRenderState(D3DRS_DESTBLEND, carSurfState[2]);
        device->SetRenderState(D3DRS_ZWRITEENABLE, carSurfState[3]);
        device->SetRenderState(D3DRS_ALPHATESTENABLE, carSurfState[4]);
    }
    if (mipOn) {
        device->SetSamplerState(0, D3DSAMP_MIPFILTER, mipPrev);
        device->SetSamplerState(0, D3DSAMP_MINFILTER, mipPrevMin);
        device->SetSamplerState(0, D3DSAMP_MAXANISOTROPY, mipPrevAniso);
        device->SetSamplerState(0, D3DSAMP_MIPMAPLODBIAS, mipPrevBias);
    }
    if (softStages) ResetSoftStages(device);
    if (g_paintTintOn || g_nodeTintOn || (g_zoneOn && model.pedZones)) device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    QueryPerformanceCounter(&t2);
    g_modelStats[2] += ModelMs(t0, t2);
    ++g_drawn;
    {
        // FIX-PERF-VSWITCH: what a model's first draw cost (its textures, buffers and any wait on the
        // driver's queue), once per model, for the first-switch hitch.
        static std::set<const Model*> timed;
        if (!g_modelGhost && timed.size() < 160 && timed.insert(&model).second) {
            const double ms = ModelMs(t0, t2);
            if (ms > 4.0) Log("model first draw: %s %.1f ms (pose %.1f, buffers %.1f, %d new textures %.1f ms)", model.name.c_str(), ms,
                              ModelMs(t0, tPosed), g_modelStats[1] - probeFill0, g_texNew - probeTexN0, g_texNewMs - probeTex0);
        }
    }
}

// A model's vertex and index buffers, created, filled and drawn once with
// colour and depth writes off: the managed buffers reach the GL driver now
// (their first real draw cost 550 ms for the props at the first view switch).
// QA5090-HITCH3: at most budgetMs of new buffers per call (at least one mesh); true once every mesh has them. A car
// model of 21 meshes was one warm-up step of ~130 ms on the 5090 (GPU-only buffers through the bridge), taken whole
// even in a street view's 2 ms budget; the step now resumes on the next frame where it stopped.
bool WarmModelBuffers(IDirect3DDevice9* device, const Model& model, double budgetMs) {
    LARGE_INTEGER wt0, wnow;
    QueryPerformanceCounter(&wt0);
    bool all = true;
    DWORD colorWrite = 0xF, zWrite = TRUE, zEnable = TRUE, fvf = 0;
    device->GetRenderState(D3DRS_COLORWRITEENABLE, &colorWrite);
    device->GetRenderState(D3DRS_ZWRITEENABLE, &zWrite);
    device->GetRenderState(D3DRS_ZENABLE, &zEnable);
    device->GetFVF(&fvf);
    device->SetRenderState(D3DRS_COLORWRITEENABLE, 0);
    device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    device->SetRenderState(D3DRS_ZENABLE, FALSE);
    device->SetFVF(D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_TEX1);   // ModelVertex, as the callers set it
    device->SetTexture(0, nullptr);
    D3DMATRIX identity = {};
    identity._11 = identity._22 = identity._33 = identity._44 = 1.0f;
    device->SetTransform(D3DTS_WORLD, &identity);
    bool streams = false;
    int made = 0;
    for (const ModelMesh& mesh : model.meshes) {
        if (mesh.indices.size() < 3) continue;
        auto have = g_buffers.find(&mesh);
        if (have != g_buffers.end() && (have->second.vb || have->second.failed)) continue;   // made by an earlier call
        if (made > 0) {
            QueryPerformanceCounter(&wnow);
            if (ModelMs(wt0, wnow) >= budgetMs) { all = false; break; }
        }
        ++made;
        if (MeshBuffers* b = BuffersFor(device, mesh, false, mesh.vertices.data(), 0)) {
            device->SetStreamSource(0, b->vb, 0, sizeof(ModelVertex));
            device->SetIndices(b->ib);
            device->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, static_cast<UINT>(mesh.vertices.size()), 0,
                                         static_cast<UINT>(mesh.indices.size() / 3));
            streams = true;
        }
    }
    if (streams) {
        device->SetStreamSource(0, nullptr, 0, 0);
        device->SetIndices(nullptr);
    }
    device->SetFVF(fvf);
    device->SetRenderState(D3DRS_COLORWRITEENABLE, colorWrite);
    device->SetRenderState(D3DRS_ZWRITEENABLE, zWrite);
    device->SetRenderState(D3DRS_ZENABLE, zEnable);
    return all;
}

size_t g_warmModelCursor = 0;   // unused since FIX-PERF-VSWITCH (kept for ModelsReleaseDevice)

// FIX-PERF-VSWITCH: the warm-up as an ordered list of steps, a model at a time (its textures,
// then its buffers), in the order the street views need them: the street furniture and map
// objects first (all of them are in the first street frame), then the people (the crowd round
// the player is), then the cars (the traffic arrives over seconds). Before, every texture of
// every model came first in manifest order (the 70 cars before the people), then every
// model's buffers: 30-40 s of a level, so the first V usually found the people cold.
struct WarmStep {
    uint32_t model;      // index into g_models
    int8_t kind;         // 0 texture (file), 1 the model's buffers, 2 spare skin buffers
    std::string file;
};
std::vector<WarmStep> g_warmSteps;
size_t g_warmStep = 0;
std::vector<uint32_t> g_warmBumped;      // models asked for first (ModelsWarmFirst), not yet queued
IDirect3DQuery9* g_warmQuery = nullptr;  // the last batch's end, so the next waits for the driver
bool g_warmQueryPending = false;
LARGE_INTEGER g_warmStart = {};
int g_warmDoneTextures = 0;
size_t g_warmDoneBytes = 0;
UINT g_skinSpareBytes = 0;               // the largest skinned mesh's vertex bytes (spare skin buffers)
int g_skinSpares = 0;

int WarmGroup(const Model& m) {
    const std::string& n = m.name;
    if (!n.empty() && n[0] >= '0' && n[0] <= '9') return 2;   // 0NN_* cars
    if (n.compare(0, 5, "human") == 0 || n.compare(0, 9, "character") == 0 || m.skinned) return 1;
    return 0;
}

void AppendModelSteps(uint32_t index, std::vector<char>* queued) {
    if (index >= g_models.size() || (*queued)[index]) return;
    (*queued)[index] = 1;
    const Model& m = g_models[index];
    for (const ModelMesh& mesh : m.meshes)
        if (!mesh.texture.empty()) g_warmSteps.push_back({index, 0, mesh.texture});
    g_warmSteps.push_back({index, 1, std::string()});
}

void BuildWarmList() {
    if (!g_warmSteps.empty() || g_models.empty()) return;
    std::vector<char> queued(g_models.size(), 0);
    for (int group = 0; group < 3; ++group) {
        for (uint32_t i = 0; i < g_models.size(); ++i) {
            if (WarmGroup(g_models[i]) != group) continue;
            AppendModelSteps(i, &queued);
            if (group == 1 && g_models[i].skinned) {
                for (const ModelMesh& mesh : g_models[i].meshes)
                    if (mesh.skin >= 0) g_skinSpareBytes = (std::max)(g_skinSpareBytes, static_cast<UINT>(mesh.vertices.size() * sizeof(ModelVertex)));
            }
        }
        // The spare skin buffers once the people's own resources are up (before the cars).
        if (group == 1 && g_skinSpareBytes) g_warmSteps.push_back({0, 2, std::string()});
        if (group == 1) {   // PEDS-FACES: the swap-in maps (hair colours "~hcN", cap colours "~cN"): no mesh names them
            WIN32_FIND_DATAA fd; int n = 0;
            HANDLE f = FindFirstFileA((g_folder + "\\*~*.tga").c_str(), &fd);
            if (f != INVALID_HANDLE_VALUE) {
                do {   // (the wildcard also matches 8.3 short names, which all hold a ~: the long name must)
                    if (strchr(fd.cFileName, '~')) { g_warmSteps.push_back({0, 0, fd.cFileName}); ++n; }
                } while (FindNextFileA(f, &fd));
                FindClose(f);
            }
            Log("models: %d swap-in textures (hair and cap colours) queued for the warm-up", n);
        }
    }
    // The texture files in the same order for the reader thread, each once.
    std::set<std::string> seen;
    for (const WarmStep& st : g_warmSteps)
        if (st.kind == 0 && seen.insert(st.file).second) g_warmList.push_back(st.file);
}

void StartTexturePrefetch() {
    if (g_prefetchStarted || g_models.empty()) return;
    BuildWarmList();
    InitializeCriticalSection(&g_prefetchLock);
    g_prefetchList = g_warmList;
    if (HANDLE thread = CreateThread(nullptr, 0, PrefetchThread, nullptr, 0, nullptr)) {
        SetThreadPriority(thread, THREAD_PRIORITY_BELOW_NORMAL);
        CloseHandle(thread);
        InterlockedExchange(&g_prefetchStarted, 1);
        Log("models: reading %zu model textures ahead on a thread of their own", g_prefetchList.size());
    } else {
        DeleteCriticalSection(&g_prefetchLock);
    }
}

void ModelsWarmFirst(const Model* model) {
    if (!model || !g_loaded) return;
    for (uint32_t i = 0; i < g_models.size(); ++i)
        if (&g_models[i] == model) { g_warmBumped.push_back(i); return; }
}

// Spare skin buffers, made and written once ahead of the first street frame: the first lock of a
// new dynamic buffer waits for everything the driver has queued (285 ms for the first person drawn
// at the first V, out/vsw_probe3), so the crowd's first poses take these instead (SkinBufferFor).
constexpr int kSkinSpares = 40;
void MakeSkinSpares(IDirect3DDevice9* device, int count) {
    if (!g_skinSpareBytes) return;
    std::vector<uint8_t> zero(g_skinSpareBytes, 0);
    for (int k = 0; k < count && g_skinSpares < kSkinSpares; ++k) {
        IDirect3DVertexBuffer9* vb = nullptr;
        if (FAILED(device->CreateVertexBuffer(g_skinSpareBytes, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &vb, nullptr)) || !vb) {
            g_skinSpares = kSkinSpares;
            return;
        }
        void* data = nullptr;
        if (SUCCEEDED(vb->Lock(0, g_skinSpareBytes, &data, D3DLOCK_DISCARD)) && data) {
            memcpy(data, zero.data(), g_skinSpareBytes);
            vb->Unlock();
        }
        g_skinFree.emplace(g_skinSpareBytes, vb);
        ++g_skinSpares;
    }
}

// FIX-PERF-VSWITCH: a street prop, the player's avatar (zone tints) and a car (paint tint, soft
// paint when on) drawn once with the caller's states (the ghost street frame's lighting and fog,
// world_view.cpp), so the driver builds the GL programs those draws need before the first V.
// The caller has pointed the device at targets nothing shows.
void ModelsGhostDraws(IDirect3DDevice9* device, const gta2::Mat4& at) {
    if (!device || !g_loaded || g_models.empty()) return;
    g_modelGhost = true;
    const double stats[6] = {g_modelStats[0], g_modelStats[1], g_modelStats[2], g_modelStats[3], g_modelStats[4], g_modelStats[5]};
    const int drawn = g_drawn;
    device->SetFVF(D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_TEX1);
    device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    device->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    if (const Model* lamp = ModelForProp("lamp")) ModelDraw(device, *lamp, at, nullptr, 0.0f);
    if (const Model* hero = ModelForPedestrian()) {
        const float top[3] = {1.0f, 1.0f, 1.0f}, bottom[3] = {1.0f, 1.0f, 1.0f}, hair[3] = {1.0f, 1.0f, 1.0f};
        ModelSetZoneTints(top, bottom, hair);
        ModelDraw(device, *hero, at, hero->animations.empty() ? nullptr : &hero->animations.front(), 0.0f);
        ModelSetZoneTints(nullptr, nullptr, nullptr);
        ModelDraw(device, *hero, at, hero->animations.empty() ? nullptr : &hero->animations.front(), 0.0f);
    }
    for (const Model& m : g_models) {
        if (WarmGroup(m) != 2) continue;
        const float paint[3] = {1.0f, 1.0f, 1.0f};
        ModelSetPaintTint(paint);
        ModelDraw(device, m, at, nullptr, 0.0f);
        ModelSetPaintTint(nullptr);
        ModelDraw(device, m, at, nullptr, 0.0f);
        break;
    }
    device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    for (int i = 0; i < 6; ++i) g_modelStats[i] = stats[i];
    g_drawn = drawn;
    g_modelGhost = false;
}

// Every model texture created and uploaded, and every model's buffers, ahead of their first use,
// a model at a time in the order above. Bounded by time rather than by count (PERF-2: two
// textures a frame cost 5 ms typically and up to 98 ms in one frame): steps are taken while the
// frame's warm-up has used less than budgetMs, at most `perFrame` textures and a byte budget,
// and a texture whose file the reader thread has not delivered yet waits for a later frame.
// FIX-PERF-VSWITCH: and never ahead of the driver. The budget counted only the time to queue the
// work, not the driver's time to do it; the queue grew through the classic view and whatever
// frame next waited on the driver paid for all of it (the first V). An event query after each
// batch holds the next batch until the driver has finished the last.
// FIX-PERF-5: why the warm-up waits, counted, and a progress line every 10 s while it runs.
constexpr int kWarmQueryFrames = 6, kWarmFileFrames = 10;
int g_warmQueryFrames = 0, g_warmFileFrames = 0;
long g_warmCalls = 0, g_warmQueryWaits = 0, g_warmQueryTimeouts = 0, g_warmFileWaits = 0, g_warmFileForced = 0, g_warmBudgetStops = 0;
void WarmProgressLine(int remaining) {
    static LARGE_INTEGER last = {};
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (last.QuadPart && ModelMs(last, now) < 10000.0) return;
    last = now;
    Log("models: warm-up progress: %.1f s, step %zu of %zu (%d left), %d textures %zu MB; frames %ld: waited on the driver %ld "
        "(gone ahead %ld), on the file reader %ld (read here %ld), budget full %ld",
        ModelMs(g_warmStart, now) / 1000.0, g_warmStep, g_warmSteps.size(), remaining, g_warmDoneTextures, g_warmDoneBytes >> 20, g_warmCalls,
        g_warmQueryWaits, g_warmQueryTimeouts, g_warmFileWaits, g_warmFileForced, g_warmBudgetStops);
}

void StartOwnPaintThread();
int ModelsWarmTextures(IDirect3DDevice9* device, int perFrame, double kWarmBudgetMs) {
    if (!device || !g_loaded) return 0;
    // QA5090-HITCH3: every car model's own paint measured on its thread from the level's first frame. It started at
    // 150 classic frames or at the first car; a run that went to a street view at once (a warp 13 s into soak A)
    // measured each new car's paint on the render thread in IdentityForVehicle (four in one frame: identity 55.9 ms of
    // a 174 ms hitch).
    StartOwnPaintThread();
    // QA5090-HITCH3: the generated door card (VEHICLE-ART-26, 45 ms on Tokyo) with the level, not at the first door swung.
    if (!g_textures.count("doortrim|card")) TextureFor(device, "doortrim|card");
    BuildWarmList();
    if (!g_prefetchSoften && g_softPaintSetting && !RemixApiAvailable() && SoftPaintCaps(device)) InterlockedExchange(&g_prefetchSoften, 1);
    const int remaining = static_cast<int>(g_warmSteps.size() - (std::min)(g_warmStep, g_warmSteps.size())) +
                          static_cast<int>(g_warmBumped.size());
    if (remaining == 0) return 0;
    if (!g_warmStart.QuadPart) QueryPerformanceCounter(&g_warmStart);
    ++g_warmCalls;
    WarmProgressLine(remaining);
    if (g_warmQueryPending && g_warmQuery) {
        // FIX-PERF-5: flushed, and never held more than kWarmQueryFrames frames (an event the device does not
        // answer promptly - the RTX Remix bridge - otherwise paces the whole warm-up to the answer).
        const HRESULT r = g_warmQuery->GetData(nullptr, 0, D3DGETDATA_FLUSH);
        if (r == S_FALSE && ++g_warmQueryFrames < kWarmQueryFrames) { ++g_warmQueryWaits; return remaining; }
        if (r == S_FALSE) ++g_warmQueryTimeouts;
        g_warmQueryPending = false;
        g_warmQueryFrames = 0;
    }
    // A model asked for first: its steps go in front of the queue (each step is idempotent, so
    // the ones met again later in the queue cost a map lookup).
    if (!g_warmBumped.empty()) {
        std::vector<WarmStep> front;
        for (uint32_t i : g_warmBumped) {
            const Model& m = g_models[i];
            for (const ModelMesh& mesh : m.meshes)
                if (!mesh.texture.empty() && !g_textures.count(mesh.texture)) front.push_back({i, 0, mesh.texture});
            front.push_back({i, 1, std::string()});
        }
        g_warmBumped.clear();
        g_warmSteps.insert(g_warmSteps.begin() + static_cast<std::ptrdiff_t>((std::min)(g_warmStep, g_warmSteps.size())), front.begin(), front.end());
    }
    const size_t byteBudget = perFrame >= 32 ? (24u << 20) : perFrame >= 8 ? (12u << 20) : (3u << 20);   // FIX-PERF-5: 24 MB in classic
    LARGE_INTEGER t0, now;
    QueryPerformanceCounter(&t0);
    int done = 0;
    size_t bytes = 0;
    bool issued = false;
    while (g_warmStep < g_warmSteps.size() && done < perFrame && bytes < byteBudget) {
        const WarmStep& st = g_warmSteps[g_warmStep];
        if (st.kind == 0) {
            if (!g_textures.count(st.file)) {
                // The reader's next: not this frame. FIX-PERF-5: but a file the reader is not bringing (it failed to
                // read it, or a model asked for first sits behind 96 MB of files nobody has taken yet) is read
                // here after kWarmFileFrames frames rather than waited for until play draws it.
                if (!PrefetchReady(st.file) && ++g_warmFileFrames < kWarmFileFrames) { ++g_warmFileWaits; break; }
                if (g_warmFileFrames >= kWarmFileFrames && ++g_warmFileForced <= 8)
                    Log("models: warm-up: %s not delivered by the reader after %d frames: read here", st.file.c_str(), kWarmFileFrames);
                g_warmFileFrames = 0;
                IDirect3DTexture9* tex = TextureFor(device, st.file);
                WarmTexture(device, tex);
                D3DSURFACE_DESC desc = {};
                if (tex && SUCCEEDED(tex->GetLevelDesc(0, &desc))) bytes += static_cast<size_t>(desc.Width) * desc.Height * 4;
                ++done;
                ++g_warmDoneTextures;
                issued = true;
            }
        } else if (st.kind == 1) {
            const Model& m = g_models[st.model];
            bool cold = false;
            for (const ModelMesh& mesh : m.meshes)
                if (mesh.indices.size() >= 3 && !g_buffers.count(&mesh)) { cold = true; break; }
            // QA5090-HITCH: a car's glass masks and its Remix glass splits made on a thread during the warm-up,
            // not at its first draw in a street view (the first V in a car split every car in view: 380 ms).
            if (RemixApiAvailable() && WarmGroup(m) == 2) CarGlassRequestMasks(m);
            // QA5090-HITCH: a figure's Remix layer-prim test (a texel readback) and its zone split (~7 ms), both the
            // same for every tint, made here rather than at its first street-view draw (eight new figures at the
            // first V in a car cost 80 ms in one frame on the 5090).
            // (The street views set the bake flag at their first frame; the warm-up runs before it, in the classic view.)
            if (RemixApiAvailable() && WarmGroup(m) == 1 && IdentityBakeTints()) {
                const bool bakeWas = g_bakeTints;
                g_bakeTints = true;
                for (const ModelMesh& mesh : m.meshes)
                    if (g_paintRests.count(mesh.texture) && LayerPrimFor(device, mesh.texture))
                        FigureZoneSplitFor(device, m, mesh);
                g_bakeTints = bakeWas;
            }
            if (cold) {
                QueryPerformanceCounter(&now);
                const bool all = WarmModelBuffers(device, m, (std::max)(0.5, kWarmBudgetMs - ModelMs(t0, now)));
                for (const ModelMesh& mesh : m.meshes) bytes += mesh.vertices.size() * sizeof(ModelVertex) + mesh.indices.size() * 4;
                issued = true;
                if (!all) { ++g_warmBudgetStops; break; }   // QA5090-HITCH3: the rest of this model next frame (same step)
            }
        } else {
            if (g_skinSpares < kSkinSpares) {
                MakeSkinSpares(device, 8);
                bytes += static_cast<size_t>(g_skinSpareBytes) * 8;
                issued = true;
                if (g_skinSpares < kSkinSpares) { QueryPerformanceCounter(&now); if (ModelMs(t0, now) > kWarmBudgetMs) break; continue; }
            }
        }
        ++g_warmStep;
        QueryPerformanceCounter(&now);
        if (ModelMs(t0, now) > kWarmBudgetMs) { ++g_warmBudgetStops; break; }
    }
    g_warmDoneBytes += bytes;
    if (issued) {
        if (!g_warmQuery && FAILED(device->CreateQuery(D3DQUERYTYPE_EVENT, &g_warmQuery))) g_warmQuery = nullptr;
        if (g_warmQuery && SUCCEEDED(g_warmQuery->Issue(D3DISSUE_END))) g_warmQueryPending = true;
    }
    const int left = static_cast<int>(g_warmSteps.size() - (std::min)(g_warmStep, g_warmSteps.size()));
    // Progress, a line per group finished and at the end: how far the warm-up was at the first V.
    static int lastGroup = 0;
    int group = 3;   // the lowest group with steps still to do
    for (size_t k = g_warmStep; k < g_warmSteps.size() && group > lastGroup; ++k) group = (std::min)(group, WarmGroup(g_models[g_warmSteps[k].model]));
    if (group > lastGroup) {
        QueryPerformanceCounter(&now);
        static const char* kNames[] = {"street furniture and objects", "people", "cars"};
        for (int g = lastGroup; g < group && g < 3; ++g)
            Log("models: warm-up: %s ready, %.1f s after it began (%d textures, %zu MB so far)", kNames[g], ModelMs(g_warmStart, now) / 1000.0,
                g_warmDoneTextures, g_warmDoneBytes >> 20);
        lastGroup = group;
    }
    return left;
}

bool ModelNodeWorld(const Model& model, const char* name, const ModelAnimation* animation, float time,
                    const ModelAnimation* second, float secondTime, float weight, gta2::Mat4* out) {
    int index = -1;
    for (size_t i = 0; i < model.nodes.size(); ++i) {
        if (strcmp(model.nodes[i].name, name) == 0) { index = static_cast<int>(i); break; }
    }
    if (index < 0) return false;
    if (!second || weight <= 1e-3f) { second = nullptr; secondTime = 0.0f; weight = 0.0f; }
    static thread_local std::vector<gta2::Mat4> worlds;   // FIX-PERF-5: reused (one matrix is copied out)
    NodeWorldsBlend(model, animation, time, second, secondTime, weight, &worlds);
    *out = worlds[static_cast<size_t>(index)];
    return true;
}


// ---- FIX-GETUP: the get-up clips ------------------------------------------------------------------------------
// GTA2 knocks a person down and stands him up again; the figure used to get up by playing its fall backwards, a
// stiff plank tipping up about the pelvis (from the back the legs swept up through the road, from the front a
// dive in reverse), then turned on the spot to the game's facing. These clips are a real get-up, built for each
// avatar at first use from key poses on the Biped skeleton, in the language of tools/gen_ped_clips.py (turns
// about the avatar's own axes, x right... -x his right, y up, z forward, applied over the idle's first frame and
// resolved root-down):
//   from the back:  sit up onto the elbows, sit up with the knees drawn in and a hand planted behind the hip,
//                   weight forward onto the feet into a crouch (the hand pushing off the road), rise, stand;
//   from the front: hands under the shoulders, push up onto hands and knees, kneel up on one knee with the other
//                   foot planted ahead, rise off that foot, stand.
// The first frame is exactly the lying clip's last (the pose the body lies in), the last the idle's first. The
// root is solved per frame (30 a second): its height puts the lowest joint on the ground (each joint at its own
// clearance, nothing below the road), and across the road it keeps the joint that carries him in place (the
// pelvis, the hands, a knee, the planted foot), so nothing slides. Where he ends up standing (ahead of where his
// pelvis lay) is returned so the renderer can draw the clip from there.
namespace {
struct GuQ { float x, y, z, w; };
GuQ GuMul(const GuQ& a, const GuQ& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
GuQ GuInv(const GuQ& q) { return {-q.x, -q.y, -q.z, q.w}; }
GuQ GuNorm(GuQ q) {
    const float l = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (l > 1e-8f) { q.x /= l; q.y /= l; q.z /= l; q.w /= l; }
    return q;
}
GuQ GuNlerp(const GuQ& a, GuQ b, float f) {
    if (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0.0f) { b.x = -b.x; b.y = -b.y; b.z = -b.z; b.w = -b.w; }
    return GuNorm({a.x + (b.x - a.x) * f, a.y + (b.y - a.y) * f, a.z + (b.z - a.z) * f, a.w + (b.w - a.w) * f});
}
// A turn about one of the avatar's axes: 'r' his right (-x: +deg swings a hanging limb forward, tips the torso
// back), 'u' up (+deg turns forward toward +x, his left), 'f' forward (+deg swings a hanging limb toward +x).
GuQ GuAxis(char axis, float deg) {
    const float h = 0.5f * deg * 0.01745329f, s = std::sin(h);
    if (axis == 'r') return {-s, 0.0f, 0.0f, std::cos(h)};
    if (axis == 'u') return {0.0f, s, 0.0f, std::cos(h)};
    return {0.0f, 0.0f, s, std::cos(h)};
}
struct GuTurn { const char* joint; char axis; float deg; };
struct GuKey {
    float time;
    std::vector<GuTurn> turns;
    int anchor;   // what carries him from this key to the next: 0 pelvis, 1 the hands, 2 the feet, 3 left knee, 4 right foot
};
constexpr const char* kGuRoot = "Bip01";
// From the back. (Net pitches in the comments: a limb's angle from hanging straight down, + forward; the torso's
// from upright, + leaning back. A child's turn adds to its parent's.)
std::vector<GuKey> GuFromBack() {
    return {
        // sitting up onto the elbows: torso 60 back (30 off the road), chin in, knees starting to bend, elbows
        // down behind the shoulders, forearms on the road
        {0.40f, {{kGuRoot, 'r', 60}, {"Bip01 Spine1", 'r', -10}, {"Bip01 Spine2", 'r', -10}, {"Bip01 Head", 'r', -25},
                 {"Bip01 R Thigh", 'r', 45}, {"Bip01 L Thigh", 'r', 45}, {"Bip01 R Calf", 'r', -30}, {"Bip01 L Calf", 'r', -30},
                 {"Bip01 R UpperArm", 'f', -15}, {"Bip01 R UpperArm", 'r', -75}, {"Bip01 R Forearm", 'r', 100},
                 {"Bip01 L UpperArm", 'f', 15}, {"Bip01 L UpperArm", 'r', -75}, {"Bip01 L Forearm", 'r', 100}}, 0},
        // sitting up: torso 20 back, curled over the knees, knees up (thigh 140), feet drawn in flat (shin 30),
        // knees a little apart; the right hand planted behind the hip, the left forearm over the knee
        {0.80f, {{kGuRoot, 'r', 20}, {"Bip01 Spine1", 'r', -15}, {"Bip01 Spine2", 'r', -10}, {"Bip01 Head", 'r', -5},
                 {"Bip01 R Thigh", 'r', 120}, {"Bip01 L Thigh", 'r', 120}, {"Bip01 R Thigh", 'u', -12}, {"Bip01 L Thigh", 'u', 12}, {"Bip01 R Calf", 'r', -110}, {"Bip01 L Calf", 'r', -110},
                 {"Bip01 R Foot", 'r', -30}, {"Bip01 L Foot", 'r', -30},
                 {"Bip01 R UpperArm", 'f', -20}, {"Bip01 R UpperArm", 'r', -25},
                 {"Bip01 L UpperArm", 'f', 10}, {"Bip01 L UpperArm", 'r', 60}, {"Bip01 L Forearm", 'r', 30}}, 2},
        // over onto the feet: a deep crouch, torso 35 forward, the right hand on the road beside the foot pushing,
        // the left forearm on the knee, looking ahead
        {1.15f, {{kGuRoot, 'r', -35}, {"Bip01 Spine1", 'r', -10}, {"Bip01 Head", 'r', 20},
                 {"Bip01 R Thigh", 'r', 150}, {"Bip01 L Thigh", 'r', 150}, {"Bip01 R Thigh", 'u', -8}, {"Bip01 L Thigh", 'u', 8}, {"Bip01 R Calf", 'r', -140}, {"Bip01 L Calf", 'r', -140},
                 {"Bip01 R Foot", 'r', 25}, {"Bip01 L Foot", 'r', 25},
                 {"Bip01 R UpperArm", 'f', -15}, {"Bip01 R UpperArm", 'r', 45}, {"Bip01 R Forearm", 'r', 10}, {"Bip01 R Hand", 'r', 75},
                 {"Bip01 L UpperArm", 'r', 80}, {"Bip01 L Forearm", 'r', 40}}, 2},
        // rising: torso 20 forward, thighs 45, shins 15 forward, the hands coming off
        {1.50f, {{kGuRoot, 'r', -20}, {"Bip01 Head", 'r', 10},
                 {"Bip01 R Thigh", 'r', 65}, {"Bip01 L Thigh", 'r', 65}, {"Bip01 R Calf", 'r', -60}, {"Bip01 L Calf", 'r', -60},
                 {"Bip01 R Foot", 'r', 15}, {"Bip01 L Foot", 'r', 15},
                 {"Bip01 R UpperArm", 'f', -10}, {"Bip01 R UpperArm", 'r', 30}, {"Bip01 R Forearm", 'r', 25},
                 {"Bip01 L UpperArm", 'f', 10}, {"Bip01 L UpperArm", 'r', 30}, {"Bip01 L Forearm", 'r', 25}}, 2},
    };
}
constexpr float kGuBackLen = 1.85f;
// From the front.
std::vector<GuKey> GuFromFront() {
    return {
        // hands under the shoulders, head up, legs together, toes tucked
        // (MOTION-QA-4: the hands flat on the road, fingers ahead, not hanging off the wrists fingers-down)
        {0.40f, {{kGuRoot, 'r', -90}, {"Bip01 Head", 'r', 25},
                 {"Bip01 R UpperArm", 'r', 50}, {"Bip01 R Forearm", 'r', 60}, {"Bip01 L UpperArm", 'r', 50}, {"Bip01 L Forearm", 'r', 60},
                 {"Bip01 R Hand", 'r', 70}, {"Bip01 L Hand", 'r', 70}}, 1},
        // pushed up onto hands and knees: back level, arms straight down, thighs straight down, shins on the road
        {0.85f, {{kGuRoot, 'r', -85}, {"Bip01 Spine1", 'r', 5}, {"Bip01 Head", 'r', 20},
                 {"Bip01 R UpperArm", 'r', 85}, {"Bip01 L UpperArm", 'r', 85}, {"Bip01 R Hand", 'r', 85}, {"Bip01 L Hand", 'r', 85},
                 {"Bip01 R Thigh", 'r', 85}, {"Bip01 L Thigh", 'r', 85}, {"Bip01 R Calf", 'r', -90}, {"Bip01 L Calf", 'r', -90}}, 3},
        // kneeling up on the left knee, the right foot planted a short step ahead (MOTION-QA-3: was 105/20 degrees of
        // thigh, a long stride that ended the rise in a wide lunge), the right hand pressing on that knee
        {1.25f, {{kGuRoot, 'r', -25}, {"Bip01 Head", 'r', 10},
                 {"Bip01 R Thigh", 'r', 90}, {"Bip01 R Calf", 'r', -95}, {"Bip01 R Foot", 'r', 10},
                 {"Bip01 L Thigh", 'r', 5}, {"Bip01 L Calf", 'r', -90}, {"Bip01 L Foot", 'r', -25},
                 {"Bip01 R UpperArm", 'r', 60}, {"Bip01 R Forearm", 'r', 25}, {"Bip01 L UpperArm", 'r', 20}, {"Bip01 L Forearm", 'r', 10}}, 4},
        // rising off the right foot, the left foot brought in under the hips as the knee leaves the road (was a
        // split stance, the left leg trailing 10 degrees behind: the wide lunge)
        {1.65f, {{kGuRoot, 'r', -12}, {"Bip01 Head", 'r', 5},
                 {"Bip01 R Thigh", 'r', 40}, {"Bip01 R Calf", 'r', -45}, {"Bip01 R Foot", 'r', 10},
                 {"Bip01 L Thigh", 'r', 25}, {"Bip01 L Calf", 'r', -40}, {"Bip01 L Foot", 'r', 5},
                 {"Bip01 R UpperArm", 'r', 25}, {"Bip01 R Forearm", 'r', 15}, {"Bip01 L UpperArm", 'r', 5}, {"Bip01 L Forearm", 'r', 10}}, 4},
    };
}
constexpr float kGuFrontLen = 2.0f;

struct GuClip {
    ModelAnimation clip;
    ModelGetUpInfo info;
};
std::map<std::pair<const Model*, std::string>, std::unique_ptr<GuClip>> g_getUpClips;
}   // namespace

const ModelAnimation* ModelGetUpClip(const Model& model, const char* lyingClip, bool fromFront, const ModelGetUpInfo** info) {
    const std::pair<const Model*, std::string> key(&model, std::string(lyingClip) + (fromFront ? "/f" : "/b"));
    auto found = g_getUpClips.find(key);
    if (found != g_getUpClips.end()) {
        if (!found->second) return nullptr;
        if (info) *info = &found->second->info;
        return &found->second->clip;
    }
    g_getUpClips[key] = nullptr;   // tried once
    const ModelAnimation* lie = model.Animation(lyingClip);
    const ModelAnimation* idle = model.Animation("idle");
    const size_t n = model.nodes.size();
    auto find = [&](const char* name) { for (size_t i = 0; i < n; ++i) if (strcmp(model.nodes[i].name, name) == 0) return static_cast<int>(i); return -1; };
    const int root = find(kGuRoot), pel = find("Bip01 Pelvis");
    if (!lie || !idle || root < 0 || pel < 0 || lie->length <= 0.0f || n == 0) return nullptr;
    // Root-down order.
    std::vector<int> order;
    {
        std::vector<char> done(n, 0);
        for (size_t s = 0; s < n; ++s) {
            std::vector<int> chain;
            for (int i = static_cast<int>(s), g = 0; i >= 0 && !done[static_cast<size_t>(i)] && g < 64; i = model.nodes[static_cast<size_t>(i)].parent, ++g) chain.push_back(i);
            for (auto it = chain.rbegin(); it != chain.rend(); ++it) { done[static_cast<size_t>(*it)] = 1; order.push_back(*it); }
        }
        if (order.size() != n) return nullptr;
    }
    // The base (the idle's first frame over the rest pose) and the lying pose (the lying clip's last frame).
    std::vector<gta2::Vec3> bt(n), bs(n), lt, ls;
    std::vector<std::array<float, 4>> bq(n), lq;
    for (size_t i = 0; i < n; ++i) { bt[i] = model.nodes[i].translation; bs[i] = model.nodes[i].scale; memcpy(bq[i].data(), model.nodes[i].rotation, sizeof(float) * 4); }
    lt = bt; ls = bs; lq = bq;
    SampleClip(model, idle, 0.0f, &bt, &bq, &bs);
    // (the lying pose over the rest pose, as the store draws the lying clip: a joint it has no channel for stays at rest)
    SampleClip(model, lie, lie->length - 0.0005f, &lt, &lq, &ls);
    auto toQ = [](const std::array<float, 4>& a) { return GuQ{a[0], a[1], a[2], a[3]}; };
    // A key's local rotations: its turns as world turns about each joint over the base, resolved root-down.
    auto pose = [&](const std::vector<GuTurn>& turns, std::vector<GuQ>* out) {
        out->assign(n, GuQ{0, 0, 0, 1});
        std::vector<GuQ> wr(n);
        for (int i : order) {
            const int p = model.nodes[static_cast<size_t>(i)].parent;
            const GuQ pw = p < 0 ? GuQ{0, 0, 0, 1} : wr[static_cast<size_t>(p)];
            GuQ q = toQ(bq[static_cast<size_t>(i)]);
            for (const GuTurn& t : turns)
                if (strcmp(t.joint, model.nodes[static_cast<size_t>(i)].name) == 0)
                    q = GuNorm(GuMul(GuInv(pw), GuMul(GuAxis(t.axis, t.deg), GuMul(pw, q))));
            (*out)[static_cast<size_t>(i)] = q;
            wr[static_cast<size_t>(i)] = GuNorm(GuMul(pw, q));
        }
    };
    const std::vector<GuKey> mid = fromFront ? GuFromFront() : GuFromBack();
    const float len = fromFront ? kGuFrontLen : kGuBackLen;
    struct K { float time; std::vector<GuQ> q; int anchor; };
    std::vector<K> keys;
    {
        K k0{0.0f, {}, 0};
        for (size_t i = 0; i < n; ++i) k0.q.push_back(toQ(lq[i]));
        keys.push_back(k0);
        for (const GuKey& g : mid) { K k{g.time, {}, g.anchor}; pose(g.turns, &k.q); keys.push_back(k); }
        K kn{len, {}, 2};
        for (size_t i = 0; i < n; ++i) kn.q.push_back(toQ(bq[i]));
        keys.push_back(kn);
    }
    // Forward kinematics as the store draws (row vectors: world = local x parent), the root's translation given.
    // The joints' own translations (mocap avatars key some): the lying clip's at the first frame, the idle's after,
    // drawn as channels too so the store draws what is solved here.
    std::vector<gta2::Vec3> curT = bt;
    auto fk = [&](const std::vector<GuQ>& q, const gta2::Vec3& rootT, std::vector<gta2::Mat4>* w) {
        w->resize(n);
        for (int i : order) {
            const size_t u = static_cast<size_t>(i);
            const float qa[4] = {q[u].x, q[u].y, q[u].z, q[u].w};
            const gta2::Mat4 local = Compose(i == root ? rootT : curT[u], qa, bs[u]);
            const int p = model.nodes[u].parent;
            (*w)[u] = p < 0 ? local : Multiply(local, (*w)[static_cast<size_t>(p)]);
        }
    };
    // The root's parent frame (to turn a model-space shift into the root's own translation).
    gta2::Mat4 parentW;   // identity unless the root has a parent
    {
        std::vector<gta2::Mat4> w;
        std::vector<GuQ> q0(n);
        for (size_t i = 0; i < n; ++i) q0[i] = toQ(bq[i]);
        fk(q0, bt[static_cast<size_t>(root)], &w);
        const int rp = model.nodes[static_cast<size_t>(root)].parent;
        if (rp >= 0) parentW = w[static_cast<size_t>(rp)];
    }
    // Model-space shift -> the root's translation: solve shift = d * parentW(3x3) for d (row vector).
    auto toLocal = [&](const gta2::Vec3& d) {
        const float* m0 = parentW.m[0]; const float* m1 = parentW.m[1]; const float* m2 = parentW.m[2];
        const float det = m0[0] * (m1[1] * m2[2] - m1[2] * m2[1]) - m0[1] * (m1[0] * m2[2] - m1[2] * m2[0]) + m0[2] * (m1[0] * m2[1] - m1[1] * m2[0]);
        if (std::fabs(det) < 1e-12f) return d;
        // inverse of M (rows m0..m2), then d * M^-1
        float inv[3][3];
        inv[0][0] = (m1[1] * m2[2] - m1[2] * m2[1]) / det; inv[0][1] = (m0[2] * m2[1] - m0[1] * m2[2]) / det; inv[0][2] = (m0[1] * m1[2] - m0[2] * m1[1]) / det;
        inv[1][0] = (m1[2] * m2[0] - m1[0] * m2[2]) / det; inv[1][1] = (m0[0] * m2[2] - m0[2] * m2[0]) / det; inv[1][2] = (m0[2] * m1[0] - m0[0] * m1[2]) / det;
        inv[2][0] = (m1[0] * m2[1] - m1[1] * m2[0]) / det; inv[2][1] = (m0[1] * m2[0] - m0[0] * m2[1]) / det; inv[2][2] = (m0[0] * m1[1] - m0[1] * m1[0]) / det;
        gta2::Vec3 o;
        o.x = d.x * inv[0][0] + d.y * inv[1][0] + d.z * inv[2][0];
        o.y = d.x * inv[0][1] + d.y * inv[1][1] + d.z * inv[2][1];
        o.z = d.x * inv[0][2] + d.y * inv[1][2] + d.z * inv[2][2];
        return o;
    };
    // The ground and each joint's clearance over it: the feet and toes from the standing base pose; the rest in
    // parts of the standing pelvis height.
    std::vector<gta2::Mat4> w;
    fk(keys.back().q, bt[static_cast<size_t>(root)], &w);
    const float ground = model.boundsMin.y;
    const float H = w[static_cast<size_t>(pel)].m[3][1] - ground;
    if (!(H > 1e-4f)) return nullptr;
    struct Contact { int node; float clear; };
    std::vector<Contact> contacts;
    auto add = [&](const char* name, float clear, bool fromBase) {
        const int i = find(name);
        if (i < 0) return;
        contacts.push_back({i, fromBase ? (std::max)(0.0f, w[static_cast<size_t>(i)].m[3][1] - ground) : clear * H});
    };
    for (const char* f : {"Bip01 L Foot", "Bip01 R Foot", "Bip01 L Toe0", "Bip01 R Toe0"}) add(f, 0.0f, true);
    for (const char* h : {"Bip01 L Hand", "Bip01 R Hand"}) add(h, 0.04f, false);
    for (const char* e : {"Bip01 L Forearm", "Bip01 R Forearm"}) add(e, 0.05f, false);
    for (const char* k : {"Bip01 L Calf", "Bip01 R Calf"}) add(k, 0.06f, false);
    for (const char* s : {"Bip01 L UpperArm", "Bip01 R UpperArm"}) add(s, 0.07f, false);
    for (const char* s : {"Bip01 Pelvis", "Bip01 Spine", "Bip01 Spine1", "Bip01 Spine2", "Bip01 L Thigh", "Bip01 R Thigh"}) add(s, 0.10f, false);
    add("Bip01 Neck", 0.08f, false);
    add("Bip01 Head", 0.11f, false);
    const int lHand = find("Bip01 L Hand"), rHand = find("Bip01 R Hand"), lFoot = find("Bip01 L Foot"), rFoot = find("Bip01 R Foot"), lKnee = find("Bip01 L Calf");
    auto anchorAt = [&](int a, const std::vector<gta2::Mat4>& m, float* x, float* z) {
        auto P = [&](int i) { return i >= 0 ? &m[static_cast<size_t>(i)].m[3][0] : &m[static_cast<size_t>(pel)].m[3][0]; };
        if (a == 1 && lHand >= 0 && rHand >= 0) { *x = 0.5f * (P(lHand)[0] + P(rHand)[0]); *z = 0.5f * (P(lHand)[2] + P(rHand)[2]); return; }
        if (a == 2 && lFoot >= 0 && rFoot >= 0) { *x = 0.5f * (P(lFoot)[0] + P(rFoot)[0]); *z = 0.5f * (P(lFoot)[2] + P(rFoot)[2]); return; }
        const int i = a == 3 ? lKnee : a == 4 ? rFoot : pel;
        *x = P(i)[0]; *z = P(i)[2];
    };
    // Sample at 30 a second.
    const int frames = static_cast<int>(std::ceil(len * 30.0f)) + 1;
    std::unique_ptr<GuClip> out(new GuClip());
    out->clip.name = std::string("getup_") + (fromFront ? "front:" : "back:") + lyingClip;
    out->clip.length = len;
    std::vector<ModelChannel> rot(n);
    for (size_t i = 0; i < n; ++i) { rot[i].node = static_cast<int>(i); rot[i].path = 1; }
    ModelChannel tr; tr.node = root; tr.path = 0;
    std::vector<ModelChannel> trs(n);
    for (size_t i = 0; i < n; ++i) { trs[i].node = static_cast<int>(i); trs[i].path = 0; }
    const gta2::Vec3 lieRoot = lt[static_cast<size_t>(root)];
    gta2::Vec3 shift{0.0f, 0.0f, 0.0f};   // model space, carried from segment to segment
    int seg = -1;
    float anchorX = 0.0f, anchorZ = 0.0f, startDy = 0.0f;
    std::vector<GuQ> q(n);
        for (int f = 0; f < frames; ++f) {
        const float t = (std::min)(len, static_cast<float>(f) / 30.0f);
        size_t k = 0;
        while (k + 2 < keys.size() && keys[k + 1].time <= t) ++k;
        const float span = keys[k + 1].time - keys[k].time;
        float u = span > 1e-5f ? (t - keys[k].time) / span : 1.0f;
        u = (std::max)(0.0f, (std::min)(1.0f, u));
        // eased within each key: half linear, half smoothstep (moves through a key without stopping dead)
        u = 0.5f * u + 0.5f * u * u * (3.0f - 2.0f * u);
        for (size_t i = 0; i < n; ++i) q[i] = GuNlerp(keys[k].q[i], keys[k + 1].q[i], u);
        for (size_t i = 0; i < n; ++i) {
            const gta2::Vec3& a = k == 0 ? lt[i] : bt[i];
            const gta2::Vec3& b = bt[i];
            curT[i] = {a.x + (b.x - a.x) * u, a.y + (b.y - a.y) * u, a.z + (b.z - a.z) * u};
            if (static_cast<int>(i) != root) {
                trs[i].times.push_back(t);
                trs[i].values.push_back(curT[i].x); trs[i].values.push_back(curT[i].y); trs[i].values.push_back(curT[i].z);
            }
        }
        // The root: the lying root moved by the carried shift; then over the road by the anchor, onto the ground.
        gta2::Vec3 rt = lieRoot;
        fk(q, rt, &w);
        // the root's translation turned into a model-space displacement of the whole body is linear: apply `shift`
        // as a model-space offset to every joint position read below.
        if (static_cast<int>(k) != seg) {
            // a new segment: its anchor where it is now (continuous: the shift so far keeps it)
            seg = static_cast<int>(k);
            const std::vector<gta2::Mat4>& m = w;
            float ax, az;
            anchorAt(keys[k].anchor, m, &ax, &az);
            anchorX = ax + shift.x; anchorZ = az + shift.z;
        }
        {
            float ax, az;
            anchorAt(keys[k].anchor, w, &ax, &az);
            shift.x = anchorX - ax; shift.z = anchorZ - az;
        }
        float lift = -1e9f;
        for (const Contact& c : contacts) lift = (std::max)(lift, ground + c.clear - w[static_cast<size_t>(c.node)].m[3][1]);
        if (f == 0) startDy = -lift;   // the lying pose as the lying clip has it, eased into the solved height
        const float e01 = (std::max)(0.0f, (std::min)(1.0f, t / 0.3f));
        const float ease = 1.0f - e01 * e01 * (3.0f - 2.0f * e01);
        const float dy = lift + startDy * ease;
        const gta2::Vec3 d{shift.x, dy, shift.z};
        const gta2::Vec3 dl = toLocal(d);
        const gta2::Vec3 rootT{lieRoot.x + dl.x, lieRoot.y + dl.y, lieRoot.z + dl.z};
        tr.times.push_back(t);
        tr.values.push_back(rootT.x); tr.values.push_back(rootT.y); tr.values.push_back(rootT.z);
        for (size_t i = 0; i < n; ++i) {
            rot[i].times.push_back(t);
            rot[i].values.push_back(q[i].x); rot[i].values.push_back(q[i].y); rot[i].values.push_back(q[i].z); rot[i].values.push_back(q[i].w);
        }
        out->info.pelvisX.push_back(w[static_cast<size_t>(pel)].m[3][0] + shift.x);
        out->info.pelvisZ.push_back(w[static_cast<size_t>(pel)].m[3][2] + shift.z);
        out->info.pelvisY.push_back(w[static_cast<size_t>(pel)].m[3][1] + dy - ground);
    }
    // Where he stands at the end against the idle's own pelvis (model space): the clip is shifted back by it so it
    // hands over to the idle in place, and the renderer moves the figure forward by it as the get-up starts.
    {
        std::vector<GuQ> q0(n);
        for (size_t i = 0; i < n; ++i) q0[i] = toQ(bq[i]);
        curT = bt;
        fk(q0, bt[static_cast<size_t>(root)], &w);
        out->info.endX = out->info.pelvisX.back() - w[static_cast<size_t>(pel)].m[3][0];
        out->info.endZ = out->info.pelvisZ.back() - w[static_cast<size_t>(pel)].m[3][2];
        const gta2::Vec3 el = toLocal({out->info.endX, 0.0f, out->info.endZ});
        for (size_t v = 0; v + 2 < tr.values.size(); v += 3) { tr.values[v] -= el.x; tr.values[v + 1] -= el.y; tr.values[v + 2] -= el.z; }
        for (float& x : out->info.pelvisX) x -= out->info.endX;
        for (float& z : out->info.pelvisZ) z -= out->info.endZ;
    }
    for (ModelChannel& c : rot) out->clip.channels.push_back(std::move(c));
    for (size_t i = 0; i < n; ++i) if (static_cast<int>(i) != root) out->clip.channels.push_back(std::move(trs[i]));
    out->clip.channels.push_back(std::move(tr));
    out->info.length = len;
    out->info.turnFrom = fromFront ? 1.15f : 1.0f;   // weight coming onto the feet: from here the turn to the game facing
    out->info.fromFront = fromFront;
    Log("getup: built %s for %s: %d frames, %.2f s, stands %.3f,%.3f from where the pelvis lay (pelvis height %.3f -> %.3f, H %.3f)",
        out->clip.name.c_str(), model.name.c_str(), frames, len, out->info.endX, out->info.endZ,
        out->info.pelvisY.front(), out->info.pelvisY.back(), H);
    GuClip* raw = out.get();
    g_getUpClips[key] = std::move(out);
    if (info) *info = &raw->info;
    return &raw->clip;
}

const ModelAnimation* ModelSpinAnimation(const Model& model, const char* nodeSubstring, int axis, float period) {
    std::string animName = std::string("spin:") + nodeSubstring;
    if (const ModelAnimation* have = model.Animation(animName.c_str())) return have;
    std::vector<int> nodes;
    for (size_t i = 0; i < model.nodes.size(); ++i) {
        if (strstr(model.nodes[i].name, nodeSubstring)) nodes.push_back(static_cast<int>(i));
    }
    if (nodes.empty()) return nullptr;
    // The models are owned by the store; a synthetic clip is as much part of
    // the model as an imported one, so it is added in place.
    Model& m = const_cast<Model&>(model);
    // Clips are held by pointer (map_objects keeps the main rotor's while it asks
    // for the tail's): the vector must not move when a second one is added.
    if (m.animations.capacity() < m.animations.size() + 1) m.animations.reserve(m.animations.size() + 8);
    ModelAnimation anim;
    anim.name = animName;
    anim.length = (std::max)(period, 0.02f);
    for (int n : nodes) {
        ModelChannel ch;
        ch.node = n;
        ch.path = 1;
        // Eight keys round the circle, composed over the node's own rotation,
        // so the slerp between neighbours stays well inside a quarter turn.
        const float* base = model.nodes[static_cast<size_t>(n)].rotation;
        for (int k = 0; k <= 8; ++k) {
            const float a = 6.2831853f * static_cast<float>(k) / 8.0f;
            float spin[4] = {0, 0, 0, std::cos(0.5f * a)};
            spin[axis] = std::sin(0.5f * a);
            // q = base * spin (row-vector order: the spin is applied first, in
            // the node's own frame, then the node's rest rotation).
            const float bx = base[0], by = base[1], bz = base[2], bw = base[3];
            const float sx = spin[0], sy = spin[1], sz = spin[2], sw = spin[3];
            const float q[4] = {bw * sx + bx * sw + by * sz - bz * sy,
                                bw * sy - bx * sz + by * sw + bz * sx,
                                bw * sz + bx * sy - by * sx + bz * sw,
                                bw * sw - bx * sx - by * sy - bz * sz};
            ch.times.push_back(anim.length * static_cast<float>(k) / 8.0f);
            for (float v : q) ch.values.push_back(v);
        }
        anim.channels.push_back(ch);
    }
    m.animations.push_back(anim);
    return &m.animations.back();
}

// FIX-CAR-IDENTITY (pm17 / pf18 / pm22, rank 2g): a car model's own paint, measured from what it
// is drawn with, by the rule the sprite's paint is measured by (car_bodies.cpp MeasureSprite: the mean
// of the brighter half of the opaque texels, the lit metal, not the outlines, grilles or wheel wells):
// the mean of the brighter half of the texels its "_paint" meshes cover (their triangles rasterised in
// UV space, alpha >= 128 in the file as shipped, before any soft mask). The identity record divides the
// sprite's measured paint by it, so the body's mean paint is the sprite's for every car: an
// image-to-3D body painted ~125 in its own hue is not halved toward black any more, and an authored
// body painted neutral 235 measures ~235 and keeps its look. "paint_rgb" was never read for cars
// (only the "imported" entries are parsed) and is not a safe source either (va3_paint_check: 20-120
// off the texels for most cars). Cached per model; the file is read once, the first time a car of
// that model is resolved. False when the model has no paint meshes (it keeps paintRgb).
namespace {
CRITICAL_SECTION g_ownPaintLock;
volatile LONG g_ownPaintLockInit = 0;
CRITICAL_SECTION* OwnPaintLock() {
    // Created once, before any second thread can ask (StartOwnPaintThread runs on the render thread).
    if (InterlockedCompareExchange(&g_ownPaintLockInit, 1, 0) == 0) InitializeCriticalSection(&g_ownPaintLock);
    return &g_ownPaintLock;
}
std::vector<const Model*> g_ownPaintList;   // fixed before the thread starts (g_models grows later: derived models)
DWORD WINAPI OwnPaintThread(void*) {
    NameThisThread("own paint");
    // Every car model's own paint ahead of its first car (10-40 ms a model off the render thread).
    for (const Model* m : g_ownPaintList) {
        float rgb[3];
        ModelOwnPaint(*m, rgb);
    }
    return 0;
}
}  // namespace

void StartOwnPaintThread() {
    static bool started = false;
    if (started || g_models.empty()) return;
    started = true;
    OwnPaintLock();
    for (const Model& m : g_models) if (IsCarModelName(m.name)) g_ownPaintList.push_back(&m);
    if (HANDLE thread = CreateThread(nullptr, 0, OwnPaintThread, nullptr, 0, nullptr)) {
        SetThreadPriority(thread, THREAD_PRIORITY_LOWEST);
        CloseHandle(thread);
    }
}

namespace { bool OwnPaintAll(const Model& model, float rgb[3], float mean[3], float panel[3], float* top); }
bool ModelOwnPaint(const Model& model, float rgb[3], float mean[3]) { return OwnPaintAll(model, rgb, mean, nullptr, nullptr); }
bool ModelOwnPaintPanel(const Model& model, float panel[3], float* top) {
    float rgb[3];
    return OwnPaintAll(model, rgb, nullptr, panel, top);
}
namespace {
bool OwnPaintAll(const Model& model, float rgb[3], float mean[3], float panel[3], float* top) {
    // The rest of the cars measured ahead from the first car on (not at load: nothing competes with
    // the game's start; the frontend's keys landed in the attract demo twice when it did). FIX-PERF-3:
    // the classic view starts it a few seconds into a level too (ModelsOwnPaintAhead).
    StartOwnPaintThread();
    struct Own { bool ok; float rgb[3]; float mean[3]; float panel[3]; float top; };
    static std::map<const Model*, Own> s_own;
    struct Guard { CRITICAL_SECTION* cs; ~Guard() { LeaveCriticalSection(cs); } };
    CRITICAL_SECTION* cs = OwnPaintLock();
    {
        EnterCriticalSection(cs);
        Guard guard{cs};
        auto it = s_own.find(&model);
        if (it != s_own.end()) {
            for (int k = 0; k < 3; ++k) rgb[k] = it->second.rgb[k];
            if (mean) for (int k = 0; k < 3; ++k) mean[k] = it->second.mean[k];
            if (panel) for (int k = 0; k < 3; ++k) panel[k] = it->second.panel[k];
            if (top) *top = it->second.top;
            return it->second.ok;
        }
    }
    // FIX-PERF-3: measured outside the lock. The worker held it across each model's measurement and
    // took it straight back for the next, so the render thread asking for one car waited behind the
    // whole list: 1044 ms in one frame of the owner's demo (demo_rc3t f671, every car model measured
    // in order while the frame waited for 063). Two threads may now measure the same model at once;
    // the first result stored wins and both are the same numbers.
    {
        const DWORD t0 = GetTickCount();
        Own own{false, {model.paintRgb[0], model.paintRgb[1], model.paintRgb[2]}, {model.paintRgb[0], model.paintRgb[1], model.paintRgb[2]},
                {model.paintRgb[0], model.paintRgb[1], model.paintRgb[2]}, 255.0f};
        std::map<std::string, std::vector<const ModelMesh*>> byFile;
        for (const ModelMesh& mesh : model.meshes)
            if (mesh.texture.find("_paint") != std::string::npos) byFile[mesh.texture].push_back(&mesh);
        // FIX-CAR-IDENTITY-4: the nodes' rest transforms (which way a paint triangle faces in the car).
        std::vector<gta2::Mat4> worlds;
        ModelRestNodeWorlds(model, &worlds);
        std::map<const ModelMesh*, gta2::Mat4> meshWorld;
        for (size_t i = 0; i < model.nodes.size() && i < worlds.size(); ++i) {
            const int mi = model.nodes[i].mesh;
            if (mi >= 0 && static_cast<size_t>(mi) < model.meshes.size() && !meshWorld.count(&model.meshes[static_cast<size_t>(mi)]))
                meshWorld[&model.meshes[static_cast<size_t>(mi)]] = worlds[i];
        }
        // Per luminance level: the texel count and the colour sums (the brighter half from these).
        std::vector<double> bins(256 * 4, 0.0);
        std::vector<double> upBins(256 * 4, 0.0);   // the same weighted by how much each texel faces up
        // VEHICLE-ART-17 (pmt5): per brightest-channel level, all texels and up-facing weighted: the clip level.
        std::vector<double> maxBins(256, 0.0), upMaxBins(256, 0.0);
        size_t n = 0;
        for (const auto& f : byFile) {
            std::vector<uint8_t> tga;
            if (!ReadAll(g_folder + "\\" + f.first, &tga) || tga.size() <= 18 || tga[2] != 2 || tga[16] != 32) continue;
            const int w = tga[12] | (tga[13] << 8), h = tga[14] | (tga[15] << 8);
            const size_t idLen = tga[0];
            if (w <= 0 || h <= 0 || tga.size() < 18u + idLen + static_cast<size_t>(w) * h * 4) continue;
            const bool topDown = (tga[17] & 0x20) != 0;
            std::vector<uint8_t> cover(static_cast<size_t>(w) * h, 0);
            for (const ModelMesh* mesh : f.second) RasterUv(&cover, w, h, *mesh, 1);
            std::vector<float> upMap(static_cast<size_t>(w) * h, 0.0f);
            for (const ModelMesh* mesh : f.second) {
                auto mw = meshWorld.find(mesh);
                RasterUvUp(&upMap, w, h, *mesh, mw != meshWorld.end() ? mw->second : gta2::Identity());
            }
            for (int y = 0; y < h; ++y) {
                const uint8_t* row = &tga[18 + idLen + static_cast<size_t>(topDown ? y : h - 1 - y) * w * 4];
                for (int x = 0; x < w; ++x) {
                    if (!cover[static_cast<size_t>(y) * w + x] || row[x * 4 + 3] < 128) continue;
                    const int r = row[x * 4 + 2], g = row[x * 4 + 1], b = row[x * 4 + 0];   // BGRA
                    const int l = (std::min)(255, (r * 77 + g * 151 + b * 28) >> 8);
                    double* bin = &bins[static_cast<size_t>(l) * 4];
                    bin[0] += 1.0; bin[1] += r; bin[2] += g; bin[3] += b;
                    const int mx = (std::max)(r, (std::max)(g, b));
                    maxBins[static_cast<size_t>(mx)] += 1.0;
                    const double up = upMap[static_cast<size_t>(y) * w + x];
                    if (up > 0.0) {
                        double* ub = &upBins[static_cast<size_t>(l) * 4];
                        ub[0] += up; ub[1] += up * r; ub[2] += up * g; ub[3] += up * b;
                        upMaxBins[static_cast<size_t>(mx)] += up;
                    }
                    ++n;
                }
            }
        }
        if (n >= 64) {
            // The brighter half: from the top level down until half the texels are in.
            double c = 0.0, sum[3] = {0, 0, 0};
            for (int l = 255; l >= 0 && c < 0.5 * static_cast<double>(n); --l) {
                const double* bin = &bins[static_cast<size_t>(l) * 4];
                c += bin[0]; sum[0] += bin[1]; sum[1] += bin[2]; sum[2] += bin[3];
            }
            own.ok = c > 0.0;
            for (int k = 0; k < 3 && own.ok; ++k) own.rgb[k] = (std::max)(8.0f, static_cast<float>(sum[k] / c));
            // FIX-CAR-IDENTITY-2 (feel25): and the mean of all of them, the rule for a sprite whose paint is
            // measured from its remap's texels (car_bodies.cpp): the whole painted body against the whole.
            double all[3] = {0, 0, 0};
            for (int l = 0; l < 256; ++l) { const double* bin = &bins[static_cast<size_t>(l) * 4]; all[0] += bin[1]; all[1] += bin[2]; all[2] += bin[3]; }
            for (int k = 0; k < 3 && own.ok; ++k) own.mean[k] = (std::max)(8.0f, static_cast<float>(all[k] / static_cast<double>(n)));
            // FIX-CAR-IDENTITY-4 (feel25): the lit panels. An authored atlas (013, 063, 068: the opaque paint
            // twin) covers the windows, tyres and trim too, so its mean (013: 108) sits far under its panels
            // (~230): the tint live/mean pushed the panels past white (133,65,65 / 108 = 1.23 on red: 283,139,139
            // clipped to 255,139,139, salmon pink). The texels at or over half the 90th-percentile level are
            // the panels (lit and shaded), and the 97th percentile is the brightest one a tint must keep under 1.
            // VEHICLE-ART-17 (pmt5): the 97th percentile is taken on each texel's BRIGHTEST CHANNEL, not its luminance:
            // the clip test (identity.cpp, texel x lid light x tint) is per channel. A neutral paint has both equal;
            // a coloured livery does not: the 051 taxi's panels 229,155,38 have luminance 164 and red 229, so its lit
            // tint 1.86 passed the luminance test (top 171) while red clipped on every lid and the orange slid to lemon
            // yellow (+29 % L*, hue 34 -> 48 deg on the lids against the sprite).
            int p90 = 255, p97 = 255;
            {
                double above = 0.0, aboveMax = 0.0;
                bool got90 = false, got97 = false;
                for (int l = 255; l >= 0; --l) {
                    above += bins[static_cast<size_t>(l) * 4];
                    aboveMax += maxBins[static_cast<size_t>(l)];
                    if (!got97 && aboveMax >= 0.03 * static_cast<double>(n)) { p97 = l; got97 = true; }
                    if (!got90 && above >= 0.10 * static_cast<double>(n)) { p90 = l; got90 = true; }
                }
            }
            // The panels as the car is seen from above (the game's sprite is that view): weighted by how much each
            // texel's triangle faces up; the plain panel mean when too little of the paint faces up.
            double pc = 0.0, ps[3] = {0, 0, 0}, uc = 0.0, us[3] = {0, 0, 0};
            for (int l = p90 / 2; l < 256; ++l) {
                const double* bin = &bins[static_cast<size_t>(l) * 4];
                pc += bin[0]; ps[0] += bin[1]; ps[1] += bin[2]; ps[2] += bin[3];
                const double* ub = &upBins[static_cast<size_t>(l) * 4];
                uc += ub[0]; us[0] += ub[1]; us[1] += ub[2]; us[2] += ub[3];
            }
            if (uc >= 64.0) {
                pc = uc; ps[0] = us[0]; ps[1] = us[1]; ps[2] = us[2];
                // and the brightest lid level from the up-facing texels too (the sides take half the sun, they do
                // not clip first): 040's lids are darker than its other paint textures, whose 97th percentile held
                // the tint at 1.05 and drew a white sprite mid grey.
                double all = 0.0, above = 0.0;
                for (int l = 0; l < 256; ++l) all += upMaxBins[static_cast<size_t>(l)];
                for (int l = 255; l >= 0; --l) {
                    above += upMaxBins[static_cast<size_t>(l)];
                    if (above >= 0.03 * all) { p97 = l; break; }
                }
            }
            for (int k = 0; k < 3 && own.ok && pc > 0.0; ++k) own.panel[k] = (std::max)(8.0f, static_cast<float>(ps[k] / pc));
            if (own.ok) own.top = static_cast<float>((std::max)(p97, 16));
        }
        EnterCriticalSection(cs);
        Guard guard{cs};
        auto it = s_own.find(&model);
        const bool first = it == s_own.end();
        if (first) it = s_own.emplace(&model, own).first;
        if (first)
            Log("models: %s: own paint %s %.0f,%.0f,%.0f mean %.0f,%.0f,%.0f panels %.0f,%.0f,%.0f top %.0f (%zu texels of %zu paint texture%s, %lu ms)", model.name.c_str(),
                own.ok ? "measured" : "unmeasured, kept", own.rgb[0], own.rgb[1], own.rgb[2], own.mean[0], own.mean[1], own.mean[2],
                own.panel[0], own.panel[1], own.panel[2], own.top, n, byFile.size(), byFile.size() == 1 ? "" : "s",
                static_cast<unsigned long>(GetTickCount() - t0));
        for (int k = 0; k < 3; ++k) rgb[k] = it->second.rgb[k];
        if (mean) for (int k = 0; k < 3; ++k) mean[k] = it->second.mean[k];
        if (panel) for (int k = 0; k < 3; ++k) panel[k] = it->second.panel[k];
        if (top) *top = it->second.top;
        return it->second.ok;
    }
}
}  // namespace

void ModelsOwnPaintAhead() { StartOwnPaintThread(); }

void ModelsReleaseDevice() {
    // The player copies first; one that fell back to the shared texture is not its own.
    for (auto& t : g_playerCopies) {
        auto shared = g_textures.find(t.first);
        if (t.second && (shared == g_textures.end() || shared->second != t.second)) t.second->Release();
    }
    g_playerCopies.clear();
    for (auto& t : g_textures) if (t.second) t.second->Release();
    g_textures.clear();
    for (auto& b : g_skinBuffers) if (b.second.vb) b.second.vb->Release();
    g_skinBuffers.clear();
    for (auto& b : g_skinFree) b.second->Release();
    g_skinFree.clear();
    g_warmCursor = 0;
    g_warmModelCursor = 0;
    g_warmStep = 0;
    g_skinSpares = 0;
    if (g_warmQuery) { g_warmQuery->Release(); g_warmQuery = nullptr; }
    g_warmQueryPending = false;
    for (auto& b : g_buffers) {
        if (b.second.vb) b.second.vb->Release();
        if (b.second.ib) b.second.ib->Release();
    }
    g_buffers.clear();
}

// FIX-PERF-4: this module's caches for the `mem:` lines (mem_stats.h).
namespace {
double TextureBytes(IDirect3DTexture9* t) {
    D3DSURFACE_DESC d;
    if (!t || FAILED(t->GetLevelDesc(0, &d))) return 0.0;
    const double px = static_cast<double>(d.Width) * d.Height;
    const double bpp = d.Format == D3DFMT_DXT1 ? 0.5 : (d.Format == D3DFMT_DXT3 || d.Format == D3DFMT_DXT5) ? 1.0 : 4.0;
    return px * bpp * (t->GetLevelCount() > 1 ? 4.0 / 3.0 : 1.0);
}
}  // namespace
void ModelStoreMemGauges() {
    double meshBytes = 0;
    for (const Model& m : g_models)
        for (const ModelMesh& mesh : m.meshes)
            meshBytes += static_cast<double>(mesh.vertices.capacity()) * sizeof(ModelVertex) + mesh.indices.capacity() * 4.0 +
                         mesh.weights.capacity() * sizeof(ModelSkinWeight);
    MemGauge("ms.models", static_cast<double>(g_models.size()), meshBytes);
    double bufBytes = 0;
    for (auto& b : g_buffers) {
        D3DVERTEXBUFFER_DESC vd;
        D3DINDEXBUFFER_DESC id;
        if (b.second.vb && SUCCEEDED(b.second.vb->GetDesc(&vd))) bufBytes += vd.Size;
        if (b.second.ib && SUCCEEDED(b.second.ib->GetDesc(&id))) bufBytes += id.Size;
    }
    MemGauge("ms.buffers", static_cast<double>(g_buffers.size()), bufBytes);
    double poseBytes = 0;
    for (const PosedCache& p : g_poses)
        for (const auto& v : p.meshes) poseBytes += static_cast<double>(v.capacity()) * sizeof(ModelVertex);
    MemGauge("ms.poses", static_cast<double>(g_poses.size()), poseBytes);
    double texBytes = 0;
    for (auto& t : g_textures) texBytes += TextureBytes(t.second);
    MemGauge("ms.textures", static_cast<double>(g_textures.size()), texBytes);
    MemGauge("ms.bufgpuonly", static_cast<double>(g_bufGpuOnlyCount), g_bufGpuOnlyBytes);   // FIX-PERF-6: buffers with no CPU copy
    MemGauge("ms.texgpuonly", static_cast<double>(g_texFile.size()), static_cast<double>(g_texGpuOnlyBytes));   // FIX-PERF-5: of which no CPU copy
    MemGauge("ms.skinbufs", static_cast<double>(g_skinBuffers.size() + g_skinFree.size()));
    MemGauge("ms.playercopies", static_cast<double>(g_playerCopies.size()));
    MemGauge("ms.limbchains", static_cast<double>(g_limbChains.size()));
    MemGauge("ms.dynmeshes", static_cast<double>(g_dynamicMeshes.size()));
    MemGauge("ms.known", static_cast<double>(g_known.size()));
}

}  // namespace gta2dx9
