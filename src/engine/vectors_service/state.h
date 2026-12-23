// The vector helper's state (engine/vectors_service.h): the constants the shaders take, a view and purpose's slot,
// the moving volumes' sets and the one State, with what device.cpp, volumes.cpp and vectors_service.cpp share.
#pragma once

#include <windows.h>

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <atomic>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "engine/vectors_math.h"
#include "engine/vectors_service.h"
#include "engine/vectors_volumes.h"

namespace simqvfr::vectors {

namespace vectors_impl {

using Microsoft::WRL::ComPtr;

struct Constants {
    float r[16], r2[16], t[16];
    float js[4], origin[4], head[4], boxMin[4], boxMax[4];
};
static_assert(sizeof(Constants) % 16 == 0, "a constant buffer is whole float4s");
// The GPU cameras' constants (kShader with GPU_CAMERA).
struct GpuConstants {
    float post[16], postBefore[16], headRel[16], headInv[16];
    float cam[4], camFlags[4];
    float js[4], origin[4], head[4], boxMin[4], boxMax[4];
};
static_assert(sizeof(GpuConstants) % 16 == 0, "a constant buffer is whole float4s");
// The most of a camera buffer the core copies a call (up to 8 views and purposes a frame: 128 KB at most).
constexpr unsigned kCameraBufferMax = 16384;

struct VolConstants {
    float headRel[16], headInv[16], post[16], postBefore[16];
    float vHi[16], vLo[16], vbHi[16], vbLo[16], pNow[16], pBefore[16];
    float js[4], origin[4], head[4], boxMin[4], boxMax[4];
    float cam[4], camFlags[4];
    float counts[4], nowLayout[4], beforeLayout[4];
};
static_assert(sizeof(VolConstants) == 800, "the volume shader's constants as HLSL packs them");
constexpr unsigned kMaxVolumes = SQVFR_VECTORS_MAX_VOLUMES;
constexpr unsigned kPrepWidth = kMaxVolumes + 1, kPrepHeight = 14;
// The tests hold the GPU shaders' compile back to see a call refused before it is done (gpu_shaders_hold).
extern std::atomic<bool> holdCompile;

// What a head option did this call.
// kStill: the box applied with the head taken as still (no pose for the frame before); kNoBefore: the head's motion
// left in for the same reason. Both pass at the next consecutive frame, so the state line doesn't count them a change.
enum Option { kNotAsked = 0, kApplied, kNoPose, kNoBefore, kShape, kViewSpace, kStill, kShapeBefore, kNoForward };
int settled(int o);

// What a view and purpose's lines last said (a change logs again).
struct Said {
    unsigned w = 0, h = 0, depthW = 0, depthH = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    int box = -1, removed = -1;  // the head's options: an Option below
    bool gpu = false;            // cameras on the GPU
    unsigned viewOffset = 0, projectionOffset = 0, layout = 0;
    bool operator==(const Said& o) const {
        return w == o.w && h == o.h && depthW == o.depthW && depthH == o.depthH && format == o.format &&
               settled(box) == settled(o.box) && settled(removed) == settled(o.removed) && gpu == o.gpu &&
               viewOffset == o.viewOffset && projectionOffset == o.projectionOffset && layout == o.layout;
    }
};

struct VolumeSet;

struct Slot {
    ComPtr<ID3D11Texture2D> motion, depth;
    ComPtr<ID3D11RenderTargetView> motionRtv, depthRtv;
    ComPtr<ID3D11ShaderResourceView> motionSrv, depthSrv;
    unsigned w = 0, h = 0;
    bool said = false;
    Said last;
    std::string refusal;  // the last refusal's reason (a new one logs again)
    unsigned long long refusals = 0, calls = 0;
    // The frame (the core's xrEndFrame count) of the last call, the head view at it (the next frame's frame before's)
    // and the frame before's it used (a second call in the same frame uses it again), with the projection's shape.
    bool called = false;
    unsigned long long frame = 0, gaps = 0;
    unsigned long long serial = 0, outOfStep = 0;  // the pose sample at the last call; calls out of step counted
    bool focusAloneSaid = false;                   // a focus view with no call of its eye in the pose sample: said once
    // Cameras on the GPU: the core's own copies of the camera buffer (default usage, never mapped), taken at the
    // calls: `now` this call's, `before` the one this call used as the frame before's (-1: this frame's own).
    // All kCameraBufferMax bytes, the size the shader declares (a game buffer is copied into the start of one): [0-2]
    // the copies of `cameraBuffer`, [3] this call's copy of a `cameraBufferBefore` handed over.
    ComPtr<ID3D11Buffer> cameras[4];
    int cameraNow = -1, cameraBefore = -1;
    bool gpuFirstSaid = false;  // the first call without a frame before's camera: said once
    // The late probe: the vertex shader's verdict on the cameras (do they invert?) in a 1x1 target, copied to
    // `probeRead` and read back with DO_NOT_WAIT at a later call; asked at the first GPU call and at each change of the
    // buffer's size, offsets or layout (and every 90 calls with vectors_service_log).
    ComPtr<ID3D11Texture2D> probeTarget, probeRead;
    ComPtr<ID3D11RenderTargetView> probeRtv;
    bool probePending = false, probeAsked = false;
    unsigned probeBytes = 0, probeView = 0, probeProjection = 0, probeLayout = 0;
    dlss::M4 headAtLast = dlss::identity(), beforeAtLast = dlss::identity();
    bool headAtLastValid = false, beforeAtLastValid = false;
    double headZSign = 0;
    // Moving volumes: this view's prep (kPrepWidth x kPrepHeight); the late probe's read-back (256 x 2: the pairing row
    // and this view's validity row of one call) with what it was copied from; what the lines last said.
    ComPtr<ID3D11Texture2D> prep, volRead;
    ComPtr<ID3D11RenderTargetView> prepRtv;
    ComPtr<ID3D11ShaderResourceView> prepSrv;
    bool volPending = false;
    unsigned long long volCopiedAt = 0, volProbes = 0;
    unsigned volProbeCount = 0;
    float volProbeMaxMove = 0;
    uint32_t volProbeGroups[8] = {};
    std::map<std::string, unsigned long long> volSaid;  // per issue key: how many (said at 1 and every 1000th)
    std::string volForm, volProbeKey, volProbeForm;
    int latePaired = -1, lateJumped = -1, lateUnpaired = -1, lateNoInverse = -1, lateGeneral = -1, lateParent = -1;
    std::vector<char> volProbeParent;  // per volume of the read-back: it has a parent
    unsigned long long lateAt = 0, volLoggedAt = 0;
    // The core's own frame before for this view and purpose: the set its last call drew with (the next frame's frame
    // before), the one that call paired with (a second call with the same input in the frame pairs with it again), and
    // that call's input.
    std::shared_ptr<VolumeSet> volNow, volBefore;
    uint64_t volSig = 0;
};

// What one set was paired with: the frame before's set (by address and generation: no ownership, so sets never chain)
// or the frame before handed with the set itself; the pairing texture (256 x 1).
struct Pairing {
    const VolumeSet* before = nullptr;
    unsigned long long beforeGeneration = 0;
    int mode = 0;  // 0 no frame before, 1 handed with the set, 2 `before`
    bool nearest = false;
    float maxMove = 0;
    ComPtr<ID3D11Texture2D> texture, spare;  // spare: the passes by nearest ping-pong between the two
    ComPtr<ID3D11RenderTargetView> rtv, spareRtv;
    ComPtr<ID3D11ShaderResourceView> srv, spareSrv;
};

// One call's volumes as the shaders take them (vectors_volumes.h has the CPU side): shared by the calls of a frame
// (and pose sample) that hand the same input, kept by a view and purpose as its next frame's frame before.
struct VolumeSet {
    unsigned long long generation = 0;  // (each reuse: pairings naming an older one no longer match)
    unsigned long long frame = 0, serial = 0;
    uint64_t sig = 0;
    unsigned count = 0, matrixCount = 0;
    int maxDepth = 0;  // the deepest parent chain (the pairing's passes by nearest: one more)
    std::vector<VolumeRecord> records;
    float layout[4] = {};                           // float4s between two matrices, 1 hi + lo, 1 column-major
    ComPtr<ID3D11Buffer> matrices, handed, shapes;  // handed: the mod's frame before's (copied or uploaded)
    ComPtr<ID3D11ShaderResourceView> matricesSrv, handedSrv, shapesSrv;
    unsigned matricesBytes = 0, handedBytes = 0;
    bool beforeHanded = false;
    std::vector<Pairing> pairings;
};

// The volumes' bytecode (device-independent, Shader Model 5), compiled once a process off the render thread.
struct VolBlobs {
    ComPtr<ID3DBlob> pair, prep, prepGpu, proxyVs, proxyPs, selftest;
    std::string errors;
    unsigned long long ms = 0;
};

// A depth target for the proxy pass: D3D11 binds a depth view only with render targets of the same size, so one per
// view size in use (an eye's and a focus view's).
struct VolDepth {
    unsigned w = 0, h = 0;
    unsigned long long used = 0;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11DepthStencilView> dsv;
};

// An eye's head view and view matrix at its last call in this pose sample (a focus view of the same frame follows it).
struct EyeCall {
    unsigned long long serial = 0;
    bool valid = false;
    double zSign = 0;
    dlss::M4 head = dlss::identity(), view = dlss::identity();
};

struct Pose {
    double q[4] = {0, 0, 0, 1}, t[3] = {};
    bool valid = false;
    bool headLocked = false;  // located in a VIEW space: the head's motion isn't in it
};

// The GPU cameras' shader bytecode (device-independent), compiled once a process off the render thread.
struct GpuBlobs {
    ComPtr<ID3DBlob> vs, ps, probe, selftest;
    std::string errors;
    unsigned long long ms = 0;
};

struct State {
    std::mutex mutex;  // the render thread's calls and the session's end
    std::mutex compileMutex;
    std::shared_future<GpuBlobs> gpuBlobs;  // valid once started
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11VertexShader> vs, vsGpu;
    ComPtr<ID3D11PixelShader> ps, psGpu, psProbe, psCamSelf;
    // The GPU cameras' precision self-test (once per device): its 1x1 target, the read-back and its state (0 not run,
    // 1 drawn, 2 said).
    ComPtr<ID3D11Texture2D> camSelfTarget, camSelfRead;
    ComPtr<ID3D11RenderTargetView> camSelfRtv;
    int camSelfState = 0;
    ComPtr<ID3D11Buffer> constants, gpuConstants;
    ComPtr<ID3D11RasterizerState> raster;
    bool shadersFailed = false, gpuShadersFailed = false;
    Slot slots[4][2];
    EyeCall eyes[2];
    std::mutex poseMutex;  // the locate thread's poses
    Pose pose[2];
    unsigned long long poseSerial = 0;
    unsigned long long sceneTick = 0;  // GetTickCount64 at the last pose in a scene space (0: none)
    std::atomic<unsigned long long> frames{0};
    std::atomic<bool> verbose{false};
    // Moving volumes: the shaders (compiled like the GPU cameras', on a thread of their own), their constants, the
    // depth test that keeps the smallest volume (a depth target per view size), the sets (a pool, reused once no view
    // and purpose holds them; `current` those made in this frame and pose sample, for sharing) and the self-test.
    std::shared_future<VolBlobs> volBlobs;
    ComPtr<ID3D11VertexShader> vsProxy;
    ComPtr<ID3D11PixelShader> psPair, psPrep, psPrepGpu, psProxy, psSelf;
    bool volShadersFailed = false;
    ComPtr<ID3D11Buffer> volConstants;
    ComPtr<ID3D11DepthStencilState> volDepthState;
    std::vector<VolDepth> volDepths;
    std::vector<std::shared_ptr<VolumeSet>> pool, current;
    unsigned long long currentFrame = ~0ull, currentSerial = 0, generations = 0, depthUses = 0;
    ComPtr<ID3D11Texture2D> selfTarget, selfRead;
    ComPtr<ID3D11RenderTargetView> selfRtv;
    int selfState = 0;  // 0 not run, 1 drawn (read back later), 2 said
    CallCost cost;
};

// A call's volume input as the CPU checks it. Nothing here fails the call: what is wrong skips volumes (said).
struct VolumeInput {
    bool active = false;
    unsigned handed = 0, skipped = 0, taken = 0, matrixCount = 0;
    int maxDepth = 0;                   // the deepest parent chain taken
    std::vector<VolumeRecord> records;  // the first min(handed, 256), ok or not (the index is the pairing's)
    bool numbers = false, beforeHanded = false, nearest = false;
    float maxMove = 0;  // units a frame; 0: kDefaultMoveRadii times each volume's radius
    ComPtr<ID3D11Buffer> buffer, bufferBefore;
    unsigned region = 0, offset = 0, stride = 0;  // bytes of the buffers copied, from `offset`
    bool columnMajor = false;
    std::vector<float> now, before;  // numbers as the shader takes them (hi rows then lo rows, 8 float4 a matrix)
    uint64_t sig = 0;
    std::vector<std::pair<std::string, std::string>> issues;  // (key, line)
};

const char* purpose_text(int purpose);
void reset_volumes(State& s);

// device.cpp
bool ensure_device(State& s, ID3D11Device* device);
std::shared_future<GpuBlobs> gpu_blobs(State& s);
int ensure_gpu_shaders(State& s, ID3D11Device* device);
bool ensure_slot(ID3D11Device* device, Slot& slot, unsigned w, unsigned h);
void self_test_draw(State& s, ID3D11DeviceContext* context);
void self_test_read(State& s, ID3D11DeviceContext* context);
void camera_self_test_draw(State& s, ID3D11DeviceContext* context);
void camera_self_test_read(State& s, ID3D11DeviceContext* context);

// volumes.cpp
void volume_note(const char* mod, int view, int purpose, Slot& slot, const std::string& key, const std::string& text);
std::shared_future<VolBlobs> vol_blobs(State& s);
int ensure_volume_shaders(State& s, ID3D11Device* device);
VolumeInput volume_input(const SqvfrVectorsView& in, ID3D11Device* device);
bool ensure_volume_slot(ID3D11Device* device, Slot& slot);
ID3D11DepthStencilView* volume_depth(State& s, ID3D11Device* device, unsigned w, unsigned h);
void update_buffer(ID3D11DeviceContext* context, ID3D11Buffer* b, const void* data, unsigned bytes, CallCost& cost,
                   bool whole = false);
std::shared_ptr<VolumeSet> volume_set(State& s, ID3D11DeviceContext* context, ID3D11Device* device, VolumeInput& vi,
                                      unsigned long long frame, unsigned long long serial);
Pairing* volume_pairing(State& s, ID3D11DeviceContext* context, ID3D11Device* device, VolumeSet& now,
                        const VolumeSet* before, int mode, bool nearest, float maxMove);
void volume_read_late(State& s, ID3D11DeviceContext* context, const char* mod, int view, int purpose, Slot& slot);

}  // namespace vectors_impl

}  // namespace simqvfr::vectors
