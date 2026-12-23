// NVIDIA's optical flow unit: see flow.h.
//
// Ported from AMS2 QVFR (src/proxy/framegen_flow.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#include "layer/framegen_paced/flow.h"

#include <wrl/client.h>

#include <vector>

#include "log.h"

#ifdef SIM_QVFR_NVOF
#include <nvOpticalFlowCommon.h>
#include <nvOpticalFlowD3D11.h>
#endif

namespace simqvfr::layer::framegen_paced::flow {

#ifndef SIM_QVFR_NVOF

bool run(ID3D11DeviceContext*, ID3D11Texture2D*, ID3D11Texture2D*, ID3D11Texture2D*, uint32_t, uint32_t) {
    return false;
}
bool off() {
    return true;
}
void release() {}

#else

namespace {

using Microsoft::WRL::ComPtr;

struct Buffer {
    ComPtr<ID3D11Texture2D> tex;
    NvOFGPUBufferHandle handle = nullptr;
};
struct Unit {
    NV_OF_D3D11_API_FUNCTION_LIST api{};
    NvOFHandle session = nullptr;
    ID3D11DeviceContext* context = nullptr;  // compared only
    uint32_t w = 0, h = 0;
    std::vector<Buffer> buffers;
    bool off = false;
};
Unit unit;

bool ok(const char* what, NV_OF_STATUS s) {
    if (s == NV_OF_SUCCESS) return true;
    char why[256] = {};
    uint32_t n = sizeof(why);
    if (unit.session && unit.api.nvOFGetLastError) unit.api.nvOFGetLastError(unit.session, why, &n);
    logf("framegen paced: no optical flow: %s failed (%d) %s", what, (int)s, why);
    unit.off = true;
    return false;
}

void close() {
    if (unit.session) {
        for (const Buffer& b : unit.buffers) unit.api.nvOFUnregisterResourceD3D11(b.handle);
        unit.api.nvOFDestroy(unit.session);
    }
    unit.buffers.clear();
    unit.session = nullptr;
    unit.context = nullptr;
    unit.w = unit.h = 0;
}

bool open(ID3D11DeviceContext* c, uint32_t w, uint32_t h) {
    if (unit.session && unit.context == c && unit.w == w && unit.h == h) return true;
    close();
    if (!unit.api.nvCreateOpticalFlowD3D11) {
        // The driver's, kept loaded.
        const HMODULE dll = LoadLibraryExW(L"nvofapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        const auto create = dll ? reinterpret_cast<decltype(&NvOFAPICreateInstanceD3D11)>(
                                      GetProcAddress(dll, "NvOFAPICreateInstanceD3D11"))
                                : nullptr;
        if (!create) {
            logf("framegen paced: no optical flow: it needs an NVIDIA graphics card (no nvofapi64.dll)");
            unit.off = true;
            return false;
        }
        if (!ok("its start", create(NV_OF_API_VERSION, &unit.api))) {
            unit.api = {};
            return false;
        }
    }
    ComPtr<ID3D11Device> dev;
    c->GetDevice(&dev);
    if (!ok("the session", unit.api.nvCreateOpticalFlowD3D11(dev.Get(), c, &unit.session))) {
        unit.session = nullptr;
        return false;
    }
    NV_OF_INIT_PARAMS p{};
    p.width = w;
    p.height = h;
    p.outGridSize = NV_OF_OUTPUT_VECTOR_GRID_SIZE_4;
    p.hintGridSize = NV_OF_HINT_VECTOR_GRID_SIZE_UNDEFINED;
    p.mode = NV_OF_MODE_OPTICALFLOW;
    p.perfLevel = NV_OF_PERF_LEVEL_FAST;
    p.inputBufferFormat = NV_OF_BUFFER_FORMAT_GRAYSCALE8;
    if (!ok("its settings", unit.api.nvOFInit(unit.session, &p))) return false;
    unit.context = c;
    unit.w = w;
    unit.h = h;
    logf("framegen paced: optical flow at %u x %u, a vector per %u x %u pixels", w, h, kGrid, kGrid);
    return true;
}

NvOFGPUBufferHandle handle_of(ID3D11Texture2D* t) {
    for (const Buffer& b : unit.buffers)
        if (b.tex.Get() == t) return b.handle;
    Buffer b;
    b.tex = t;
    if (!ok("a texture", unit.api.nvOFRegisterResourceD3D11(unit.session, t, &b.handle))) return nullptr;
    unit.buffers.push_back(b);
    return b.handle;
}

}  // namespace

bool run(ID3D11DeviceContext* c, ID3D11Texture2D* image, ID3D11Texture2D* reference, ID3D11Texture2D* vectors,
         uint32_t w, uint32_t h) {
    if (unit.off || !c || !image || !reference || !vectors || !open(c, w, h)) return false;
    NV_OF_EXECUTE_INPUT_PARAMS in{};
    NV_OF_EXECUTE_OUTPUT_PARAMS out{};
    in.inputFrame = handle_of(image);
    in.referenceFrame = handle_of(reference);
    in.disableTemporalHints = NV_OF_TRUE;  // the eyes take turns in one session
    out.outputBuffer = handle_of(vectors);
    return in.inputFrame && in.referenceFrame && out.outputBuffer &&
           ok("a run", unit.api.nvOFExecute(unit.session, &in, &out));
}

bool off() {
    return unit.off;
}

void release() {
    close();
    unit.off = false;
}

#endif

}  // namespace simqvfr::layer::framegen_paced::flow
