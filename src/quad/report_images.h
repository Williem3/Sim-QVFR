// [experiment] report_images=1 (a Detailed logs launch): small pictures of a few composed frames for an issue report,
// the composed left eye and the left focus view, in logs\captures\report\ (the launcher's report zip takes
// logs\captures). Read back without a wait in the game's calls (a thread of ours waits for the copy), shrunk by a box
// filter to at most kReportImageMaxWidth wide, kReportImageBytes in all per session. Pure, for tests/report_images_test.cpp.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace simqvfr::report_images {

// The composed frames (counted from the session's first) whose pictures are saved.
inline constexpr uint64_t kFrames[] = {600, 1800, 3600};
inline constexpr unsigned kReportImageMaxWidth = 640;
inline constexpr uint64_t kReportImageBytes = 4ull << 20;

inline bool due(uint64_t composedFrame) {
    return std::find(std::begin(kFrames), std::end(kFrames), composedFrame) != std::end(kFrames);
}

// The whole-number shrink that brings `width` to at most `maxWidth` (1: as it is).
inline unsigned shrink_factor(unsigned width, unsigned maxWidth) {
    return maxWidth == 0 || width <= maxWidth ? 1u : (width + maxWidth - 1) / maxWidth;
}

// Whether a picture of `bytes` still fits the session's budget after `used` bytes.
inline bool fits(uint64_t used, uint64_t bytes, uint64_t budget = kReportImageBytes) {
    return bytes <= budget && used <= budget - bytes;
}

// 8-bit four-channel pixels (rows `pitch` bytes apart) shrunk `factor` times each way by averaging factor x factor
// blocks (a partial block at the right or bottom edge is dropped), written as opaque BGRA (`swapRB`: the source is
// RGBA). `outW` / `outH`: the result's size.
inline std::vector<uint8_t> shrink_bgra(const uint8_t* src, unsigned width, unsigned height, size_t pitch,
                                        unsigned factor, bool swapRB, unsigned& outW, unsigned& outH) {
    factor = std::max(1u, factor);
    outW = width / factor;
    outH = height / factor;
    std::vector<uint8_t> out(size_t{outW} * outH * 4);
    const unsigned n = factor * factor;
    for (unsigned y = 0; y < outH; ++y)
        for (unsigned x = 0; x < outW; ++x) {
            unsigned sum[3] = {};
            for (unsigned dy = 0; dy < factor; ++dy) {
                const uint8_t* row = src + size_t{y * factor + dy} * pitch + size_t{x} * factor * 4;
                for (unsigned dx = 0; dx < factor; ++dx)
                    for (int c = 0; c < 3; ++c) sum[c] += row[dx * 4 + c];
            }
            uint8_t* o = &out[(size_t{y} * outW + x) * 4];
            const unsigned blue = swapRB ? 2 : 0, red = swapRB ? 0 : 2;  // the source's channels for B and R
            o[0] = static_cast<uint8_t>((sum[blue] + n / 2) / n);
            o[1] = static_cast<uint8_t>((sum[1] + n / 2) / n);
            o[2] = static_cast<uint8_t>((sum[red] + n / 2) / n);
            o[3] = 255;
        }
    return out;
}

}  // namespace simqvfr::report_images
