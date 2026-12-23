// The vector helper's shared objects and helpers (src/engine/vectors_service/state.h).
#include "engine/vectors_service/state.h"

namespace simqvfr::vectors {

namespace vectors_impl {

std::atomic<bool> holdCompile{false};

int settled(int o) {
    return o == kNoBefore || o == kStill ? kApplied : o;
}

const char* purpose_text(int purpose) {
    return purpose == SQVFR_VECTORS_FRAMEGEN   ? "frame generation"
           : purpose == SQVFR_VECTORS_UPSCALER ? "upscaler"
                                               : "?";
}

// The volumes' device objects let go (another device, the session's end); the compiled bytecode stays.
void reset_volumes(State& s) {
    s.vsProxy.Reset(), s.psPair.Reset(), s.psPrep.Reset(), s.psPrepGpu.Reset(), s.psProxy.Reset(), s.psSelf.Reset();
    s.volShadersFailed = false;
    s.volConstants.Reset(), s.volDepthState.Reset();
    s.volDepths.clear();
    s.pool.clear(), s.current.clear();
    s.currentFrame = ~0ull, s.currentSerial = 0;
    s.selfTarget.Reset(), s.selfRead.Reset(), s.selfRtv.Reset();
    s.selfState = 0;
}

}  // namespace vectors_impl

}  // namespace simqvfr::vectors
