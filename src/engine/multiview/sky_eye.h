// What other files use from sky_eye.cpp: the sky's shared ray grid measured against both eyes' projections.
#pragma once

#include "engine/multiview/common.h"
#include "engine/multiview/core.h"

#include <functional>
#include <string>
#include <vector>

namespace simqvfr::mv12 {
namespace impl {

// The pipelines found by structure (dxil_sky.h), each a count so the hooks skip it all while there are none.
extern std::atomic<uint32_t> skyGridsN, skyDrawsN, skyFogsN, skyDerivedN, skyRuledN;
// [experiment] ace_multiview_sky_eye_log: off, no shader is read for it (the counts stay 0: no hook work).
bool sky_eye_log_on();
// (the packing worker) a compute pipeline's shader read: a ray grid's writer, by its constants' rows.
void sky_grid_check(const void* pso, uint64_t hash, const std::vector<uint8_t>& code,
                    const std::function<const std::string&()>& ir);
void sky_grid_forget(const void* pso);
// (a graphics pipeline made: one made at a released one's address is no sky or haze pipeline until read again)
void sky_pipeline_made(const void* pso);
// (a twin carrying the sky rule published for the game's pipeline: drawn unmeasured, it keeps every view the game's)
void sky_rule_twin(const void* pso);
// (a resource made at an address: a texture of the grid's map there before is that no more)
void sky_texture_made(const void* resource);
// (a resource made, the own map asked at launch) a UAV-capable one's age as made (view_age_tick): a view record of its
// address older than that is an earlier resource's
void sky_note_created(const void* resource, D3D12_RESOURCE_FLAGS flags);
// (a placed resource made, the own map asked at launch: only such a one can be aliased) and the submission's second
// half: the lists booked as submitted once they were forwarded (sky_submitted checks before)
void sky_note_placed(const void* resource);
void sky_submit_booked(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds);
// (a resource released, its liveness followed) a pair naming it let go at once, the rows of every frame slot too
void sky_texture_gone(const void* resource);
// (frame.cpp) one more each time pairs are let go at once; the slot just copied gets no pair if it moved meanwhile
// (its rows were made before); and the tests' hook between the rows and their copies
uint32_t sky_rows_gen();
void sky_rows_unpaired(uint32_t slot);
void sky_rows_test_hook();
// (ExecuteCommandLists, while a sky draw carries pairs) the order of the lists that made the right versions readable:
// earlier on the same direct queue or in the same call, else the sky list's frame slot gets no pair before it runs
void sky_submitted(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* cmds);
// (every list's barriers) the transitions of the chain's textures the own map follows; nothing while none is watched.
void sky_note_barriers(List* l, UINT n, const D3D12_RESOURCE_BARRIER* b);
// (the state log: an enhanced barrier naming a watched texture)
void sky_note_enhanced(UINT32 n, const D3D12_BARRIER_GROUP* groups);
// (the state log, draws.cpp) how the sky's first pipeline's stereo draw went on list `l`: kSkyRoute*, a kept one's
// GroupKeep, whether its eyes are drawn by the twin; and the flush that replays a grouped one's focus views.
enum SkyRoute : uint8_t { kSkyRouteGame, kSkyRouteDoubled, kSkyRouteSplit, kSkyRouteGroup, kSkyRouteKept, kSkyRoutes };
extern std::atomic<List*> skyRouteFor, skyFlushFor;
void sky_eye_route(List* l, uint8_t route, uint8_t keep, bool byTwin);
void sky_eye_flushed(List* l, uint8_t why);
// (the twin worker) a stereo pipeline whose vertex shader writes its eye's screen UV and whose pixel shader samples at
// it: the rows each eye projects with.
// (the packing worker, after its twin was published; the twin's record tells it is still that pipeline's)
void sky_draw_check(ID3D12PipelineState* pso, const std::shared_ptr<Twin>& twin, const std::vector<uint8_t>& vs,
                    const std::vector<uint8_t>& ps);
// A session's device (start, and its end with null): our objects of another device let go.
void sky_eye_reset_for(ID3D12Device* d);
// After a dispatch of a ray grid's writer, and before a stereo draw of a sky pipeline: their rows copied out (once a
// frame each) by a dispatch of ours, read kSkyLag frames later.
void sky_grid_dispatch(List* l, ListState& s, UINT x, UINT y);
void sky_eye_draw(List* l, ListState& s);
// After any dispatch while the grid's maps are followed: one that reads one makes its outputs the grid's too (the
// game's upscaling of the map the sky samples). And (the log's haze) a scene pipeline's view rows at its draw.
void sky_any_dispatch(List* l, ListState& s, UINT x, UINT y);
void sky_fog_draw(List* l, ListState& s);
// The rows a frame slot holds (frame()): whether a remap is in force there, read by that slot's draws.
void sky_eye_slot(uint32_t slot, const float (&h)[2][8]);
bool sky_eye_slot_remap(uint32_t slot);
// Each frame: the slots due read, the grid measured against both eyes, the verdict logged once and on a change.
void sky_eye_frame();
// [experiment] ace_multiview_sky_eye_fix (0 by default; live, its rule in the twins only when on at launch): the twins'
// sky reads at each eye's remap (an eye whose read is off by kSkyFitTexels or more).
bool sky_eye_fix_on();
// ... asked at launch (the measuring and the twins' rule follow it), and a remap now in force for either eye.
bool sky_eye_rule_asked();
// [experiment] ace_multiview_sky_own_map asked at launch (the twins' own-map lookup; live after that).
bool sky_own_rule_asked();
bool volume_rule_asked();
bool sky_eye_remapping();
// Each eye's remap rows (logic_sky_eye.h SkyRemap::h; [0] 0: the game's read) as frame() writes them in rows 10-13,
// and the line for a change of the key.
void sky_eye_rows(float (&h)[2][8]);
void fog_snapshot(uint32_t slot, unsigned row, const float* data);
void fog_disposed(uint64_t);
void fog_reset(List*, const ListState&);
D3D12_GPU_VIRTUAL_ADDRESS fog_rows(List*, ListState&);
void fog_execute(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*,
                 const std::function<void(UINT, ID3D12CommandList* const*, UINT)>&);
void fog_publish(uint32_t slot, float (&h)[2][8]);
void mirror_note(const D3D12_SHADER_BYTECODE&);
bool mirror_scatter(List*, ListState&, UINT, UINT, UINT);
void fog_observe(List*, ListState&, bool);

}  // namespace impl
}  // namespace simqvfr::mv12
