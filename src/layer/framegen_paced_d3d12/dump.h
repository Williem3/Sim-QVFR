// [experiment] framegen_paced_dump=N: one game frame's picture inputs written to the log folder, for the lab's offline
// comparison (design: the warp moved by a whole step against the real next frame). Off by default and never started
// on its own. Each eye's composed image, each view's vectors and depth are copied on our queue into read-back buffers
// with the frame's first warp; once that list is done, the presenter writes them as raw rows (one .bin each) with a
// text file of their sizes, formats, tangents, poses, jitter and depth terms.
#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

#include "layer/framegen_paced_d3d12/picture.h"

namespace simqvfr::layer::framegen_paced_d3d12 {

struct Dump {
    // The copies recorded on `list` (ours). False: nothing recorded (logged).
    bool record(ID3D12Device* device, ID3D12GraphicsCommandList* list, const FramePicture& p, uint64_t frame);
    void submitted(uint64_t value);
    // Once our fence passed the list's value: the files written. True: done (written or failed), nothing left to do.
    bool write_when_done(uint64_t done);

  private:
    struct Item {
        std::string name;
        Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        uint32_t rows = 0;
        uint64_t rowBytes = 0;
    };
    bool add(ID3D12Device* device, ID3D12GraphicsCommandList* list, const char* name, ID3D12Resource* from,
             D3D12_RESOURCE_STATES rest, uint32_t slice, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
    std::vector<Item> items_;
    std::string text_;
    uint64_t frame_ = 0, value_ = UINT64_MAX;
    bool recorded_ = false, written_ = false;
};

}  // namespace simqvfr::layer::framegen_paced_d3d12
