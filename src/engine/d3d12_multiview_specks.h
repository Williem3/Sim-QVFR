// Live eyes under MSAA: the bright specks at the region's bottom edge (recon: ace/four-views-msaa-live-specks). Three
// [experiment] keys, read live (the layer's read_live):
//  - ace_multiview_live_veil_fix (on by default for ACE, off for other games): the veil resample per focus box maps
//    each focus view's eye pixel to its place in the eyes' packed region (at the launch size: the constants as before);
//  - ace_multiview_live_resolve_clear (1 by default for ACE, 0 for other games; 1 once per region change or when the
//    texture is made again; 2 every frame; 0 off): the game's MSAA resolve's output (a texture of the eye atlas's size
//    the post stage doesn't make a room) set to 0 outside the region, each mip whose state its list knows (only while
//    the eyes are live);
//  - ace_multiview_live_specks_log (0 by default): once per region change, the rows around the region's bottom of the
//    resolve's output (mips 0 and 1) and of the veil: their highest value and non-zero texels inside and outside.
#pragma once

namespace simqvfr::mv12 {

// `veilFrom`, `clearFrom`: where each value came from, for the line ("set in the ini", "ACE's default", ...).
void set_live_specks(bool veilFix, int resolveClear, bool log, const char* veilFrom = nullptr,
                     const char* clearFrom = nullptr);
// (the tests) a resource made at `resource`'s address, as the creation hooks tell it (forget_address).
void live_resolve_made_for_tests(const void* resource);
// (the tests) the values set last.
void live_specks_now(bool& veilFix, int& resolveClear, bool& log);
// (the tests) `pso` taken as the game's MSAA resolve, as the post stage's recognition would take it: its multisampled
// scene t<ms>, depth t<depth>, history t<history>, output u<uav> (space 0); ms ~0u: forgotten again.
void live_resolve_pipe_for_tests(const void* pso, unsigned ms, unsigned depth, unsigned history, unsigned uav);

}  // namespace simqvfr::mv12
