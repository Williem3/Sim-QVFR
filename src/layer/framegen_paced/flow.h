// The motion of the pixels themselves between two images, from the optical flow unit of NVIDIA's graphics cards (Turing
// and later, nvofapi64.dll of the driver). It runs beside the rest of the GPU. The paced frame generator's warp
// uses it where the game's motion vectors do not explain what is seen (warp.h).
//
// The presenter's thread only. Nothing is loaded or made before the first run; one that fails
// turns the module off until release.
// A build without NVIDIA's Optical Flow SDK headers (CMake's NVOF_SDK_DIR) has none.
//
// Ported from AMS2 QVFR (src/proxy/framegen_flow.h), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
#pragma once

#include <d3d11.h>

#include <cstdint>

namespace simqvfr::layer::framegen_paced::flow {

constexpr uint32_t kGrid = 4;  // pixels per vector each way
constexpr DXGI_FORMAT kImageFormat = DXGI_FORMAT_R8_UNORM, kVectorFormat = DXGI_FORMAT_R16G16_SINT;
inline uint32_t cells(uint32_t pixels) {
    return (pixels + kGrid - 1) / kGrid;
}

// Asks for the vectors from `image` to the place of the same content in `reference` (both w x h, kImageFormat) in
// `vectors` (cells(w) x cells(h), kVectorFormat, 1/32 pixel). All three with shader and render target binding. The unit
// works on its own; a draw that reads the vectors waits for it. False: there are none.
bool run(ID3D11DeviceContext* c, ID3D11Texture2D* image, ID3D11Texture2D* reference, ID3D11Texture2D* vectors,
         uint32_t w, uint32_t h);
bool off();      // a run failed since the last release
void release();  // before a texture given to run goes, device change, shutdown

}  // namespace simqvfr::layer::framegen_paced::flow
