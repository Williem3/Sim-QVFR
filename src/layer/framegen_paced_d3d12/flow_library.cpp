// The D3D12 optical flow library: see flow_library.h. Facts from NVIDIA's headers (nvOpticalFlowCommon.h,
// nvOpticalFlowD3D12.h of Optical Flow SDK 5.0.7) and the SDK's D3D12 sample.
//
// Ported from AMS2 QVFR (src/proxy/framegen_flow.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#include "layer/framegen_paced_d3d12/flow_library.h"

#include <windows.h>

#ifdef SIM_QVFR_NVOF12
#include <nvOpticalFlowCommon.h>
#include <nvOpticalFlowD3D12.h>
#endif

namespace simqvfr::layer::framegen_paced_d3d12::flow12 {

const char* status_text(int s) {
    switch (s) {
        case kOk:
            return "NV_OF_SUCCESS";
        case kNotAvailable:
            return "NV_OF_ERR_OF_NOT_AVAILABLE";
        case kUnsupportedDevice:
            return "NV_OF_ERR_UNSUPPORTED_DEVICE";
        case kDeviceGone:
            return "NV_OF_ERR_DEVICE_DOES_NOT_EXIST";
        case kInvalidPtr:
            return "NV_OF_ERR_INVALID_PTR";
        case kInvalidParam:
            return "NV_OF_ERR_INVALID_PARAM";
        case kInvalidCall:
            return "NV_OF_ERR_INVALID_CALL";
        case kInvalidVersion:
            return "NV_OF_ERR_INVALID_VERSION";
        case kOutOfMemory:
            return "NV_OF_ERR_OUT_OF_MEMORY";
        case kNotInitialized:
            return "NV_OF_ERR_NOT_INITIALIZED";
        case kUnsupportedFeature:
            return "NV_OF_ERR_UNSUPPORTED_FEATURE";
        case kGeneric:
            return "NV_OF_ERR_GENERIC";
        case kNoLibrary:
            return "no nvofapi64.dll";
        case kNoEntry:
            return "no D3D12 interface in nvofapi64.dll";
        case kNotBuilt:
            return "not built in";
        case kNotOffered:
            return "not offered";
        case kLate:
            return "late";
        default:
            return "unknown status";
    }
}

#ifndef SIM_QVFR_NVOF12

std::unique_ptr<Library> nvidia_library() {
    return nullptr;
}

#else

static_assert((int)NV_OF_SUCCESS == kOk && (int)NV_OF_ERR_OF_NOT_AVAILABLE == kNotAvailable &&
                  (int)NV_OF_ERR_UNSUPPORTED_DEVICE == kUnsupportedDevice &&
                  (int)NV_OF_ERR_DEVICE_DOES_NOT_EXIST == kDeviceGone && (int)NV_OF_ERR_INVALID_PTR == kInvalidPtr &&
                  (int)NV_OF_ERR_INVALID_PARAM == kInvalidParam && (int)NV_OF_ERR_INVALID_CALL == kInvalidCall &&
                  (int)NV_OF_ERR_INVALID_VERSION == kInvalidVersion && (int)NV_OF_ERR_OUT_OF_MEMORY == kOutOfMemory &&
                  (int)NV_OF_ERR_NOT_INITIALIZED == kNotInitialized &&
                  (int)NV_OF_ERR_UNSUPPORTED_FEATURE == kUnsupportedFeature && (int)NV_OF_ERR_GENERIC == kGeneric,
              "flow_library.h's statuses are NV_OF_STATUS's numbers");

namespace {

class Nvidia final : public Library {
  public:
    const char* name() const override { return "nvofapi64.dll"; }

    int load(uint32_t& offered, uint32_t& built) override {
        built = NV_OF_API_VERSION;
        offered = 0;
        if (api_.nvCreateOpticalFlowD3D12) return kOk;
        // The driver's, from System32 only, kept loaded.
        const HMODULE dll = LoadLibraryExW(L"nvofapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) return kNoLibrary;
        using CreateFn = NV_OF_STATUS(NVOFAPI*)(uint32_t, NV_OF_D3D12_API_FUNCTION_LIST*);
        using MaxFn = NV_OF_STATUS(NVOFAPI*)(uint32_t*);
        const auto create = reinterpret_cast<CreateFn>(GetProcAddress(dll, "NvOFAPICreateInstanceD3D12"));
        const auto newest = reinterpret_cast<MaxFn>(GetProcAddress(dll, "NvOFGetMaxSupportedApiVersion"));
        if (newest) newest(&offered);
        if (!create) return kNoEntry;
        NV_OF_D3D12_API_FUNCTION_LIST api{};
        const NV_OF_STATUS s = create(NV_OF_API_VERSION, &api);
        if (s != NV_OF_SUCCESS) return s;
        if (!api.nvCreateOpticalFlowD3D12 || !api.nvOFInit || !api.nvOFGetSurfaceFormatCountD3D12 ||
            !api.nvOFGetSurfaceFormatD3D12 || !api.nvOFRegisterResourceD3D12 || !api.nvOFUnregisterResourceD3D12 ||
            !api.nvOFExecuteD3D12 || !api.nvOFDestroy || !api.nvOFGetCaps)
            return kNoEntry;
        api_ = api;
        return kOk;
    }

    int create(ID3D12Device* device, void*& session) override {
        NvOFHandle h = nullptr;
        const NV_OF_STATUS s = api_.nvCreateOpticalFlowD3D12(device, &h);
        session = s == NV_OF_SUCCESS ? h : nullptr;
        return s;
    }

    int formats(void* session, Usage usage, std::vector<DXGI_FORMAT>& out) override {
        out.clear();
        const NV_OF_BUFFER_USAGE u = usage == Usage::Input ? NV_OF_BUFFER_USAGE_INPUT : NV_OF_BUFFER_USAGE_OUTPUT;
        uint32_t count = 0;
        NV_OF_STATUS s = api_.nvOFGetSurfaceFormatCountD3D12(of(session), u, NV_OF_MODE_OPTICALFLOW, &count);
        if (s != NV_OF_SUCCESS || !count) return s;
        out.resize(count);
        s = api_.nvOFGetSurfaceFormatD3D12(of(session), u, NV_OF_MODE_OPTICALFLOW, out.data());
        if (s != NV_OF_SUCCESS) out.clear();
        return s;
    }

    int caps(void* session, Cap cap, std::vector<uint32_t>& out) override {
        out.clear();
        NV_OF_CAPS c = NV_OF_CAPS_SUPPORTED_OUTPUT_GRID_SIZES;
        switch (cap) {
            case Cap::OutputGridSizes:
                break;
            case Cap::WidthMin:
                c = NV_OF_CAPS_WIDTH_MIN;
                break;
            case Cap::HeightMin:
                c = NV_OF_CAPS_HEIGHT_MIN;
                break;
            case Cap::WidthMax:
                c = NV_OF_CAPS_WIDTH_MAX;
                break;
            case Cap::HeightMax:
                c = NV_OF_CAPS_HEIGHT_MAX;
                break;
        }
        // First the count (values null), then the values.
        uint32_t size = 0;
        NV_OF_STATUS s = api_.nvOFGetCaps(of(session), c, nullptr, &size);
        if (s != NV_OF_SUCCESS || !size) return s;
        out.resize(size);
        s = api_.nvOFGetCaps(of(session), c, out.data(), &size);
        if (s != NV_OF_SUCCESS) out.clear();
        if (size < out.size()) out.resize(size);
        return s;
    }

    int init(void* session, uint32_t w, uint32_t h) override {
        NV_OF_INIT_PARAMS p{};
        p.width = w;
        p.height = h;
        p.outGridSize = NV_OF_OUTPUT_VECTOR_GRID_SIZE_4;
        p.hintGridSize = NV_OF_HINT_VECTOR_GRID_SIZE_UNDEFINED;
        p.mode = NV_OF_MODE_OPTICALFLOW;
        p.perfLevel = NV_OF_PERF_LEVEL_FAST;
        p.predDirection = NV_OF_PRED_DIRECTION_FORWARD;
        p.inputBufferFormat = NV_OF_BUFFER_FORMAT_GRAYSCALE8;
        return api_.nvOFInit(of(session), &p);
    }

    int register_texture(void* session, ID3D12Resource* texture, FencePoint in, FencePoint out,
                         void*& handle) override {
        NvOFGPUBufferHandle h = nullptr;
        NV_OF_REGISTER_RESOURCE_PARAMS_D3D12 p{};
        p.resource = texture;
        p.inputFencePoint = {in.fence, in.value};
        p.hOFGpuBuffer = &h;
        p.outputFencePoint = {out.fence, out.value};
        const NV_OF_STATUS s = api_.nvOFRegisterResourceD3D12(of(session), &p);
        handle = s == NV_OF_SUCCESS ? h : nullptr;
        return s;
    }

    int unregister_texture(void* handle) override {
        NV_OF_UNREGISTER_RESOURCE_PARAMS_D3D12 p{};
        p.hOFGpuBuffer = static_cast<NvOFGPUBufferHandle>(handle);
        return api_.nvOFUnregisterResourceD3D12(&p);
    }

    int execute(void* session, void* input, void* reference, void* output, const FencePoint* waits, uint32_t count,
                FencePoint done) override {
        NV_OF_FENCE_POINT wait[4] = {};
        if (count > 4) return kInvalidParam;
        for (uint32_t i = 0; i < count; ++i) wait[i] = {waits[i].fence, waits[i].value};
        NV_OF_FENCE_POINT after{done.fence, done.value};
        NV_OF_EXECUTE_INPUT_PARAMS_D3D12 in{};
        in.inputFrame = static_cast<NvOFGPUBufferHandle>(input);
        in.referenceFrame = static_cast<NvOFGPUBufferHandle>(reference);
        in.disableTemporalHints = NV_OF_TRUE;
        in.numFencePoints = count;
        in.fencePoint = wait;
        NV_OF_EXECUTE_OUTPUT_PARAMS_D3D12 out{};
        out.outputBuffer = static_cast<NvOFGPUBufferHandle>(output);
        out.fencePoint = &after;
        return api_.nvOFExecuteD3D12(of(session), &in, &out);
    }

    int destroy(void* session) override { return session ? api_.nvOFDestroy(of(session)) : kOk; }

    std::string last_error(void* session) override {
        if (!session || !api_.nvOFGetLastError) return {};
        char why[256] = {};
        uint32_t n = sizeof(why);
        if (api_.nvOFGetLastError(of(session), why, &n) != NV_OF_SUCCESS) return {};
        why[sizeof(why) - 1] = 0;
        return why;
    }

  private:
    static NvOFHandle of(void* session) { return static_cast<NvOFHandle>(session); }
    NV_OF_D3D12_API_FUNCTION_LIST api_{};
};

}  // namespace

std::unique_ptr<Library> nvidia_library() {
    return std::make_unique<Nvidia>();
}

#endif

}  // namespace simqvfr::layer::framegen_paced_d3d12::flow12
