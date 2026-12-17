// Separate eyes on D3D12 (mod_api.h SqvfrFocusImages::separate_eyes): the pure rules behind layer/eye_join_d3d12.cpp,
// kept here so the offline tests (tests/eye_join_test.cpp) check them without a device or a runtime. A game that submits
// each eye in a swapchain of its own (OpenComposite) has its two eye images joined into one double-wide image, each eye
// its half, which the D3D12 compositor then reads as it reads a double-wide game's.
#pragma once

#include <cmath>
#include <cstdint>

namespace simqvfr {

// What a swapchain the game makes is to the join.
enum class EyeChainFit {
    Eye,      // an eye's image: the offered eye's shape, one slice, one sample
    NotEye,   // another shape (OpenComposite's 4x4 chain, a UI quad): left alone
    Refused,  // an eye's shape the join can't read (a texture array, MSAA): logged, the game runs unchanged
};

// The eye's shape is matched by aspect, not by exact size: a game may scale the size it was offered (its own render
// scale). `colour`: the chain is a colour attachment (depth chains are never eyes).
constexpr double kEyeAspectTolerance = 0.03;
inline EyeChainFit eye_chain_fit(uint32_t width, uint32_t height, uint32_t arraySize, uint32_t sampleCount,
                                 uint32_t offeredW, uint32_t offeredH, bool colour) {
    if (!colour || !width || !height || !offeredW || !offeredH) return EyeChainFit::NotEye;
    const double wanted = static_cast<double>(offeredW) / offeredH;
    const double aspect = static_cast<double>(width) / height;
    if (std::abs(aspect / wanted - 1) > kEyeAspectTolerance) return EyeChainFit::NotEye;
    if (arraySize != 1 || sampleCount != 1) return EyeChainFit::Refused;
    return EyeChainFit::Eye;
}

// The two eye chains join only when they are one size: each is half of the joined image.
inline bool eye_chains_match(uint32_t w0, uint32_t h0, int64_t format0, uint32_t w1, uint32_t h1, int64_t format1) {
    return w0 && h0 && w0 == w1 && h0 == h1 && format0 == format1;
}

// An eye's rect in its own image, moved to that eye's half of the joined image (`eyeW` each eye's width there).
struct JoinRect {
    int32_t x = 0, y = 0, width = 0, height = 0;
};
inline JoinRect joined_rect(int eye, JoinRect rect, uint32_t eyeW) {
    rect.x += eye * static_cast<int32_t>(eyeW);
    return rect;
}

// Which eye each chain is. Before the first frame names them (creation order: OpenComposite makes the left first), the
// order they were made in; the frame's projection views then say, and a swapped pair is put right.
struct EyePair {
    uint64_t chain[2] = {0, 0};
    // The eye `chain` is (0 left, 1 right), or -1: not one of the pair.
    int eye_of(uint64_t c) const { return c && c == chain[0] ? 0 : c && c == chain[1] ? 1 : -1; }
    // A frame's views 0 and 1 (their swapchains). True: they are this pair (swapped into place if they came the other
    // way round, `swapped` then true).
    bool match_views(uint64_t view0, uint64_t view1, bool& swapped) {
        swapped = false;
        if (!chain[0] || !chain[1]) return false;
        if (view0 == chain[0] && view1 == chain[1]) return true;
        if (view0 == chain[1] && view1 == chain[0]) {
            const uint64_t t = chain[0];
            chain[0] = chain[1];
            chain[1] = t;
            swapped = true;
            return true;
        }
        return false;
    }
};

// A frame's releases of the two eye images: the first is held until the second, then both are joined. A second release
// of the eye already held (the other eye never came) gives the held one back unjoined.
enum class EyeRelease {
    Hold,         // the first eye of the frame: held
    Join,         // the second eye: join both, then release both
    ReleaseHeld,  // the held eye released again before the other: give the held one back alone, hold this one
};
struct EyeReleases {
    int held = -1;  // the eye held, or -1
    EyeRelease on_release(int eye) {
        if (held < 0) {
            held = eye;
            return EyeRelease::Hold;
        }
        if (held == eye) return EyeRelease::ReleaseHeld;  // (held stays this eye: its new image is held)
        held = -1;
        return EyeRelease::Join;
    }
};

}  // namespace simqvfr
