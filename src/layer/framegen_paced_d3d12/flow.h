// The D3D12 paced frame generator's optical flow: the D3D11 engine's (layer/framegen_paced/flow.h and the flow part of
// its warp's prepare and draw) on our own queue. The motion of the pixels themselves between a frame and the one
// before, from NVIDIA's optical flow unit (flow_library.h), for what the game's vectors don't explain (a fence's mesh,
// a banner on the windscreen); the warp's want_ps and choose_ps take it in (warp.h, FlowInput).
//
// A game frame's eye, in four steps on the presenter's thread:
//   1. record(): on a list of our queue, frame N's tone (tone_ps) and the frame before's turned to N's head pose
//      (turned_ps), both left in COMMON for the unit.
//   2. sent(): that list went with our fence at `a`: the unit's run waits for `a` on the GPU and sets our flow fence to
//      `b` when through. Nothing on the CPU waits for it.
//   3. gate(): before the list that draws the eye is sent: `b` reached, seen on the CPU, then (and only then) our queue
//      gets a Wait for `b`, which can no longer hold it up. Not reached yet: that picture is made without the flow.
//      Not reached 100 ms after the run went: the flow is off for the session. Only our queue ever waits on the flow.
//   4. record_map(): on that list, flow_cs: the unit's vectors as the eye's pushes (the median of nine), for the warp.
// A step that fails, a card without the unit, or a late result: the flow off for the session, one log line naming the
// step and its status; the picture goes on without it.
//
// Key: [experiment] framegen_flow (flow_setting_of; 0 by default, at the start). The D3D11 engine has no key: its flow
// is on wherever there is a unit.
// Log lines (prefix "framegen paced d3d12: "): "optical flow on (driver .., ...)", "optical flow off: <step>, <status>",
// "flow, .. s: runs .., used .., late .., ..." each second with runs.
//
// Ported from AMS2 QVFR (src/proxy/framegen_flow.h, src/proxy/framegen_warp.cpp), PolyForm Noncommercial License
// 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <mutex>

#include "layer/framegen_paced/flow.h"
#include "layer/framegen_paced_d3d12/flow_library.h"
#include "layer/framegen_paced_d3d12/warp.h"

namespace simqvfr::layer::framegen_paced_d3d12::flow12 {

using framegen_paced::flow::cells;
using framegen_paced::flow::kGrid;
using framegen_paced::flow::kImageFormat;                            // R8_UNORM: the tone, turned
using framegen_paced::flow::kVectorFormat;                           // R16G16_SINT: the unit's vectors, 1/32 pixel
inline constexpr DXGI_FORMAT kMapFormat = DXGI_FORMAT_R16G16_FLOAT;  // flow_cs's map, the eye's pixels
inline constexpr int64_t kLateNs = 100'000'000;  // a run's result later than this: the flow off for the session
// (counted from when our fence reached the value the run waits for, seen on the CPU: our own queue's backlog is not
// the unit's)

// A run as the CPU sees it.
enum class Seen { Done, Waiting, Late };
// `completed` the flow fence's value now, `value` the run's; `lateCheck` false only for the tests' planted defect.
inline Seen seen_of(uint64_t completed, uint64_t value, int64_t sentNs, int64_t nowNs, bool lateCheck = true) {
    if (completed >= value) return Seen::Done;
    return lateCheck && nowNs - sentNs > kLateNs ? Seen::Late : Seen::Waiting;
}

// What the warp's draw takes in (hook-up: warp.cpp, as the D3D11 warp's draw with flow). All in kShaderRead within the
// list record_map() was given; the half-size maps at half_of(the eye's size), the map at cells() of that.
struct FlowInput {
    ID3D12Resource* map = nullptr;     // t11 flowIn: R16G16_FLOAT, the push over the whole span, the eye's pixels
    ID3D12Resource* tone = nullptr;    // t8 toneIn: R8_UNORM, frame N's tone
    ID3D12Resource* turned = nullptr;  // t9 turnedIn: R8_UNORM, the frame before's, turned to N's head pose
    uint32_t cellsW = 0, cellsH = 0;
};

struct Counts {
    uint64_t runs = 0, used = 0, late = 0, busy = 0, noDescriptors = 0;
    uint64_t otherSize = 0;             // eye frames without it: the other eye holds the session at another size
    uint64_t done = 0;                  // runs seen through
    int64_t doneNs = 0, longestNs = 0;  // from a run's start to the CPU seeing it done (longest: since the last log)
    uint64_t bytes = 0;                 // our textures now (the unit's own memory not counted: not known)
};

// Defects planted by tests/framegen_paced_d3d12_flow_test.cpp to prove each check can fail. All off in play.
struct Faults {
    bool noLateCheck = false;     // the Wait queued without the CPU's check, and no 100 ms limit
    bool scaleWrong = false;      // flow_cs's sizes as if the tone were at the eye's size
    bool sizeRuleOff = false;     // eyes of two sizes make the session anew each time
    bool clockAtSent = false;     // the 100 ms counted from sent(), our own queue's backlog in it
    bool keepUnsentTone = false;  // a tone drawn in a list that wasn't sent kept as the frame before (no run asked)
};

enum class MapKind { Tone, Turned, Vectors, Map };
struct MapView {
    ID3D12Resource* texture = nullptr;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t w = 0, h = 0;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
};

// [experiment] framegen_flow of `ini` (0 or 1, 0 when missing), logged once.
bool flow_setting_of(const wchar_t* ini);

class Flow {
  public:
    Flow();
    ~Flow();
    Flow(const Flow&) = delete;
    Flow& operator=(const Flow&) = delete;

    // Before the first record(); null: NVIDIA's (none in a build without the headers). Tests hand in their own.
    void set_library(std::unique_ptr<Library> library);
    void set_wanted(bool on);  // framegen_flow
    void set_faults(const Faults& f);
    bool on() const;  // wanted, and not turned off for the session

    // 1. On a list of our queue, with frame N's composed eye `s` (its colour read through `format`): its tone, and with
    // the frame before's tone, the turned one. True: a run for this eye goes with the list (sent()). The list's device
    // is the session's; shaders and pipeline are made at the first call.
    bool record(ID3D12GraphicsCommandList* list, int eye, const warp12::EyeSource& s, DXGI_FORMAT format);
    // 2 and 6. Every list this object recorded into was sent with `ours` at `value` (0: it was not): the runs record()
    // took go to the unit, waiting for it; the descriptors and retired textures that list used are free once it is done.
    void sent(ID3D12Fence* ours, uint64_t value);
    // 3. Before the list that draws frame `time`'s eye is sent: true once its run is done, with `queue` (ours) given a
    // Wait for it; false: draw without the flow (no run for that frame, or late).
    bool gate(ID3D12CommandQueue* queue, int eye, int64_t time);
    // 4. After gate() said true, on that list: flow_cs into the eye's map. The warp's input (valid for this list), null:
    // none.
    const FlowInput* record_map(ID3D12GraphicsCommandList* list, int eye, const warp12::EyeSource& s);
    // 5. At the end of a list record() or record_map() wrote into: our textures back to COMMON (where they rest between
    // lists, for the unit).
    void close_list(ID3D12GraphicsCommandList* list);

    Counts counts() const;
    // The second's line (only when there were runs).
    void log(double seconds);
    bool map_for_tests(MapKind kind, int eye, MapView& out) const;
    ID3D12Fence* fence_for_tests() const;
    // Everything let go: our queue has finished what it was given. A run that never finished: the unit's session and
    // the textures it was given are left as they are (never freed), so a hung unit writes into nothing that is gone.
    void release();

    // The pipeline (its shaders compiled: up to seconds the first time), the unit's session and its textures'
    // registration (bounded CPU waits) made on a thread of their own, the engine's warp maker: on, record() asks for
    // them (wants_making) and no flow runs until they're there (pictures without it meanwhile); make_on_worker() on
    // that thread makes them. Off (the default): made in record(), as before.
    void set_made_by_worker(bool on);
    bool wants_making() const;  // any thread
    void make_on_worker();      // the warp maker's thread

  private:
    std::mutex workMutex_;  // held by make_on_worker for its whole make and by release() before it lets go
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace simqvfr::layer::framegen_paced_d3d12::flow12
