// Lower periphery texture detail's live value, for the layer (no D3D12 headers): the D3D12 multi-view service's setter
// (d3d12_multiview.h set_periphery_mip, Options::peripheryMip).
#pragma once

namespace simqvfr::mv12 {

// The mip levels the eyes' implicit-LOD samples go down by from the next frame on (0: the game's detail). Logged on a
// change ("d3d12 multiview: periphery texture detail: ...").
void set_periphery_mip(float eyeLevels);
// The rain switches ([experiment] ace_multiview_flags_width, ace_multiview_oit_composite; live): d3d12_multiview.h's.
void set_rain_switches(bool flagsWidth, bool oitComposite);
// [experiment] ace_multiview_flags_eyes_game (live): d3d12_multiview.h's.
void set_flags_eyes_game(bool on);
// [experiment] ace_multiview_live_slice1 (live): d3d12_multiview.h's.
void set_live_slice1(bool on);
// [experiment] ace_multiview_live_census (live): d3d12_multiview.h's.
void set_live_census(bool on);
// [experiment] ace_multiview_live_compute_pass (live): d3d12_multiview.h's.
void set_live_compute_pass(bool on);
// [experiment] ace_multiview_live_holds_off (live): d3d12_multiview.h's.
void set_live_holds_off(bool on);
// [experiment] ace_multiview_resolve_census, _msaa_trace, _live_slice1_msaa (live): d3d12_multiview.h's.
void set_resolve_census(bool on);
void set_msaa_trace(bool on);
void set_live_slice1_msaa(bool on);
void set_focus_textures_msaa(bool on);
// [experiment] ace_multiview_shadow_dump (live): d3d12_multiview.h's.
void set_shadow_dump(bool on);
// [experiment] ace_multiview_leave_out, _leave_out_dump, _leave_out_fill (live): d3d12_multiview.h's.
void set_leave_out(const char* text, bool dump, const char* fill);
// [experiment] ace_multiview_live_mask_fix (live): d3d12_multiview.h's.
void set_live_mask_fix(bool on);
// [experiment] ace_multiview_live_read_fix (live): d3d12_multiview.h's.
void set_live_read_fix(bool on);
// [experiment] ace_multiview_live_mirror_fix (live): d3d12_multiview.h's.
void set_live_mirror_fix(bool on);
// [experiment] ace_multiview_focus_hold_size (live): d3d12_multiview.h's.
void set_focus_hold_size(bool on);
// [experiment] ace_multiview_live_patch_ahead (live): d3d12_multiview.h's.
void set_live_patch_ahead(bool on);
// Calls into the OpenXR runtime marked on their thread: d3d12_multiview.h's.
void runtime_call(bool enter);
int runtime_call_depth();  // (the tests: the marks on this thread now)
// [experiment] ace_multiview_sky_eye_log (at launch): d3d12_multiview.h's.
void set_sky_eye_log(bool on);
// [experiment] ace_multiview_sky_eye_fix (live): d3d12_multiview.h's.
void set_sky_eye_fix(bool on);
// [experiment] ace_msaa_vectors_log (live): d3d12_multiview.h's.
void set_msaa_vectors_log(bool on);
// [experiment] ace_msaa_depth_fill_own_list (live): d3d12_multiview.h's.
void set_msaa_depth_fill_own_list(bool on);
// [experiment] framegen_msaa_vectors and its limits (live): d3d12_multiview.h's.
void set_msaa_vectors(bool on, uint32_t cockpitCm, uint32_t limitPpm, uint32_t cutCm, uint32_t cutDeg);
// [experiment] ace_object_motion_log (live, 0 by default): the game's per-draw object blocks recorded, numbers only
// (engine/multiview/object_motion.h); object_motion_frame at each xrEndFrame (off: one load).
void set_object_motion_log(bool on);
// [experiment] ace_object_motion: the moving draws as volumes on the MSAA route's vectors (object_volumes.h).
void set_object_motion(bool on);
// The same with its mode (1 the volumes, 2 the copies and proofs only, the volumes held off) and whether our own car's
// parts are volumes too ([experiment] ace_object_motion_own; else the route's cockpit rule keeps them).
void set_object_motion_mode(int mode, bool ownParts);
// The paced frame generator dumps a picture as `dump`: the blocks and rows of `pictureFrame` (the multiview frame its
// leased ring entries hold; 0: not known, the frame already ended by the core's counter) written beside it once read
// back (with ace_object_motion 1 or 2). Returns the multiview frame taken; `counter` (optional) the core's counter.
uint32_t object_motion_dump(uint64_t dump, uint64_t pictureFrame, uint32_t* counter = nullptr);
void object_motion_frame();
// [experiment] ace_multiview_sky_own_map (live): d3d12_multiview.h's.
void set_sky_own_map(bool on);
void set_volume_game(bool ace);
// ... and where its value came from ("ACE's default", "set in the ini", ...: a literal), for its lines.
void set_sky_own_map_source(const char* from);
// [experiment] ace_multiview_live_tile_fix, ace_multiview_live_tile_wipe (live): d3d12_multiview.h's.
void set_live_tile_fix(bool on);
void set_live_tile_wipe(bool on);
// [experiment] ace_multiview_live_block (live): d3d12_multiview.h's.
void set_live_block(uint32_t block);
// [experiment] multiview_focus_mask's shape (live): d3d12_multiview.h's.
void set_focus_corners(bool on, float radius, int points, const float* point, int marginTexels);
// The spray ghost's dev keys (live): d3d12_multiview.h's.
void set_ghost_probe(bool on);
void set_ghost_bisect(bool on);
void set_flags_fixes(bool wholeClear, bool twoViewports);
// [experiment] ace_multiview_focus_group (live): d3d12_multiview.h's.
void set_focus_group(bool on);
// [experiment] ace_multiview_focus_upscale, _focus_jitter, _focus_mip (live): d3d12_multiview.h's.
void set_focus_quality_keys(bool upscale, bool jitter, bool mip);

}  // namespace simqvfr::mv12
