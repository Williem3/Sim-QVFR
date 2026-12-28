// What other files use from focus_aa.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/barriers_debug.h"

namespace simqvfr::mv12 {
namespace impl {

struct FocusAa {
    std::mutex lock;  // one recording at a time (the eyes may come from two threads)
    ID3D12Device* device = nullptr;  // (identity: the device everything below was made on)
    bool tried = false, ready = false;
    bool fsrOk = false;  // FSR started (without it, the mod's upscaler alone)
    std::string why;  // not ready: why (logged once)
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> heap;  // ours: kRing frames x 2 eyes x (SRV, UAV)
    UINT step = 0;
    struct Eye {
        fsr::View12* view = nullptr;
        ComPtr<ID3D12Resource> colour, depth, vectorsIn, vectors, output;
        DXGI_FORMAT formats[4] = {};  // colour, depth, the game's vectors, output: as the textures were made
        uint32_t w = 0, h = 0;
        FocusAaHistory history;
        bool said = false;
        bool saidMod = false;  // the first focus view done by the mod's upscaler logged (even after an FSR line)
        bool modWorked = false;  // the mod's upscaler did one: no FSR after it this session (no switching pops)
        uint64_t lastFrame = 0;  // frames when it last ran (a gap: the history reset)
        uint32_t ow = 0, oh = 0;  // focus quality: the output's size as made (w x h at DLAA)
        int64_t fsrBytes = 0;     // its FSR context's size as measured when made (approximate)
        uint64_t fsrBooked = 0;   // ... as AMD's query told it, booked with the memory guard (the game's FSR trigger)
    } eyes[2];
    uint64_t slot = 0;  // the ring's next pair
    // The last second's tally (one line a second while it runs).
    ULONGLONG secondStart = 0;
    uint64_t byMod[2] = {}, byFsr[2] = {}, notDone[2] = {}, resets[kAaResets] = {};
};
extern FocusAa aa;
extern FocusUpscaleFn upscaler;
// FSR's contexts of focus_aa alive (given up ones out), and their bytes as measured when made (approximate).
extern std::atomic<int64_t> aaFsrLive, aaFsrBytes;
// The FSR context of `me` given up (destroyed kRetireFrames12 later) and said why. Under aa.lock.
void aa_fsr_let_go(FocusAa::Eye& me, int eye, const char* why);

}  // namespace impl
}  // namespace simqvfr::mv12
