// LMU's multi-view rendering in the eye passes (gate C of docs/recon-lmu.md "Multi-view rendering"; [experiment]
// lmu_mvr=1 with lmu_qvfr=1). In passes 0 and 1 every draw with a depth target bound (and no geometry, tessellation or
// stream output stage) runs the game shader's converted twin (mvr_probe.h) with NVIDIA's single-pass stereo on, or with
// instancing (mvr_probe.h MvrBackend: the draw made with twice its instances, the instanced twin picking the viewport
// by the instance's parity), so it also draws that eye's focus view beside the eye: the clip remap in cb13, a second
// viewport (and scissor) right of the game's, scaled from the eye's size to the focus view's (so the
// quarter-resolution pass gets its own). If NVIDIA's driver refuses single-pass stereo, instancing takes over for the
// rest of the session where the probe attached its twins. The lens mask
// draws with two views too (its mesh is in the eye's clip space, so the twin puts it where the focus view sees the hidden
// area: docs/recon-lmu.md "R6a run"). Gate C (lmu_mvr=1): passes 2-3 still render the focus views and the headset shows
// those; at sample frames the focus region of pass 0/1's resolved scene is compared with pass 2/3's own (alignment,
// brightness), the images saved in logs\captures. Gate D (lmu_mvr=2, mvr_keep_focus): the focus region is kept after
// pass 0/1's resolve, and pass 2/3's resolve (in cubeDX11_ApplyPostProcess) becomes a copy of it into the top-left, so
// their post-processing runs on the focus view the eye pass drew while they skip the scene (the four passes' code, gone ). The
// eyes' post-processing reads only their own corner of the targets.
#pragma once

#include "../../engine/image_compare.h"
#include "../../engine/screen_changes.h"
#include <atomic>
#include <cstdint>
#include <vector>

#include "../../quad/focus_mask.h"
#include "../../quad/car_lighting.h"
#include "car_motion.h"
#include "focus_math.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11RenderTargetView;
struct ID3D11Resource;
struct ID3D11Texture2D;

namespace lmu {

struct CarLightBlock;  // car_light.h

struct MvrPassView {
    int eye = 0;
    float remap[4] = {1, 0, 1, 0};    // a, b, c, d: the focus view's clip x = a x + b w, y = c y + d w (focus_math.h)
    unsigned eyeW = 0, eyeH = 0;      // the size the eye renders at (its corner of the targets)
    unsigned focusW = 0, focusH = 0;  // the focus view's (its region in the targets, what the post reads)
    // What the scene's draws draw it at from the same corner (engine/dlss_views.h dlss_focus_scale: smaller for DLSS
    // super resolution, which upscales it into the region before the post); 0: focusW x focusH.
    unsigned focusRenderW = 0, focusRenderH = 0;
    // The eye's corner of its final (the eye target): eyeW x eyeH stretched by the game's final blit when its render
    // scale isn't 1 (focus_math.h final_extent); 0: as eyeW x eyeH. The focus final goes beside it, at the focus size.
    unsigned finalEyeW = 0, finalEyeH = 0;
    // The focus final's size beside that corner when it isn't the focus view's own (0: it is). Set by the pass
    // itself under FSR (mvr_fsr), whose upscale stretches the focus view like the eye.
    unsigned finalFocusW = 0, finalFocusH = 0;
    FocusBox box{};                 // its tangents and the eye's (the focus post's glare mapping; valid: known)
    // DLAA (engine/dlss_views.h): the clip shift (x += s[0] w, y += s[1] w) the eye's [0] and the focus view's [1] draws carry
    // this frame, which their images lose in DLAA. The overlays drawn after the post (the driver tags, the VR UI) are
    // drawn with their viewports moved back by it, so they land where the world is in the image. Zero: no jitter.
    double overlayShift[2][2] = {};
    // Texture sharpening (engine/dlss_views.h dlss_mip_bias): the mip bias the eye's [0] and the focus view's [1]
    // pixels sample with, through the game's pixel shaders' biased twins (engine/dxbc_patch.h add_focus_mip_bias). Both
    // 0: the game's own pixel shaders.
    float mipBias[2] = {};
};

// The immediate context's vtable entries the hooks use (d3d11.h order: ID3D11DeviceChild's 7, then the context's own).
// The vtable is inside the context and d3d11 rewrites its entries as it runs: every command's as the context goes idle
// (a flush) and busy (a command), and 130 of them, all of these among them, as multithread protection goes on or off.
// A hook on one function an entry held misses the calls through the others, so the hooks are on every function each
// entry is seen holding (mvr_pass.cpp). nvapi_stereo_check lists what d3d11 rewrites.
namespace context_slot {
inline constexpr unsigned kVSSetConstantBuffers = 7, kMap = 14, kUnmap = 15, kIASetVertexBuffers = 18,
                          kIASetIndexBuffer = 19;
inline constexpr unsigned kOMSetBlendState = 35, kOMSetDepthStencilState = 36;  // car slots (mvr_car_slots)
inline constexpr unsigned kPSSetShader = 9, kVSSetShader = 11, kDrawIndexed = 12, kDraw = 13, kDrawIndexedInstanced = 20,
                          kDrawInstanced = 21, kGSSetShader = 23, kOMSetRenderTargets = 33,
                          kOMSetRenderTargetsAndUavs = 34, kSOSetTargets = 37, kDrawAuto = 38,
                          kDrawIndexedInstancedIndirect = 39, kDrawInstancedIndirect = 40, kRSSetViewports = 44,
                          kRSSetScissorRects = 45, kCopySubresourceRegion = 46, kResolveSubresource = 57,
                          kExecuteCommandList = 58, kHSSetShader = 60, kDSSetShader = 64;
// The game's reads of its viewports (YEBIS's start reads the bound one to size its region): given the game's own.
inline constexpr unsigned kRSGetViewports = 95;
// FSR seen at the d3d11 level (mvr_fsr_watch): its compute pass's writes into the eye's image.
inline constexpr unsigned kCSSetUnorderedAccessViews = 68;
// The draws and CopySubresourceRegion only with the focus post (mvr_focus_replay) or instancing (the draws doubled);
// DrawAuto and the indirect draws only with instancing (their instance count can't be doubled: the eye's alone);
// PSSetShader only with texture sharpening possible (mvr_mip_bias_hooks); VSSetConstantBuffers, Map, Unmap and the input
// assembler's buffers only with car tracking (mvr_car_track); the blend and depth-stencil states only with car slots.
inline constexpr unsigned kHooked[] = {kVSSetShader,       kGSSetShader,        kOMSetRenderTargets,
                                       kOMSetRenderTargetsAndUavs, kSOSetTargets, kRSSetViewports,
                                       kRSSetScissorRects, kResolveSubresource, kHSSetShader,
                                       kDSSetShader,       kDrawIndexed,        kDraw,
                                       kDrawIndexedInstanced, kDrawInstanced, kCopySubresourceRegion,
                                       kDrawAuto,          kDrawIndexedInstancedIndirect, kDrawInstancedIndirect,
                                       kPSSetShader,       kVSSetConstantBuffers, kMap, kUnmap,
                                       kIASetVertexBuffers, kIASetIndexBuffer, kOMSetBlendState,
                                       kOMSetDepthStencilState, kExecuteCommandList, kRSGetViewports,
                                       kCSSetUnorderedAccessViews};
}  // namespace context_slot

// The game's immediate context hooked (VSSetShader, the render targets, viewports, scissors, resolves). False: off.
bool mvr_pass_install(ID3D11Device* device);
// Every pass: `view` for a pass that also draws its focus view (0-1), null otherwise. `sample` (pass 0): this frame's
// focus views are compared (the regions copied at each pass's end).
void mvr_pass_begin(int pass, const MvrPassView* view, bool sample, bool replaceResolve = false);
void mvr_pass_end(int pass);
// A command list the game executes inside a pass (LMU's sun shadow casters, recorded on its worker threads) runs as the
// game recorded it: the two views off around it, the hooks passing on whatever d3d11 replays through the context's own
// functions, their copy of the state read again after it. False (lmu_diag switch 2, a live A/B): as before this fix,
// the list executed with the two views as they were and its replayed calls handled like the game's.
void mvr_replay_lists_plain(bool on);
// Dash digits ([experiment] lmu_dlss_dash_digits, live; mvr_pass_live.h, engine/screen_changes.h): a car part whose pixel
// shader reads a 2D render target the game draws into frame after frame without a depth target (a dash screen; a mirror
// is drawn with one) has that screen compared with its last frame, and its pixels where the content changed lose DLSS's
// history on that frame (their vectors point off the view). 1 on (default), 0 off (as before). Needs the car slots
// feeding DLSS's vectors and DLSS (not FSR) running the views; else nothing at all. Any thread.
void mvr_dash_digits(int mode);
int mvr_dash_digits_mode();
// Checks: on this frame; car slot `slot`'s screen register (-1: none); parts showing a screen; verdict lines logged per
// class (0 watched, 1 with a depth target, 2 the other refusals); draws with the mark twin so far; the mark bit DLSS
// gets now; the engine's counts. Render thread.
bool mvr_live_on();
int mvr_live_register(int slot);
unsigned mvr_live_marked();
unsigned mvr_live_lines(int cls);
uint64_t mvr_live_mark_draws();
uint32_t mvr_live_mark_bit();
const simqvfr::ScreenChanges::Stats& mvr_live_screen_stats();
int mvr_live_screens_watched();
// Checks: frames until car slot `slot` is looked at again (-1: never looked at). Render thread.
int64_t mvr_live_look_in(int slot);
// Checks: screens found kept through a gap at their first bind after it (the "kept through a gap" line's, said or not).
uint64_t mvr_live_kept_gaps();
// Checks: every caller's binds of render targets count as the game's (the tests' code shares Sim-QVFR's image), and
// the feature runs without DLSS started (a WARP device).
void mvr_live_for_tests(bool anyCaller, bool withoutDlss);
// Checks' controls: each fix turned off (our bindings kept across a command list that cleared the state; the key looked
// at only at the frame's end), so the tests can show they fail without it.
void mvr_live_test_controls(bool keepAcrossLists, bool keyAtFrameEnd);
// R6c: the lens mask's draws (its vertex shader's role, yebis_shaders.h VsRole) are drawn like the scene's, or dropped
// while `*stale` (a live FOV crop change since the game built the mask: qvfr_frame.cpp maskStale). Null: never dropped.
void mvr_mask_stale(const std::atomic<bool>* stale);
// The lens mask's draws dropped since the last call (qvfr_frame's log).
int mvr_mask_dropped();
// lmu_mask_ab (a measurement): the lens mask's draws and the focus mask dropped while `drop` (the A/B's side without
// them). Between passes.
void mvr_mask_ab_drop(bool drop);
// DLSS's depth before the transparents that write depth ([experiment] lmu_dlss_glass_depth; mvr_pass_glass.h): the car's
// glass is drawn blended and writing depth, so the depth at the pass's end holds the glass where the world is seen
// through it, and DLSS's vectors there were a point half a metre away's. 1: at the first blended draw writing the
// scene's depth after opaque depth in an eye pass (with DLSS on), the depth copied as it stands (dlss_depth_copy_list)
// and read by DLSS; the car slots' target left as the surface behind the glass too. 0: as before (no copy). Before
// mvr_pass_install (its blend and depth state hooks are chosen there).
void mvr_glass_depth(int mode);
// This frame's side of an A/B (lmu_dlss_glass_ab): DLSS reads the copy (true), or only the measurement does. Between
// frames.
void mvr_glass_read(bool read);
// The focus mask (quad/focus_mask.h; [quad] focus_mask, live): in eye passes 0-1 that draw their focus view, right before
// the first draw that tests the scene's depth (after the game cleared it), the focus view's texels outside `area`'s
// shape by more than `marginTexels` get the nearest depth (the far one's opposite by the bound depth test: LMU's reversed
// GREATER, or LESS), so the scene's draws skip them. Into the focus viewport alone, with its own state from a command
// list that restores the game's (NVIDIA's single-pass stereo off around it). The eyes are never masked. Between frames.
void mvr_focus_mask(bool on, const simqvfr::FocusArea& area, unsigned marginTexels);
// The focus corridor ([experiment] lmu_corridor_ab, a measurement; mvr_pass_corridor.h): in eye passes 0-1 drawing their
// focus view, at the focus mask's moment, the focus viewport's texels whose point (by the eye's depth over the box last
// frame) lies outside a corridor ahead get the nearest depth, so the scene skips them. `halfM` its half width, `tallM`
// its height above the road, `startM`-`farM` (0: no end) its reach ahead along the head's level heading, `eyeHeightM`
// the eye's height above the road. `off`: the A/B's side without it this frame (no copy, no road pass either). `show` (lmu_corridor_show): what lies
// outside it tinted blue in the focus views instead, by this frame's depth (with `off`, nothing masked). The corridor
// follows the terrain (corridor_shader.h): its height above the road beneath each point (surfaces up to `roadSlopeDeg`
// from level are road), its centre across moved to the road's, at most `centreReachM`. With the mask on (not `off`, not
// `show`), the eye's colour and depth fill the focus view outside it, blended over `featherM` inside its edge, at the
// pass's first transparent draw (mvr_pass_corridor.h corridor_fill): the periphery composed in the game's own frame.
// Between frames.
void mvr_corridor(bool on, bool off, float halfM, float tallM, float startM, float farM, float eyeHeightM,
                  bool show = false, float roadSlopeDeg = 35, float centreReachM = 6, float featherM = 1);
// DLSS on the focus view over a band of its rows (simqvfr::DlssPass::focusBandTop) with the corridor on: `pct` of the
// view's height (0: off), placed over the corridor's rows as last read back with `padPct` of the height either side;
// the rows outside it take the eye's image. Between frames.
void mvr_corridor_band(int pct, int padPct);
// The player's own car kept in the focus views with the corridor: whatever lies nearer than `metres` (the cockpit,
// mirrors, displays, the bonnet), blended over the corridor's feather; 0: the car from the eye's image too. Between frames.
void mvr_corridor_car(float metres);
// The corridor's widening with distance: past its start its half width grows by tan(`degrees`) a metre ahead, so the road
// stays inside where it bends away from the head's line far ahead (0: a straight band). Between frames.
void mvr_corridor_spread(float degrees);
// Past a crest: what lies further on than the road seen beneath it may lie lower by `percent` of the distance between
// them (the steepest downhill grade taken), so the road and cars beyond a dip stay inside. Between frames.
void mvr_corridor_drop(float percent);
// The corridor edge's blend growing with distance: `percent` of a point's distance added to the near blend (featherM),
// so the far edge fades over a few degrees instead of a pixel or two. Between frames.
void mvr_corridor_feather_growth(float percent);
// Show Road focus area: what the corridor takes from the periphery tinted blue in the focus views (the fill's and, with
// DLSS, the composition's after it), everything else as ever. Between frames.
void mvr_corridor_coverage(bool show);
// R6b: a Draw with the VR UI panel's vertex shader outside the passes in a frame without focus finals (the menus): `fn`
// right before it (after = false) and right after it (true), the game's state bound; it may draw the panel again
// elsewhere with mvr_redraw_panel. Null: none.
using PanelFn = void (*)(ID3D11DeviceContext* context, bool after, unsigned vertexCount, unsigned startVertex);
void mvr_panel_draws(PanelFn fn);
// The source of the game's latest CopySubresourceRegion into `dst` in this frame or the one before, null if none: LMU's
// submit copies each eye's image into that eye's swapchain image that way, which names the eye images from the d3d11
// calls. Hooked with the focus post. Raw, but referenced by the copy record (the game may have released it): valid on
// the render thread until its next copies, so take a reference of your own right away.
ID3D11Resource* mvr_copy_source(ID3D11Resource* dst);
// Eye `eye`'s final as its pass's final blit last drew into it (raw), null if none yet.
ID3D11Texture2D* mvr_eye_final(int eye);
// From a PanelFn: the panel's draw again into `rtv`, a width x height image, with the game's viewport and scissors
// scaled from its bound target's size to that; its targets, viewports and scissors put back.
void mvr_redraw_panel(ID3D11DeviceContext* context, ID3D11RenderTargetView* rtv, unsigned width, unsigned height,
                      unsigned vertexCount, unsigned startVertex);
// Gate D: keep each focus region after its eye pass's resolve; true once eye `eye`'s is kept this frame (its pass drew
// the focus view), so pass 2/3 may skip the scene and have its resolve replaced (mvr_pass_begin's replaceResolve).
void mvr_keep_focus(bool on);
bool mvr_focus_ready(int eye);
// Every frame: a sampled frame's comparison; the counts, the hooks' CPU and each pass's GPU time every 900 frames.
void mvr_frame_end(unsigned long long frame);
bool mvr_gpu_frame_ms(double& ms);
// Before pass 0 (an A/B run): 0 for a frame with MVR, 1 for one with the four passes alone; GPU times kept apart.
void mvr_frame_mode(int mode);

// Tests: the single-pass stereo switch (NVAPI's by default) and where the comparison's images go.
using TwoViewsFn = int (*)(ID3D11DeviceContext*, bool);
void mvr_set_two_views(TwoViewsFn fn);
// Instancing instead of NVIDIA's single-pass stereo (the probe's backend at mvr_pass_install; tests set it), and whether
// it may take over when single-pass stereo is refused. True: the passes draw with instancing now.
void mvr_use_instanced(bool on, bool fallback = true);
bool mvr_instanced();
// A twin attached to a shader that had none (tests: the probe attaches them at creation, which the cache sees itself).
void mvr_twins_changed();
// The view clip (mvr_pass_view_clip.h; always on): an overlay drawn with its two viewports moved back by the DLSS jitter
// is scissored to each view's own rectangle, so neither paints the other's edge. Tests: false draws it unclipped (the
// control).
void mvr_test_view_clip(bool on);
// The CPU in the context hooks timed (TSC) and logged with the counts; off by default (it costs a little itself).
void mvr_time_hooks(bool on);
// The focus post (focus_post.h; [experiment] lmu_focus_replay): in passes 0-1 that drew their focus view, YEBIS's copy and
// composite run once more for it right after the eye's (the game's pixel shaders recognised at creation, mvr_probe.cpp;
// the draws seen through DrawIndexed after the pass's multisample resolve, the bound pixel shader read there). Before
// mvr_pass_install: DrawIndexed is hooked only with it on (turned on later, its functions are hooked as pass starts see
// them).
void mvr_focus_replay(bool on);
// The last ended frame's two eye passes each had every step the focus views are made at: the post-processing's start,
// the scene copy (or a stage's image), YEBIS's composite and the final blit (FSR: the eye's image bound), seen by
// their bindings on the eye's own post-processing, whether or not focus views were drawn. False: a try to draw them
// would fail (mvr_recovery.h). `mvr_shape_force_bad`: reported false whatever was seen (the recovery's test).
bool mvr_shape_ready();
// Eye `eye`'s pass of the last ended frame in words: "every step", or the first step not seen (the log).
const char* mvr_shape_missing(int eye);
// Tests: whether the probe knows a YEBIS copy and a final blit shader by checksum (1 yes, 0 no; -1: as the probe's
// counts say, the default). Unknown: found by their bindings.
void mvr_roles_known_for_tests(int copy, int blit);
void mvr_shape_force_bad(bool bad);
// lmu_mvr_no_checksums=1 (experiment): no YEBIS shader known by its checksum; the copy, composite and final blit by
// their bindings alone (the mod's own lookup, role_of_ps; the core's marking obeys the same key up to 2.0.1).
void mvr_no_checksums(bool on);
// Tests: RSGetViewports calls from this image taken as the game's (else ours: they see what is bound).
void mvr_test_reads_as_game(bool on);
// LMU's FSR is on (each eye's post-processing ends in FSR's compute upscale of the whole scene target into the eye's
// image, no final blit to draw the focus final with): the focus composite is put beside the eye in the scene's
// target right after YEBIS's composite, so FSR's own upscale carries it beside the eye into the eye's image, where
// the focus final is then taken from. `eye0`, `eye1`: the eyes' images (compared only; the bind of one after the
// composite is where FSR has written it), null while unknown.
void mvr_fsr(bool on, ID3D11Resource* eye0, ID3D11Resource* eye1);
// Whether FSR is on, seen at the d3d11 level, for a game build whose FSR setting can't be read: FSR's sharpening pass
// writes the eye's image from a compute shader (an unordered access view of it; the final blit draws it instead). On
// before mvr_pass_install: CSSetUnorderedAccessViews is hooked. mvr_fsr_written: an eye's image (mvr_fsr's) bound for
// compute writes since the last call (it starts again).
void mvr_fsr_watch(bool on);
bool mvr_fsr_written();
// The size of the scene target the last tracked pass began on (the game's main targets); false before the first.
bool mvr_scene_size(unsigned& width, unsigned& height);
// DLSS's camera on any game build (view_pair.h): the per-draw buffer's viewMatrix and viewProjMatrix read as car
// tracking reads its worldMatrix (its hooks, without its table when the cars are off). Before mvr_pass_install.
void mvr_view_track(bool on);
// The game's reads of its viewports (mvr_pass_binds.h rs_get_viewports), for an A/B ([experiment] lmu_viewport_reads):
// 1 every caller but Sim-QVFR given the game's own viewports while ours are bound (as since 1.2.1), 2 only the game's
// exe (YEBIS's own read), other DLLs the bound ones, 0 RSGetViewports not hooked. Before mvr_pass_install.
void mvr_viewport_reads(int mode);
// This frame's distinct (view, viewProj) pairs eye pass `pass` (0-1) has drawn so far, each 32 floats (view, then
// viewProj), up to `max`, and per pair its draws with an identity worldMatrix (the static world's; may be null); how
// many.
int mvr_view_pairs(int pass, float (*pairs)[32], unsigned* worldDraws, int max);
// The camera watch (dlss_inputs.cpp): since the last call, the pairs a full pass replaced with a later one (it keeps
// 16), those of them that held static-world draws and the most such draws one held, and the most pairs one pass kept
// in a frame (over 16: some were replaced). Reading clears them.
void mvr_view_pair_watch(unsigned long long& replaced, unsigned long long& replacedWorld, unsigned& replacedWorldMost,
                         unsigned& addedMost);
// Night car lighting's fallback camera: the pair this frame's pass drew the most recorded car parts with (used when the
// world's camera isn't found: mvr_pass_binds.h car_light_camera). False: none recorded with a pair yet.
bool mvr_car_view_pair(int pass, float (&view)[16], float (&viewProj)[16]);
// The VR UI panel's canvas (2560x1440 with one mip level, sampled trilinearly: docs/recon-lmu.md "run 8") is drawn
// about a fifth of its size into a periphery at 20% of native: minified without mips it aliases, and the HUD, menus and
// MFD shimmer as the panel moves on the pixel grid. On: the panel's doubled draws sample a copy of it with its mips
// (copied and its mips made once a frame, bound for those draws only).
void mvr_ui_mips(bool on);
// Frame generation's UI mask (layer/framegen_warp.h): each eye's VR UI panel drawn again into a mask of ours, the eye
// final's size and layout (R8_UNORM: 1 - coverage), so the warp keeps the real frame's pixels where the UI is (its
// panel takes the world's vectors behind it: the UI smeared). On: from the next panel draw.
void mvr_ui_mask(bool on);
// Eye `eye`'s UI mask if its panel was drawn this frame (before its frame end), else null. Render thread, at xrEndFrame.
ID3D11Texture2D* mvr_ui_mask_of(int eye);
// Texture sharpening under DLSS (MvrPassView::mipBias): the game's pixel shader binds are hooked (before the install;
// only when DLSS can run, as each bind then passes through this code) and, while a pass draws two views with a bias,
// the game's pixel shaders are swapped for their mip bias twins (mvr_probe.h kMvrMipBiasTwinGuid) with the focus
// viewport and the two biases in pixel shader constant buffer 13.
void mvr_mip_bias_hooks(bool on);
// Those hooks are installed (texture sharpening was on at launch and its buffer could be made).
bool mvr_mip_bias_ready();
// Other cars' motion vectors, stage 2 ([experiment] lmu_car_track=1, log only; car_motion.h): before the install. In the
// eye passes, each draw whose vertex shader reads a worldMatrix (mvr_probe.h kVsWorldMatrixGuid) has its matrix read as
// the game writes the per-draw buffer (Map, Unmap) and its key from the input assembler's buffers, and car_motion keeps
// it per car part. The log counts them (parts, matched to the frame before) and the hooks' CPU (lmu_mvr_timing=1).
void mvr_car_track(bool on);
// Car tracking's counts so far (car_motion.h).
CarMotionStats mvr_car_stats();
// Other cars' motion vectors, stage 3 ([experiment] lmu_car_vectors, with car tracking): before the install. In the eye
// passes the scene's binds get a slot target at render target 1 (R16_UINT, the scene target's size, cleared over the
// pass's views at its start), the game's pixel shaders their slot twins (mvr_probe.h kMvrSlotTwinGuid), each car part's
// draw with a frame before its slot (+1; 0 none) at t127, and the blend states twins that write target 1 unblended where
// the depth state writes depth (transparents leave it). Before DLSS reads the pass: each part's motion, inverse(this
// frame's world) x the frame before's, uploaded; DlssPass carries both. Level 1: the slots, DLSS as before; 2: DLSS's
// vectors take the parts' motion.
void mvr_car_slots(int level);
// The slots' gate images (logs\captures\lmu-car-slots-*.png, up to two frames' worth, each ~250 ms on the render
// thread): diagnostics runs only (lmu_car_vectors forced), never the player's option. Off by default.
void mvr_car_slot_images(bool on);
// The cars' motion this frame or not (an A/B of its cost, QvfrFrameRun::carAb; between frames): off, no tracking work,
// no slot target, no motion for DLSS; only the hooks' detours stay. On by default.
void mvr_car_active(bool on);
// Night car lighting ([quad] car_light; car_light.h): before the install, with the car slots (they say which pixels
// are cars'): the floodlights LMU hands each car part's draw are read as it writes them, and after each eye pass's
// scene the cars are relit (a lacquer highlight per floodlight, ambient occlusion, the game's flat light scaled) before
// DLSS and the post read it.
void mvr_car_light(bool on);
// Between frames: the player's settings (live); off pauses the pass and the light reads (the hooks stay in).
void mvr_car_light_frame(const simqvfr::CarLighting& settings);
// Its cost per frame, averaged over 90 frames (any thread): GPU and CPU ms. False: not installed, or no average yet.
bool mvr_car_light_costs(double& gpuMs, double& cpuMs);
// The automatic A/B's blocks (dev builds): the relight's costs from now on count to block `serial` (0: none); a past
// block's sums (false: not one of the last 32, or no pass).
void mvr_car_light_block(unsigned serial);
bool mvr_car_light_block_cost(unsigned serial, CarLightBlock& out);
// One eye off ([quad] eye_off; qvfr_frame.cpp): eye pass `eye` (0-1; -1 none) gets no DLSS (nor DLAA, nor the focus
// view's upscale: it draws none). Between frames.
void mvr_eye_off(int eye);
// The showcase's Stock (quad/showcase.h; qvfr_frame.cpp): no DLSS on either eye pass (its pass view, kept from the last
// frame with focus views, is not this frame's size), so no jitter the frame after. Between frames.
void mvr_stock(bool on);
// Tests: the scene's target as the tracker would learn it (MSAA off; null forgets it), and the slot target (null
// before its first bind).
void mvr_test_scene_target(ID3D11Resource* scene);
ID3D11Texture2D* mvr_car_slot_texture();
// Eye `eye`'s focus image from the focus post (RGBA16F, as the eye's composite) and the composites into it so far
// (null, 0: none yet).
ID3D11Texture2D* mvr_focus_image(int eye, unsigned long long& composites);
// R3: true when this frame's eye `eye` pass put its focus view's final into the eye's final target, beside the eye
// (the game's final blit replayed, its overlays doubled into it): that region of the target.
bool mvr_focus_final(int eye, unsigned& x, unsigned& y, unsigned& width, unsigned& height);

// The measures (engine/image_compare.h, where they moved from here unchanged).
using MvrComparison = simqvfr::ImageComparison;
// a and b: RGBA16F as halves, w x h each; b searched +-range pixels for the best alignment (on every 4th pixel).
MvrComparison mvr_compare(const std::vector<uint16_t>& a, const std::vector<uint16_t>& b, unsigned w, unsigned h,
                          int range = 4);
// The same for two gamma-encoded 8-bit BGRA images (as d3d11_read_bgra8 gives them; luminance after sRGB decoding).
MvrComparison mvr_compare_bgra8(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, unsigned w, unsigned h,
                                int range = 4);

struct MvrPassStats {
    uint64_t twinBinds = 0, plainBinds = 0, toggles = 0, viewportRewrites = 0, scissorRewrites = 0, stereoErrors = 0;
    uint64_t passesWithFocus = 0, samples = 0, resolves = 0, keptRegions = 0, replacedResolves = 0;
    uint64_t singleSamplePosts = 0;          // MSAA off: passes whose post-processing began at YEBIS's copy
    uint64_t singleSampleStagePosts = 0;     // of those: at a stage's draw reading the scene, before YEBIS
    uint64_t lookups = 0, lookupMisses = 0;  // twin lookups, and those not answered by the cache (GetPrivateData)
    uint64_t contextEntries = 0;             // the context's entries hooked (DrawIndexed's with the focus post only)
    uint64_t contextFunctions = 0;           // the context's functions hooked (every one its entries were seen holding)
    uint64_t gameViewportReads = 0;          // the game's RSGetViewports answered with its own while ours were bound
    uint64_t otherViewportReads = 0;         // the same calls from another DLL than the game's exe (NGX's, a tool's)
    uint64_t extraResolves = 0;              // multisample resolves after a pass's post began (passed on, not a new post)
    uint64_t resolveFunctions = 0;           // of those, ResolveSubresource's
    uint64_t focusCopies = 0, focusComposites = 0, focusFailures = 0;  // the focus post's steps (mvr_focus_replay)
    // Passes whose copy ran but no composite we know followed, and draws into the resolve's target after the copy with
    // another pixel shader (the log names them).
    uint64_t focusNoComposite = 0, focusUnknownComposites = 0;
    uint64_t focusCompositesByBindings = 0;  // of the composites, those not of a known checksum (another variant)
    // A stage between the resolve and YEBIS (a draw making a resolve-sized image YEBIS's copy then starts from, seen with
    // reflections high): focus copies from that image (its draw covered the focus view), and from the
    // resolve instead (it didn't, or its draw wasn't seen).
    uint64_t focusStageCopies = 0, focusStageResolves = 0;
    // R3: the focus view's final blits beside the eye; overlay draws doubled into it in the passes (the driver tags)
    // and after them (the VR UI).
    uint64_t focusBlits = 0, overlayDraws = 0, overlaysOutside = 0;
    uint64_t focusCopiesByBindings = 0, focusBlitsByBindings = 0;  // found without a checksum (a game update)
    uint64_t shapeFrames = 0;  // frames whose two eye passes had every step (mvr_shape_ready)
    // Eye passes whose shape wasn't looked at draw by draw: they drew focus views after a frame with both (their
    // final made stands for every step: observe_post_draw's checks only matter in the frames the recovery reads them).
    uint64_t shapeSkippedPasses = 0;
    uint64_t roleLookups = 0, roleLookupMisses = 0;  // pixel shaders' YEBIS roles looked up, and those not cached
    uint64_t rolesByBind = 0;  // of them, by the game's bind inside a pass (no runtime call; marked_role)
    uint64_t fsrPlaced = 0, fsrFinals = 0;  // FSR: focus composites put beside the eye for its upscale; finals found
    uint64_t uiMipFrames = 0;  // frames whose VR UI canvas was copied with mips for the panel (mvr_ui_mips)
    uint64_t uiMaskDraws = 0;  // the VR UI panel's draws drawn again into frame generation's UI mask (mvr_ui_mask)
    // R6: the lens mask's draws (by its vertex shader), those with two views, those dropped while stale; the VR UI panel's
    // draws replayed for the menus (mvr_redraw_panel).
    uint64_t maskDraws = 0, maskDrawsTwo = 0, maskDropped = 0, panelReplays = 0;
    uint64_t maskAbDropped = 0;  // dropped on lmu_mask_ab's side without the mask
    // The focus mask (mvr_focus_mask): eye passes it was drawn in; its command list recorded (again); passes it was left
    // out of for the A/B, for a depth test it doesn't know, or for a shape with nothing to mask at that size.
    uint64_t focusMaskDraws = 0, focusMaskRecords = 0, focusMaskAbSkipped = 0, focusMaskOtherTest = 0, focusMaskEmpty = 0;
    // The focus corridor's measurement (mvr_corridor): masks drawn, copies of the eye's depth, passes left out for the
    // A/B, passes without what it needs (no copy yet, no depth terms, an unknown depth test), with a level up.
    uint64_t corridorDraws = 0, corridorCopies = 0, corridorAbSkipped = 0, corridorNoInput = 0, corridorLevelUp = 0,
             corridorTints = 0, corridorGrounds = 0, corridorFills = 0, corridorFillRefused = 0;
    // Instancing: the game's draws made with twice their instances; those with a per-instance layout's twin bound around
    // them; DrawAuto and indirect draws drawn into the eye alone (no instance count to double); draws into the eye
    // alone for their input layout (per-instance data without its twin, or a layout the probe didn't see made).
    uint64_t doubledDraws = 0, layoutSwaps = 0, eyeOnlyDraws = 0, layoutEyeOnly = 0;
    uint64_t instancedTakeovers = 0;  // single-pass stereo refused and instancing took over (once a session)
    // Texture sharpening: passes with a mip bias; pixel shader binds of a twin, of a game shader with none while it
    // was wanted, and the twin lookups (and those not cached).
    uint64_t biasPasses = 0, psTwinBinds = 0, psNoTwin = 0, psLookups = 0, psLookupMisses = 0;
    uint64_t biasCbLost = 0;  // checks that found the bias buffer unbound by the game while a twin was in use (rebound)
    // Car tracking: matrices read at the per-draw buffer's Unmap; the per-draw buffer learned (again); scene draws
    // with a worldMatrix before any matrix was read; and those whose shader reads it at another offset (left out);
    // tracked draws from a dynamic vertex buffer (the game's ring: keyed without their base vertex and offset).
    uint64_t carMatrixReads = 0, carBufferLearned = 0, carNoMatrix = 0, carOtherOffset = 0, carDynamicVb = 0;
    uint64_t carVbAsked = 0;  // vertex buffers' usage asked of D3D (once a frame per buffer)
    // The per-draw buffer's writes made through our copy (read there, then copied to the driver's memory at the Unmap).
    uint64_t carShadowWrites = 0;
    // Car slots: passes with the slot target bound, its binds, slot views bound, slot twin binds, binds of shaders
    // without one while it was bound, blend twins made, motion uploads and the slots in them, gate images saved.
    uint64_t slotPasses = 0, slotBinds = 0, slotViews = 0, slotTwinBinds = 0, slotNoTwin = 0, blendTwins = 0;
    uint64_t motionUploads = 0, motionSlots = 0, slotImages = 0;
    // DLSS's depth before the transparents (mvr_glass_depth): eye passes with a copy, copies, blended draws writing the
    // scene's depth, copies refused (the module not ready) or past kGlassCopies, the pass's draws before its first copy
    // (summed), unblended depth-writing draws after a pass's last copy (their depth isn't in what DLSS reads), and the
    // passes' draws (summed).
    uint64_t glassPasses = 0, glassCopies = 0, glassBlendedWriters = 0, glassRefused = 0, glassCapped = 0;
    // Night car lighting's own depth before the transparents (mvr_pass_glass.h light_depth_copy): copies taken, refused
    // (no texture), and relit passes that read one (the rest the depth as the pass ends it).
    uint64_t lightDepthCopies = 0, lightDepthRefused = 0, lightDepthRead = 0;
    uint64_t glassFirstAt = 0, glassOpaqueAfter = 0, glassPassDraws = 0;
    // The game's command lists executed on the immediate context (LMU's sun shadows: worker-recorded, replayed in pass
    // 0's Pre Render): inside a pass, with the two views on as they began, outside the passes; the hooked calls d3d11
    // made while executing them (a runtime that replays a list through the context's own functions).
    uint64_t listsInPass = 0, listsTwoViews = 0, listsOutside = 0, callsInLists = 0;
    // The view clip (mvr_pass_view_clip.h): overlay draws with their viewports moved by the jitter scissored to each
    // view's own rectangle; rasterizer twins (the scissor on) made; draws left unclipped (a twin couldn't be made).
    uint64_t clippedDraws = 0, clipTwins = 0, clipFailed = 0;
};
MvrPassStats mvr_pass_stats();
// Single-pass stereo was refused at a draw and instancing couldn't take over (off for the session since): no focus
// views from the eye passes.
bool mvr_broken();

// R4b (docs/recon-lmu.md "R4 plan"): the eye passes as the d3d11 calls show them, without the game's scene render hook.
// A pass begins at the first bind of a multisample render target with a depth target after the frame's start or the
// previous pass's end; it ends at the first bind of another render target after its final blit (the focus post's,
// mvr_focus_final), at the next pass's scene, or at the frame end. Observe only: each frame's tracked passes compared
// with the game's (mvr_pass_begin / mvr_pass_end), by the draws between their bounds; passes found in frames without the
// game's (menus) counted. Needs the focus post (the draws hooked).
void mvr_track_passes(bool on);
// Diagnostics, [experiment] lmu_pass_trace=1 (log only): with the tracker driving the passes, every frame's render
// target binds, resolves and YEBIS draws are recorded and a frame is logged whenever its shape is new this launch, with
// the game's graphics settings as its own files hold them. 0: off.
void mvr_pass_trace(int level);
// Diagnostics, [experiment] lmu_post_census=1 (log only; docs/recon-lmu.md "Zero writes"): every draw of tracked pass 0
// after its resolve (the post-processing, the final blit, the overlays) logged with its shaders, targets, the game's
// viewport and scissor, inputs, first vertices and the first constants of each bound buffer; every 900 frames and at the
// first pass 0 at a new eye size (a live resolution change). Reads buffers back: a stall on those frames. 0: off.
// 2: also each bound buffer's whole range saved (logs\census) for the first 4 censuses at a new size. 3: the whole pass
// from its start instead, one line a draw, every constant buffer (slots 0-13) saved once per distinct content; only at
// the first 4 new sizes (each such frame stalls for a while).
void mvr_post_census(int level);
// The live resolution with no write into the game (docs/recon-lmu.md "Census run 3"; the game renders at its own size). For the next eye passes (0-1), until their post begins: every viewport and scissor of the game's render
// size (0,0 fullW x fullH) cut to the eye's (0,0 eyeW x eyeH), at the game's call and as the pass begins; a full-size R32
// target's (the post's depth copy) left. Off, or eye = full: nothing cut.
void mvr_size_cut(bool on, unsigned fullW, unsigned fullH, unsigned eyeW, unsigned eyeH);
struct MvrSizeCutStats {
    unsigned long long viewports = 0, scissors = 0, left = 0;  // since the install
};
MvrSizeCutStats mvr_size_cut_stats();
// R4b-2: the tracker drives the passes: `begin(p)` at a tracked pass's begin (before its draws), `end(p)` at its end, on
// the render thread inside the context's hooks; their work calls mvr_pass_begin / mvr_pass_end as the game's scene
// render hook did. Null: observe only.
using TrackFn = void (*)(int pass);
void mvr_track_drive(TrackFn begin, TrackFn end);
struct MvrTrackStats {
    uint64_t frames = 0, matched = 0, countDiffers = 0, beganBefore = 0, endedAfter = 0, passesCompared = 0;
    uint64_t lastFrameDraws = 0;  // the game's draws in the frame last ended (a scene frame has thousands, a menu few)
    uint64_t startGapSum = 0, startGapMax = 0, endGapSum = 0, endGapMax = 0;  // draws of the game's pass left out
    uint64_t framesWithoutGame = 0, passesWithoutGame = 0;                    // false finds (menus)
    uint64_t singleSamplePasses = 0;  // passes begun on the learned single-sample scene target (MSAA off)
    uint64_t sceneRelearned = 0;      // that target learned again (the game made its targets anew)
    // Textures YEBIS's copy read outside the passes that were too small to be the scene's target (not learned).
    uint64_t sceneCandidatesRefused = 0;
    uint64_t sceneAtComposite = 0;    // that target learned from YEBIS's composite (its copy read a stage's image)
    uint64_t singleSampleBlits = 0;   // those passes' final blits seen (their end), with the focus post or without
    uint64_t blitsBeforePost = 0;     // blits reading the scene's target before a pass's post began (not taken)
    uint64_t fsrEnds = 0;             // FSR, MSAA off: passes ended at their eye image without our focus step
    uint64_t passesWithoutPost = 0;   // single-sample passes that ended before reaching YEBIS's copy
    uint64_t sceneRebinds = 0;  // a pass's own multisample scene bound again after its resolve, before YEBIS: kept in it
};
MvrTrackStats mvr_track_stats();
// MSAA off: the tracker has learned the scene's single-sample target (from YEBIS's copy) and seen no multisample scene
// since. Then the post-processing begins at YEBIS's copy (no resolve), and the four passes aren't fallen back to (they
// would hook the game's code), whatever happens to the passes.
bool mvr_single_sample_passes();

}  // namespace lmu
