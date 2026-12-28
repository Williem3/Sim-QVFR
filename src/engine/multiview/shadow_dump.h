// What other files use from shadow_dump.cpp ([experiment] ace_multiview_shadow_dump).
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"

namespace simqvfr::mv12 {
namespace impl {

struct ListState;

extern std::atomic<bool> shadowDumpOn;
extern std::atomic<int> shadowDumpNotRead;  // (the tests: shots that came back not read)
// The producer's focus redraw for `eye` just drawn on `l` (per_eye_after): the dump's shots recorded there.
void shadow_dump_producer(List* l, ListState& s, int eye, const Geometry& g);
// ... its focus redraw refused (MSAA with focus textures): the eye mask the focus views read, after its eye draw.
void shadow_dump_eye_only(List* l, ListState& s, const Geometry& g);
// A texture a mask producer's focus redraw writes (0: its mask room), reads at t0 (1: the depth) or reads at the
// eye-atlas UV unmapped (2: the normals).
void shadow_dump_note(int kind, ID3D12Resource* r);  // (3 + slot: what a mask slot's index named at a scene draw)
// Each frame: the dump due (10 s after the launch size's focus views, 3 s after the eyes stand live below 90%).
void shadow_dump_frame(const Geometry& g);
// A draw whose pipeline reads a mask slot by index (mask_bind): counted for the dump's frame after its shots.
void shadow_dump_draw(const void* pso);

}  // namespace impl
}  // namespace simqvfr::mv12
