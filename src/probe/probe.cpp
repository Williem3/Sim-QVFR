#include "probe.h"

#include <atomic>
#include <cstdint>

#include "../log.h"

namespace simqvfr {
namespace {

constexpr uint64_t kSequenceEveryFrames = 1800;
// Counted in xrEndFrame calls reaching this layer, which VectorXR frame generation doubles.
constexpr int kSequenceFrames = 6;

std::atomic<uint64_t> frame{0};
std::atomic<bool> sequenceActive{false};
std::atomic<int> sequenceFramesLeft{0};

}  // namespace

bool probe_sequence_active() { return sequenceActive.load(std::memory_order_relaxed); }

void probe_frame_end() {
    const uint64_t f = ++frame;
    if (sequenceActive) {
        if (--sequenceFramesLeft <= 0)
            sequenceActive = false;
    } else if (f % kSequenceEveryFrames == 0) {
        logd("probe sequence begin frame=%llu (next %d frames, every traced call in order)",
             static_cast<unsigned long long>(f), kSequenceFrames);
        sequenceFramesLeft = kSequenceFrames;
        sequenceActive = true;
    }
}

}  // namespace simqvfr
