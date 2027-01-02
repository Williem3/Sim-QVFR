// The D3D12 paced frame generator's warp: the D3D11 warp's passes (layer/framegen_paced/warp.h, whose maths, cbuffers and
// shaders it takes as they are) recorded into a command list handed in, from images and views handed in, into a target
// handed in. It reads no state of the layer's: what it keeps between frames (the tone of the frames before, its maps,
// its pipeline) is the object's own.
//
// The caller's contract: the list is a DIRECT one of the device given to ready(); inputs rest in the states they say
// and are left in them (moved to shader reads and back inside the list); the target is in RENDER_TARGET and stays so.
// After the list is sent, submitted() names the fence value that marks it done: the descriptors, constants and retired
// textures it used are written again only once that value is reached. One thread at a time (the presenter's).
//
// Optical flow (stage 3): draw() takes a `FlowInput` (flow.h): flow_cs's map of the eye and the tones it came from, made
// on the same queue, read by want_ps and choose_ps as in the D3D11 warp's draw. Without one the push is the game's
// vectors alone, as the D3D11 warp's with use_flow off.
//
// Ported from AMS2 QVFR (src/proxy/framegen_warp.h), itself from this repository's warp (layer/framegen_warp.h,
// layer/framegen.cpp) with its defaults; the landing maps are AMS2 QVFR's. PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <mutex>

#include "layer/framegen_paced/warp.h"

namespace simqvfr::layer::framegen_paced_d3d12::flow12 {
struct FlowInput;
}

namespace simqvfr::layer::framegen_paced_d3d12::warp12 {

using framegen_paced::warp::Head;
using framegen_paced::warp::Pose;
using framegen_paced::warp::Vec2;

inline constexpr D3D12_RESOURCE_STATES kShaderRead =
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

// A view's inputs: as framegen_paced::warp::ViewSource, with D3D12 resources (one slice, one mip read).
struct ViewSource {
    ID3D12Resource *motion = nullptr, *depth = nullptr;
    D3D12_RESOURCE_STATES motionState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                          depthState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;  // they rest in
    uint32_t w = 0, h = 0;                                                              // its texels
    float unit[2] = {1, 1};                       // texels per pixel the vectors count in
    float depthTerms[2] = {};                     // depth = terms[0] + terms[1] / metres
    float jitter[2] = {};                         // texels
    float tan[4] = {}, prevTan[4] = {};           // this frame's, the frame before's; in the view's own frame
    float turn[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};  // rows: the eye's frame -> the view's
    float prevTurn[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    bool headInVectors = true;
    // The view's reactive mask (null: none), over the vectors' texels, resting in `reactiveState`, read by
    // `reactiveBits` (1-255 its flags held fully, -1 by its value over the eye's threshold, 0 off; the core engine's
    // warp_reactive_bits_effective).
    ID3D12Resource* reactive = nullptr;
    D3D12_RESOURCE_STATES reactiveState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    int reactiveBits = 0;
};
struct EyeSource {
    ID3D12Resource* colour = nullptr;  // holds the composed eye at `x`, `y` of its slice `slice`
    D3D12_RESOURCE_STATES colourState = D3D12_RESOURCE_STATE_RENDER_TARGET;
    uint32_t x = 0, y = 0, slice = 0;
    uint32_t w = 0, h = 0;
    float tan[4] = {};
    ViewSource outer, focus;
    bool hasFocus = false;
    float feather = 0;
    Pose pose, before;
    float drift[3] = {};
    int64_t time = 0, beforeTime = 0;
    float reactiveThreshold = 0.1f;  // framegen_reactive_threshold (the reactive mask by its value)
    // (set by the warp's draw, the tests may: the frame before's eye as the warp kept it, its own w x h at 0, 0)
    ID3D12Resource* beforeImage = nullptr;
    uint32_t beforeW = 0, beforeH = 0;
};

// The cbuffers of warp_shader.h, laid out as the D3D11 warp's.
struct WarpCb {
    float outTan[4], outerTan[4], focusTan[4], size[4], focus[4], jit[4], thr[4], pushInfo[4], hist[4];
    float hrot[3][4], drift[4], look[4], area[4], focusTurn[3][4];
    float thin[4];  // (D3D12 only from here: warp_shader.h's SQVFR_PACED_D3D12 block) x: its bits; y z: the colour
                    // check's floor and least change (luma)
    float react[4];       // the reactive mask: x outer on, y focus on, z threshold, w bits (-1 by value)
    float beforeArea[4];  // the frame before's eye kept: xy its corner, zw 1 / its texture's size (0: none)
    float vecUnit[4];     // xy the outer view's vectors' texels per its pixel; z 1: the tests' planted defect;
                          // w 1: its vectors have the head taken out (hrot's w: the head's move)
};
static_assert(sizeof(WarpCb) == 22 * 16);
// [experiment] framegen_paced_d3d12_reactive (live, 1): the mod's reactive mask holds frame N's own pixels, as the core
// engine's warp does. [experiment] framegen_paced_d3d12_from_before (live, 1): Picture Perfect takes uncovered pixels
// and the border's from the frame before (a copy of each eye the warp keeps while it is on). Any thread.
void set_reactive(bool on);
bool reactive_on();
void set_from_before(bool on);
bool from_before_on();
// [experiment] framegen_paced_d3d12_dark (live, 0 until a run has shown it): the colour check on a perceptual scale
// whatever the eye's format, its floor lowered, so a dark shadow that keeps pace with its car over a road that moves
// holds as frame N drew it (off: the D3D11 warp's check). Any thread.
void set_dark(bool on);
bool dark_on();
// (the tests: the colour check's floor and least change, 0-1 luma; below 0: the switch's)
void set_dark_for_tests(float floor, float least);
// (the tests' planted defect: a linear view's values compared as they are, not encoded)
void set_dark_encode_off_for_tests(bool off);
// (the tests' planted defect: the frame before read where the push alone says, the head's turn and move and the
// eye's drift left in)
void set_before_by_push_for_tests(bool on);
// The tests' planted defect: the frame-before read without the head term for head-removed vectors.
void set_before_head_term_off_for_tests(bool on);
// [experiment] framegen_paced_d3d12_thin (live, 1 by default; the D3D12 engine's only, the D3D11 warp's shader
// unchanged): a thin surface's soft edge left behind where it stood (warp_shader.h F2). Any thread.
void set_thin(bool on);
bool thin_on();
int thin_parts();                          // the shader's bits: 1 F1, 2 F2 (both on, none off)
void set_thin_parts_for_tests(int parts);  // (the tests; -1: as the switch says)
struct PushCb {
    float scale[4], viewTan[4], prevTan[4], viewSize[4], hm[3][4], unit[4], turn[3][4];
};
static_assert(sizeof(PushCb) == 11 * 16);

// The format a shader reads a texture of `f` in (a typeless one: its family's float or unorm); UNKNOWN: none the warp
// reads (vectors and depth formats only).
DXGI_FORMAT read_format_of(DXGI_FORMAT f);

// The D3D11 warp's set_warp, set_view and reduce constants (warp.cpp there), for both engines' tests to share.
// `colourW` x `colourH`: the colour texture's size. `flow`: the optical flow's vectors are in (stage 3).
WarpCb warp_constants(const EyeSource& s, const ViewSource* focus, bool before, bool flow, float fraction,
                      const Head& head, bool sharp, uint32_t colourW, uint32_t colourH);
PushCb push_constants(const EyeSource& s, const ViewSource& v, const Head& head, bool drift);
PushCb reduce_constants(const ViewSource& v, uint32_t w, uint32_t h);
// The focus view's size at the eye's density, as the D3D11 warp's reduced_size (`keepW` x `keepH`: the size made
// before, kept within 2). False: the view is not denser.
bool reduced_size(const EyeSource& s, const ViewSource& v, uint32_t keepW, uint32_t keepH, uint32_t& w, uint32_t& h);

// Defects planted by the tests (tests/framegen_paced_d3d12_warp_test.cpp) to prove each comparison can fail. All off in
// play; nothing outside the tests sets them.
struct Faults {
    bool jitterTurned = false;        // the views' jitter with its sign turned
    bool focusDropped = false;        // the focus view's vectors left out
    bool focusPrevIsNow = false;      // the frame before's focus tangents replaced by this frame's
    bool landBarrierLeftOut = false;  // the landing map read by warp_ps without the barrier after land_cs
    bool sizeRuleOff = false;         // maps of every new size made at once (sizes pile up: framegen_live.h's rule off)
};

struct Stats {
    uint64_t drawn = 0, withFocus = 0, checked = 0, failed = 0;  // eyes; checked: with the frame before's tone
    uint64_t focusReduced = 0;                                   // eyes whose focus view was read at the eye's density
    uint64_t withFlow = 0;                                       // eyes drawn with the optical flow's map
    uint64_t noDescriptors = 0;  // eyes not drawn: the descriptor or constant ring still in use by the GPU
    uint64_t bytes = 0;          // this object's textures now
};

// Why the last draw was not drawn. Passing: inputs missing this frame, a ring still in use by the GPU, a texture not
// made (memory): worth another try later. Fault: no shaders or pipeline, a format the warp can't view or read: the same
// next time.
enum class Failure { None, Passing, Fault };

// One of the maps an eye's draw leaves, for the tests: `view` 0 outer, 1 focus; `eye` for the tone.
enum class MapKind { Push, Land, Tone, ReducedMotion, ReducedDepth };
struct MapView {
    ID3D12Resource* texture = nullptr;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t w = 0, h = 0;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
};

class Warp {
  public:
    Warp();
    ~Warp();
    Warp(const Warp&) = delete;
    Warp& operator=(const Warp&) = delete;

    // Shaders and pipeline made for `device` (the shaders compiled once a process). A new device lets the old go.
    bool ready(ID3D12Device* device);
    ID3D12PipelineState* existing_unorm_pso_for_tests() const;  // borrowed while idle, before release or destruction
    void use_sharp(bool on);  // the moved pixels read by Catmull-Rom, not bilinear; on by default
    // Picture Perfect with framegen_paced_d3d12_from_before: prepare() keeps a copy of each eye of frame N, the next
    // frame's draw reads uncovered pixels from it. Off: none kept (the copies let go).
    void keep_before(bool on);
    void set_faults(const Faults& f);
    // Optional, for both eyes before the first draw: frame N's tone (and with flow, stage 3, the flow's work).
    bool prepare(ID3D12GraphicsCommandList* list, int eye, const EyeSource& s, DXGI_FORMAT format);
    // Eye `eye` (0, 1) moved on by `fraction` of its vectors into `target`, through views of `format` (castable from
    // both textures' own). False: not drawn, the target as it was, the inputs back in their states. `flow`: the optical
    // flow's map of this frame's eye (flow12::Flow::record_map on this list), null: without.
    bool draw(ID3D12GraphicsCommandList* list, int eye, const EyeSource& s, ID3D12Resource* target, DXGI_FORMAT format,
              float fraction, const flow12::FlowInput* flow = nullptr);
    // The list with everything recorded since the last call was sent: done once `fence` reaches `value`.
    void submitted(ID3D12Fence* fence, uint64_t value);
    Stats stats() const;
    Failure last_failure() const;  // of the last draw (None: drawn)
    const char* last_reason() const;
    bool map_for_tests(MapKind kind, int index, MapView& out) const;
    // Maps of a new view size (live eyes: the periphery's and the focus view's sizes change) made on a thread of their
    // own, the engine's warp maker: on, a draw whose maps aren't of its size yet isn't drawn (a passing failure: shown
    // twice) and sizes_wanted() asks for make_sizes() on that thread; one size being made at most a pair, the newest
    // size next, the old pair let go once its lists are done (engine/multiview/framegen_live.h). Off (the default): made
    // in the draw, as before.
    void set_sizes_by_worker(bool on);
    bool sizes_wanted() const;          // any thread
    void make_sizes();                  // the warp maker's thread: what is due, made
    int sizes_alive_for_tests() const;  // sizes of maps alive (in place, being made, let go and maybe still read)
    // Everything let go. The caller's queue has finished what it was given (the session's end waits for it).
    void release();

  private:
    bool ready_for(ID3D12GraphicsCommandList* list);  // ready() for the list's device
    // Held by make_sizes for the whole make and by release() before it lets the object's state go: a make that is
    // starting finishes first (no state swapped under it).
    std::mutex sizesMutex_;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace simqvfr::layer::framegen_paced_d3d12::warp12
