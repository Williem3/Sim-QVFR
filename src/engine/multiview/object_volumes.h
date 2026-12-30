// [experiment] ace_object_motion (live, 0 by default; only with framegen_msaa_vectors=1): the game's moving draws as
// volumes on the MSAA camera route's vectors (recon: ace/object-motion). Each frame, at every draw whose root parameter
// 2 is a CBV in an upload buffer the core follows: one CopyBufferRegion of its 192-byte block (world at 0, prevWorld at
// 64, bounds at 160/176: logic_object_motion.h) into a buffer of ours by draw slot, and the draw's mesh (its index buffer
// place, first index, count, base vertex, shaders) noted. At the frame's end, on our list after the vectors pass, per
// eye: the draws whose mesh moved lately (read-backs a few frames old, never waited for) become volumes, a box from the
// mesh's own bounds or a cylinder for a wheel, at most 256, nearest and largest first; their matrices now and before
// straight from the copied blocks on the GPU; the camera from the resolve's rows (its current block, checked against
// the inverse each frame, and its previous block); the cockpit kept on the head's vectors by the head box. Off until the
// session's read-backs prove the block's layout and that prevWorld is the frame before's world (one line says why);
// any failure leaves the camera's vectors as they are. Focus views: none (their camera isn't the resolve's).
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"

namespace simqvfr::mv12 {
namespace impl {

struct ListState;
extern std::atomic<uint32_t> objVolArmed;  // the frame stamp whose draws are copied (0: none)
void vol_draw(List* l, ListState& s, UINT indices, UINT startIndex, INT baseVertex);
inline void vol_draw_hook(List* l, ListState& s, UINT indices, UINT startIndex, INT baseVertex) {
    if (objVolArmed.load(std::memory_order_relaxed)) vol_draw(l, s, indices, startIndex, baseVertex);
}
// Whether the key wants the vectors' motion textures drawable (R16G16_FLOAT with ALLOW_RENDER_TARGET).
bool vol_wanted();
bool vol_drawing();
// The route saw a camera cut at `stamp`: the meshes' places, the camera and the levels forgotten, no volumes until a
// frame from after it is read back.
void vol_cut(uint32_t stamp);  // (the key on and not ace_object_motion=2: vol_apply may draw this frame)
// The frame's end, before our vectors pass: read-backs taken in, the next frame armed. (msaa_vectors_frame, no lock
// of its held across a game call)
void vol_frame(uint32_t now, bool active);
// The game's ExecuteCommandLists, once the call returned: the lists holding this frame's copies counted on `q`.
void vol_game_submitted(const void* q, UINT n, ID3D12CommandList* const* cmds);
extern std::atomic<bool> mvvResolveSeen;  // (msaa_vectors.cpp: the route recorded the game's resolve this session)
// One eye's volumes onto `motion` (resting in NON_PIXEL_SHADER_RESOURCE), recorded on our list `cl` after the vectors
// pass. `rows` our rows buffer (resting COMMON): the current view-projection at `nowOffset`, the previous at
// `beforeOffset`, an identity at `identityOffset` (the current block used only while the read-backs find it the
// inverse's inverse). False: none drawn (the vectors as they were). The list's graphics state, pipeline and heap
// are the volumes' afterwards.
struct VolCall {
    ID3D12GraphicsCommandList* list = nullptr;
    int eye = 0;
    uint32_t now = 0;
    ID3D12Resource *motion = nullptr, *depth = nullptr, *rows = nullptr;
    int rect[4] = {};
    double terms[2] = {};
    float jitter[2] = {};
    uint32_t nowOffset = 0, beforeOffset = 0, identityOffset = 0;
    uint32_t cameraOffset = 0;        // T(the camera now) in `rows`: for worlds relative to the camera of the frame now
    uint32_t cameraBeforeOffset = 0;  // (the tests' controls: another view for the frame before; 0 the same)
    ID3D12Fence* fence = nullptr;     // the route's fence and the value our list signals once it ran
    uint64_t fenceValue = 0;
    float cockpitM = 0;    // the route's cockpit distance (its head-only pixels), metres
    uint64_t roomGen = 0;  // the depth room's generation (the eyes' places read back for it)
    bool mayDraw = true;   // (false: hold off this call; the mode read once at the frame's start, or no kept copy)
};
bool vol_apply(const VolCall& c);
// Around vol_apply: the camera's vectors (`motion`, resting in NON_PIXEL_SHADER_RESOURCE) kept in `keep` (the same
// description, resting in COMMON), and put back unless the 64-bit word at `offset` in `word` (resting in `wordRests`)
// is 0: the route's proof, so a frame it shows as drawn (a camera cut among the reasons) keeps no volume.
void vol_keep(ID3D12GraphicsCommandList* cl, ID3D12Resource* motion, ID3D12Resource* keep);
void vol_put_back(ID3D12GraphicsCommandList* cl, ID3D12Resource* motion, ID3D12Resource* keep, ID3D12Resource* word,
                  UINT64 offset, D3D12_RESOURCE_STATES wordRests);
// At the end of our list (after both eyes): this frame's blocks and the rows copied to a read-back of ours.
void vol_after(ID3D12GraphicsCommandList* cl, uint32_t now, ID3D12Resource* rows, uint32_t rowsBytes,
               uint32_t inverseRow, int offsetRow, int offsetComp, uint64_t roomGen);
// After our list's submission on `q`: the read-back's fence.
void vol_submitted(ID3D12CommandQueue* q, uint32_t now);

}  // namespace impl
}  // namespace simqvfr::mv12
