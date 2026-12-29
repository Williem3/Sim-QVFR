// What other files use from focus_corners.cpp ([experiment] multiview_focus_mask).
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"
#include "engine/multiview/hook_entries.h"
#include "engine/multiview/focus_textures.h"

namespace simqvfr::mv12 {
namespace impl {

// Right after the core's whole clear of a focus depth (slice 1's or a focus texture's: `dsv`), with the game's clear
// value: the corners cleared again at the near value, where the mask is in force (the reason said once when not).
void focus_corners_clear(List* l, ListState& s, D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CLEAR_FLAGS flags, float depth);
// Focus AA's copies of focus view `eye` (w x h, resting in `rest`), right after they are copied in, by the frame
// `g`'s shape: the masked texels filled from the nearest texel the scene drew, colour, depth and vectors alike. False:
// not filled (why; that eye's corners not cleared from the next frame). True also where nothing is masked.
bool focus_corners_fill(ID3D12GraphicsCommandList* l, const Geometry& g, int eye, ID3D12Resource* colour,
                        ID3D12Resource* depth, ID3D12Resource* vectors, uint32_t w, uint32_t h,
                        D3D12_RESOURCE_STATES rest, const char*& why);
// Whether focus AA's copies are to be made with unordered access (the fill writes them): the mask asked at the start;
// and whether the three copies' formats take typed UAV loads and stores here (no: plain copies, the mask off, said).
bool focus_corners_copies_uav();
bool focus_corners_formats_ok(ID3D12Device* d, const DXGI_FORMAT (&f)[3]);
// Focus AA refused view `eye` this call: its corners aren't cleared until a fill of it runs again.
void focus_corners_eye_refused(int eye);
// The frame's geometry, before it is published: the corner shape it is drawn with (the clear and the fill read it).
void focus_corners_frame(Geometry& g);
// Whether the area drawn in `eye`'s focus view grew since its last call (a smaller radius, a wider margin, the mask
// off): its upscaler's history starts over once.
bool focus_corners_history_reset(const Geometry& g, int eye);
// Each second: the clears and fills.
void focus_corners_second();

}  // namespace impl
}  // namespace simqvfr::mv12
