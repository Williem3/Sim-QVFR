// The clean mirror's shared objects (src/layer/mirror/shared.h): what the game's side, the wrappers and the mirror
// thread all use.
#include "layer/mirror/shared.h"

namespace simqvfr::layer {

namespace mirror_impl {

// ---- what the wrapped calls learn ----

Real real;

std::mutex chainsMutex;  // chains, eyeSubs, focusSubs, focusPresent
std::map<XrSwapchain, ChainInfo> chains;
std::map<XrSwapchain, EyeSub> eyeSubs[2];
std::map<XrSwapchain, FocusSub> focusSubs;  // the wanted eye's focus chains (frame generation: real and generated)
uint64_t mirrorEndFrames = 0;  // xrEndFrame calls with a projection layer (under chainsMutex)

std::atomic<bool> wanted{false};
std::atomic<int> eyeWanted{0}, fovWanted{90};
std::atomic<bool> relogCrop{true};  // the next copy logs its crop (the source moved, or the session began)

// ---- shared between the game's side and the mirror thread ----

std::mutex pubMutex;
Published pub;
std::atomic<uint64_t> latest{0};
std::atomic<uint32_t> slotSize[kSlots]{};  // the crop each slot holds: width << 16 | height (the slots may be larger)
HANDLE frameEvent = nullptr;  // set after each frame published
std::atomic<uint32_t> slotsOpenFailed{0}, focusOpenFailed{0};

std::mutex metaMutex;
FrameMeta meta[kSlots];

// ---- the game's side ----

std::mutex gameMutex;
GameSide game;

// ---- the mirror thread ----

MirrorThread mt;

double ms_of(int64_t ticks) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return 1000.0 * static_cast<double>(ticks) / static_cast<double>(f.QuadPart);
}

void close_handle(HANDLE& h) {
    if (h)
        CloseHandle(h);
    h = nullptr;
}

}  // namespace mirror_impl

}  // namespace simqvfr::layer
