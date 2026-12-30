// The vector helper's moving volumes on D3D12 (mod_api.h SqvfrVectorsVolume): the D3D11 path's passes
// (vectors_service/shaders.h kVolumeShader: pairing, prep, proxy; the same Shader Model 5 bytecode) recorded into a
// D3D12 command list, onto a vector texture that already holds the world's vectors. d3d12_vectors::make() calls it
// after its geometric pass; a caller with vectors of its own (the multi-view service's MSAA camera route) calls it on
// its own list. The CPU side (checks, records, log text) is vectors_volumes.h, shared with D3D11.
#pragma once

#include <cstdint>

#include "../mod_api/mod_api.h"

struct ID3D12Fence;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;

namespace simqvfr::d3d12_volumes {

// Where the volumes are drawn, and what the core can't read from SqvfrVectorsView.
struct Target {
    // The list to record into (any direct list on the depth's device; ours or the game's).
    ID3D12GraphicsCommandList* list = nullptr;
    // The view's vectors, R16G16_FLOAT, the view's render size at 0, 0 (`in.rect`'s width and height), made with
    // D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET: the world's already in it; each pixel inside a volume is overwritten
    // with that volume's motion (render pixels, to where it was, no jitter: SqvfrVectorsView's convention).
    ID3D12Resource* motion = nullptr;
    uint32_t motionState = 0;  // D3D12_RESOURCE_STATES it rests in before and after the call
    // The core's frame counter (vectors::frame_ended, the layer's xrEndFrame) and the eyes' pose sample at the call:
    // the frame before's rules (a gap, out of step, a second input in one frame) as D3D11's. Lifetimes don't count by
    // it: they count the core's own xrEndFrames (frame_ended below) and the fence.
    unsigned long long frame = 0, serial = 0;
    // The head's motion taken out (frame generation's vectors with the head removed), as the D3D11 path does it:
    // `headRel` inverse(head view now) x head view before, `headInv` inverse(head view now) (the tracking space), both
    // row-major. Null: left in. The head box (`in.headBoxOn`, `in.headBox`) is then tested in the tracking space with
    // `headPos` the eye's position; with `headInv` null it is tested in the view space about the eye, as
    // d3d12_vectors's world pass tests it (forward by `in.projectionForward`).
    const double* headRel = nullptr;
    const double* headInv = nullptr;
    double headPos[3] = {};
    // Cameras on the GPU (`in.cameraBuffer` / `in.cameraBufferBefore` taken as ID3D12Resource* buffers, `viewOffset`,
    // `projectionOffset`, `cameraLayout` as D3D11's; its bit SQVFR_VECTORS_CAMERA_COLUMN_MAJOR for both frames, as
    // `in.volumeLayout`'s same bit for the matrices): the states they rest in. The core copies at most 16384 bytes of
    // each from byte 0 (the range the shader declares) on the list, never reads them back. A camera that is only a
    // combined matrix (an inverse view-projection's inverse, a view-projection of the frame before) is handed as an
    // identity view and that product as the projection: right, without the two-float cancellation far from the origin.
    uint32_t cameraState = 0, cameraBeforeState = 0;
    // The frame before's camera at other offsets of its buffer (`in.cameraBufferBefore`, or `in.cameraBuffer` again
    // when that is null and these are set): kNone, as now's (`in.viewOffset`, `in.projectionOffset`).
    uint32_t viewOffsetBefore = kNone, projectionOffsetBefore = kNone;
    // The frame before's matrices at another offset of their buffer (`in.volumeBufferBefore`, which may be
    // `in.volumeBuffer` itself: world at +0 and the frame before's at +64 of one block): kNone, as `in.volumeOffset`.
    uint32_t volumeOffsetBefore = kNone;
    // Optional: the fence the caller signals with `fenceValue` once this list's work is done. With it the core lets
    // go of what this call used (its sets, copies, rings, retired textures) once the fence has passed, besides the
    // frames counted for calls without one; null: frames alone (kept 8 core frames after the last such call). A value
    // the fence has already reached (0, the default, among them) or UINT64_MAX counts by frames, said once; up to 8
    // pending fences are kept, a ninth while none of them passed counts by frames (said).
    ID3D12Fence* fence = nullptr;
    uint64_t fenceValue = 0;
    static constexpr uint32_t kNone = 0xffffffffu;
};

// What the volumes did (SqvfrVectorsOut's volume counts, the same meanings).
struct Result {
    int32_t taken = 0, skipped = 0, withBefore = 0;
    int32_t paired = -1, jumped = -1, unpaired = -1, noInverse = -1, lateCalls = -1, general = -1, throughParent = -1;
    bool drawn = false;    // the proxy pass ran (false: the vectors are as handed)
    bool byFence = false;  // what it recorded is let go by Target::fence (false: by the core's frames)
};

// Applies `in`'s volumes (volumes, volumeCount, volumeFlags, volumeMaxMove, the matrices as numbers or in D3D12
// buffers with volumeBufferState / volumeBufferBeforeState) onto `t.motion`, for `in.view` and `in.purpose`: the core's
// frame before is kept per view and purpose. `in.depth` an ID3D12Resource* in `in.depthState` (one sample, readable),
// `in.rect` the view in it; the camera as numbers or on the GPU (above); `in.jitter`, `in.postProjection*` as
// vectors_make takes them. Bad volume input never fails: none taken, said, `t.motion` untouched. Returns false only
// when nothing could be recorded (no list, no device objects); `r` filled either way.
// State left on the list (only when volumes were drawn, Result::drawn): its graphics root signature, pipeline state
// (shared with compute), primitive topology, viewports, scissor rects, render targets and the shader-visible
// CBV/SRV/UAV heap (compute's tables too) are ours: the caller sets its own again. The compute root signature is not
// touched. Every resource handed is back in the state handed (motion, depth, buffers). Nothing waits; nothing
// mapped for upload is read on the CPU (late counts come from a readback buffer, frames later). Nothing the GPU may
// still read is let go or written again: retired objects wait for the fences and frames above (a frame counter that
// never moves keeps them, and a ring that would be overwritten refuses the call, said). Volumes need a DIRECT list,
// a one-sample R16G16_FLOAT `t.motion` with ALLOW_RENDER_TARGET at least the view's size and a one-sample readable
// depth; otherwise none are taken (said).
bool apply(const char* mod, const SqvfrVectorsView& in, const Target& t, Result* r);

// The volume shaders compiled (started now if not), waiting up to `ms` (the tests'; a game's first call starts it and
// skips volumes until it is done).
bool shaders_wait(unsigned ms);
// The bytes the volumes hold (live and retired, not yet let go), and of those the live ones (what a shed can free).
uint64_t vram_bytes();
uint64_t live_bytes();
// The core's xrEndFrame (vectors::frame_ended): the frames retired objects and the rings count (not Target::frame),
// and a sweep of what may go.
void frame_ended();
// The memory guard's shed, the session's end: everything retired (let go once the GPU is done with it).
void shed_memory();
void session_ended();
// [experiment] vectors_service_log=1: the late probe's line every 90 calls, as D3D11's.
void set_verbose(bool on);

}  // namespace simqvfr::d3d12_volumes
