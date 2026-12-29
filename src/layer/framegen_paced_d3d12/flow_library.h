// The D3D12 paced frame generator's optical flow library (flow.h): NVIDIA's optical flow interface for D3D12 (the
// driver's nvofapi64.dll, NvOFAPICreateInstanceD3D12), behind a small interface of its own. Nothing of NVIDIA's types
// shows here, so a build without NVIDIA's headers compiles (nvidia_library() is then null and the flow says so in the
// log), and the tests hand in a library of their own that refuses, fails at a step or never signals.
//
// Statuses are NV_OF_STATUS's numbers (nvOpticalFlowCommon.h; flow_library.cpp checks them against the header), with
// a few of ours below zero.
//
// Ported from AMS2 QVFR (src/proxy/framegen_flow.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#pragma once

#include <d3d12.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace simqvfr::layer::framegen_paced_d3d12::flow12 {

enum Status : int {
    kOk = 0,            // NV_OF_SUCCESS
    kNotAvailable = 1,  // NV_OF_ERR_OF_NOT_AVAILABLE: no optical flow unit
    kUnsupportedDevice = 2,
    kDeviceGone = 3,
    kInvalidPtr = 4,
    kInvalidParam = 5,
    kInvalidCall = 6,
    kInvalidVersion = 7,
    kOutOfMemory = 8,
    kNotInitialized = 9,
    kUnsupportedFeature = 10,
    kGeneric = 11,
    // Ours.
    kNoLibrary = -1,   // no nvofapi64.dll in System32
    kNoEntry = -2,     // the library has no NvOFAPICreateInstanceD3D12, or its function list is incomplete
    kNotBuilt = -3,    // this build has no NVIDIA optical flow headers
    kNotOffered = -4,  // a format, grid or size the session needs is not among those the unit offers
    kLate = -5,        // a run's result was not there in time
};
const char* status_text(int status);  // "NV_OF_ERR_INVALID_PARAM", ...

struct FencePoint {
    ID3D12Fence* fence = nullptr;
    uint64_t value = 0;
};
enum class Cap { OutputGridSizes, WidthMin, HeightMin, WidthMax, HeightMax };
enum class Usage { Input, Output };

// One instance per Flow; the presenter's thread only. Handles are the library's own (NvOFHandle,
// NvOFGPUBufferHandle).
class Library {
  public:
    virtual ~Library() = default;
    virtual const char* name() const = 0;  // for the log
    // The library and its function list; `offered` the newest API version the driver offers ((major << 4) | minor,
    // 0: not known), `built` the one this build asks for.
    virtual int load(uint32_t& offered, uint32_t& built) = 0;
    virtual int create(ID3D12Device* device, void*& session) = 0;
    virtual int formats(void* session, Usage usage, std::vector<DXGI_FORMAT>& out) = 0;
    virtual int caps(void* session, Cap cap, std::vector<uint32_t>& out) = 0;
    // Optical flow (not stereo), a vector per 4 x 4 pixels, the fast preset, 8-bit grey input, forward only; no hints,
    // cost, regions or global flow. As the D3D11 engine's (layer/framegen_paced/flow.cpp).
    virtual int init(void* session, uint32_t w, uint32_t h) = 0;
    // The unit waits for `in` before it first uses the texture and sets `out` after (NV_OF_REGISTER_RESOURCE_PARAMS_D3D12).
    virtual int register_texture(void* session, ID3D12Resource* texture, FencePoint in, FencePoint out,
                                 void*& handle) = 0;
    virtual int unregister_texture(void* handle) = 0;
    // The vectors from `input` to where its content is in `reference`, into `output` (1/32 pixel), once every fence of
    // `waits` is reached; `done` is set when the unit is through. Temporal hints off: the eyes take turns in one session.
    virtual int execute(void* session, void* input, void* reference, void* output, const FencePoint* waits,
                        uint32_t count, FencePoint done) = 0;
    virtual int destroy(void* session) = 0;
    virtual std::string last_error(void* session) = 0;  // the library's own text of its last failure, may be empty
};

// The driver's library; null in a build without NVIDIA's headers (CMake: SIM_QVFR_NVOF12).
std::unique_ptr<Library> nvidia_library();

}  // namespace simqvfr::layer::framegen_paced_d3d12::flow12
