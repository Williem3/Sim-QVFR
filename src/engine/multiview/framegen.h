// What other files use from framegen.cpp.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"

namespace simqvfr::mv12 {
namespace impl {

constexpr int kFgRing = 3;
struct FgEntry {
    ComPtr<ID3D12Resource> motion, depth, reactive;
    uint32_t w = 0, h = 0;
    FgTag tag;
    uint64_t projFrame = 0;  // the frame (+1) its draws were recorded in (the jitter's)
    float density[2] = {1, 1};
    int32_t reactiveBits = 0;
    // (the first hand-over's line)
    uint32_t base[3][2] = {};
    int formats[3] = {}, oursFormats[3] = {};
    bool depthStaged = false;
    const char* reactiveWhy = "";
    float coreShift[2] = {};  // a focus view's: focus quality's shift its image was drawn with (focus px), told too
};
struct FgView {
    FgEntry ring[kFgRing];
    int next = 0;
    uint64_t seq = 0, handedSeq = 0, lastMade = 0;
    bool said = false;
};
struct FgNote {  // focus_aa's last output for an eye (under fg.lock)
    ComPtr<ID3D12Resource> vectors, depth;
    uint32_t w = 0, h = 0;
    int reset = 0;
    float density[2] = {1, 1};
    bool fresh = false;  // set by focus_aa, taken by fg_focus_after
};
struct Fg {
    std::mutex lock;
    FgView views[4];
    FgNote notes[2];
    ComPtr<ID3D12Resource> stage;  // a depth-stencil depth copied whole first (D3D12 copies those only whole; one for
                                   // both eyes: each use ends in COPY_DEST on one queue)
    uint64_t imageFrame = 0;          // the frame the focus image handed last was drawn in (+1)
    // since the process started, and since the last per-second line
    uint64_t eyeCopies = 0, focusCopies = 0, refusedState = 0, refusedOther = 0, handed[4] = {}, freshN[4] = {};
    uint64_t secEye = 0, secFocus = 0, secRefusedState = 0, secRefusedOther = 0, secHanded[2] = {}, secFresh[2] = {};
    uint64_t secWhy[kFgWhys] = {};
    std::string lastRefusal;
    ULONGLONG secondStart = 0;
    uint64_t ownSeen[5] = {};
    bool shedding = false;  // the memory guard shed our rings (until it restores)
    uint64_t sheds = 0, focusWithoutEyes = 0;
};
extern Fg fg;

}  // namespace impl
}  // namespace simqvfr::mv12
