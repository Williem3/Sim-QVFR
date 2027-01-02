// The D3D12 multi-view service (a game-agnostic core service, a mod's opt-in: SqvfrHost::d3d12_multiview; off unless
// a mod starts it): a game's own single-pass stereo draws (one draw, both eyes: SV_InstanceID & 1 to
// SV_ViewportArrayIndex, two viewports side by side) also draw the two focus views, from the game's own draws, with no
// replay. What it does, all at the D3D12 API:
//  - the room: each 2D render or depth texture of the eye atlas's size (both eyes side by side) is made with a second
//    array slice. The game's views of it (TEXTURE2D) address slice 0 as before (checked on WARP and an RTX 5070 Ti:
//    Sample, Load and UAV writes); the focus views are drawn into slice 1. Its size is unchanged, so every read by
//    normalised coordinates stays right. ID3D12Resource::GetDesc answers one slice (the object's vtable copy).
//  - root signatures: every one the game makes gets one more parameter, a root CBV at b<reg> space<space> (all stages),
//    when its 64-DWORD budget has room (else it stays as made and its pipelines get no twin).
//  - twins: a graphics pipeline whose vertex shader is a stereo one gets a twin (VS: dxil_rewrite kStereoToQuad with
//    arrayIndex, instance doubling; its PS: kPixelFocusToEye; its input layout's per-instance step rates doubled), made
//    on our worker thread, cached on disk by the shaders' hashes. Until it is ready the game's own pipeline draws
//    (stereo only). The game's pipelines and its pipeline library are left as they are (twins never go through it).
//  - command lists: our CBV after each root signature; a stereo pass's two viewports and scissors become four; its
//    render targets and depth are bound through views of both slices; a clear of one clears slice 1 too; a draw under
//    a twin in such a pass (every target a room) is one draw of the twin with InstanceCount x2 (focus = instance bit
//    0: the eyes in slice 0, the focus views in slice 1), StartInstanceLocation as given; an ExecuteIndirect under a
//    twin runs from our copy of its arguments (a compute pass of ours, each InstanceCount x2, the count buffer as is);
//    a draw left as the game made it is counted by why; a list doubles every stereo draw or none (all or none,
//    DoublingMode: the eyes from one pipeline set, decided at xrEndFrame); a CopyResource between a room texture and
//    another becomes a copy of slice 0.
//  - debug compose: the first render target of a twinned pass, slice 1's focus views, copied when the game moves it
//    out of the render target state, tonemapped into an image of ours (the focus image a mod hands the compositor).
//  - F1b stage 1, post (Options::stages kStagePost, a mod's opt-in): a full-screen draw outside a stereo pass or a
//    dispatch over the atlas whose outputs are all room textures and whose room reads go through small tables is made
//    again on slice 1, cut to the focus views: its tables remade in a tail of the game's heap with slice-1 views (every
//    CBV/SRV/UAV view and descriptor copy recorded), veils (the atlas at 1 / 2^k) resampled per focus box first. The
//    focus image is then slice 1 of the game's final room output. That chain is Options::postChain's (off by default:
//    only the final pass is made again, fed from the stereo-drawn scene colour's slice 1).
//    Its heap-tail slots are freed by our fence on the queue the game submits on; a pass that should be doubled kept
//    single for a passing reason holds the focus image (the eyes alone) until a whole frame; a slice probe on sample
//    frames checks a doubled dispatch leaves slice 0 alone (else stage 1 off); NVIDIA adapters only until proven.
//  - F1b stage 2, per eye (kStagePerEye): a draw outside a stereo pass into room targets over exactly one eye
//    (transparents, particles, mirrors) is made again into that eye's focus view by a per-eye twin (VS kPerEyeToPair,
//    focus from the flag; its PS kPixelFocusToEye from viewport 1), with the eye's own constants (ring: 4 a frame);
//    never a draw whose shaders (or root signature) write a UAV.
// Logs: one "d3d12 multiview:" line per decision (a root signature appended or refused, a room texture made, a twin made
// or refused with its reason, the first doubled draw, ...) and a summary each second while it runs.
#pragma once

// (the tests) focus_aa's "ours in, ours out" deferred path, its exposure copy and the told jitter are in this core.
#define SIMQVFR_MV12_FOCUS_AA_OURS 1
#define SIMQVFR_MV12_CAMERA_MOTION 1  // (the tests) camera_motion_counts and the packing pass

#include <d3d12.h>

#include <cstdint>
#include <string>
#include <vector>

#include "d3d12_multiview_live_consts.h"
#include "d3d12_multiview_logic.h"
#include "dxil_rewrite.h"

namespace simqvfr::mv12 {

struct Options {
    uint32_t eyeW = 0,
             eyeH = 0;  // one eye of the game's atlas (2 x eyeW by eyeH); 0, 0: the size offered (texture_widen)
    uint32_t space = 999, reg = 0;
    bool debugImage = false;  // the debug compose's copies and image
    std::wstring cacheDir;    // the twins' disk cache; empty: <log folder>\dxil-cache
    // A/B switches for a headset run (both on by default): the focus pass's second draw; the room bound (both-slice
    // views and the four viewports). Off, the rest runs (rooms, root signatures, twins) so one run tells them apart.
    bool secondDraw = true;
    bool bind = true;
    bool census = false;  // each second, the stereo passes' draws without a twin by pipeline (name, reason, instances)
    // Bisect switches (both on by default): off, the service touches nothing of that kind. rooms: no second slices (no
    // GetDesc narrowing, no view conversion, nothing bound); root: no root signature appended (so no twins).
    bool rooms = true;
    bool root = true;
    // Twins made from the game's pipeline creations on (disk-cache hits first), on `twinThreads` threads of ours below
    // normal priority; false: from its first frame on, one thread (as before 2026-12-15).
    bool twinsEarly = true;
    uint32_t twinThreads = 3;
    // F1b's stages (kStagePost, kStagePerEye, kStageDlss; d3d12_multiview_logic.h), each a mod's opt-in: none, F1a.
    uint32_t stages = 0;
    // Safe validation ([experiment] ace_multiview_validate, on by default): each copy, resolve, view and barrier of
    // ours checked against the resource's real desc first; one that is past it is refused (not issued), logged once a
    // site. ringByFrames ([experiment] ace_multiview_ring_by_frames): our heap-tail slots freed by frames counted
    // (kRingFrames after their submission) instead of a fence of ours signalled on the game's queues.
    bool validate = true;
    bool ringByFrames = false;
    // Bisect switches for what F1b added ([experiment] ace_multiview_*, each on by default but roomsExtra; 0 takes it
    // out):
    // heapTail (the game's shader-visible heap grown with our tail; off, post finds no tail and stays single),
    // heapGetDesc (that heap's GetDesc narrowed through a vtable copy; off, it answers the grown size), executeHook
    // (ExecuteCommandLists hooked; off, slots stamped by frames as they are taken: ringByFrames implied; it frees the
    // argument ring's blocks too), roomsExtra (1: rooms for UAV and plain atlas textures too; off by default, render
    // targets and depth only), sliceCopies (the game's copies
    // between room textures made for slice 1 too).
    bool heapTail = true;
    bool heapGetDesc = true;
    bool executeHook = true;
    bool roomsExtra = false;  // (instance doubling draws only into render targets and depth: those rooms suffice)
    // The focus views' temporal AA (focus_aa, [experiment] focus_aa: off unless 1; it turns the upscaler inputs'
    // tracing of stage 3 on): a box move over focus_aa_jump_percent of the focus view's size resets FSR's history.
    bool focusAa = false;
    uint32_t focusAaJumpPercent = 25;
    // The mod's SqvfrD3D12MultiViewStart::focusAa (kFocusAa*): kFocusAaAuto, the core calls focus_aa itself where the
    // game copies its upscaler's output back into a room texture; focus_aa_jitter_log=1: the projections' rows and the
    // jitter derived logged for the first 300 frames.
    int32_t focusAaFlags = 0;
    float focusAaMotionScale[2] = {1, 1};  // the mod's: the game's vectors times this are eye render pixels
    bool focusAaJitterLog = false;
    bool sliceCopies = true;
    // The video memory guard ([experiment] ace_multiview_vram_guard_percent, 0 off): our optional buffers (the slice
    // probe, focus culling's, frame generation's inputs) are made only while the process's usage plus them stays under
    // this share of its budget (vramGuardRooms: the rest too); over the OS's budget itself for 0.5 s sheds: nothing new
    // of the optional ones, focus culling's buffers let go, the focus views kept, until the usage is under 97% of the
    // budget for 10 s (VramGuard; a third shed in a minute holds 30 s more). Past the guard alone never sheds.
    uint32_t vramGuardPercent = 85;
    // [experiment] ace_multiview_vram_guard_rooms (0 by default): 0, the guard leaves out only our optional buffers
    // (the slice probe, focus culling's, frame generation's inputs); a room's second slice and the textures a focus
    // view needs are made past it (logged), since one left out loses the focus views for that texture's life. 1: as
    // before, but for the focus image and its copy, made past it either way (left out, the focus area is lost or
    // frozen).
    bool vramGuardRooms = false;
    // The check ([experiment] ace_multiview_check, off by default): at each focus image phase change and every 5 s, a
    // small readback of the focus image and the eye over the box edge (and the tonemap input's slices), logged; the
    // focus image held while their luma disagrees for 3 checks in a row.
    bool check = false;
    // The post chain ([experiment] ace_multiview_post_chain, off by default): every post pass made again on slice 1
    // (stage 1 as it was) and the final pass fed from that chain. Off: only the final pass is made again, its colour
    // room inputs read from a copy of the stereo-drawn scene colour's slice 1 (resolved when multisampled), taken as the
    // stereo passes into it end; the passes between are skipped for the focus views.
    bool postChain = false;
    // MSAA with the chain off ([experiment] ace_multiview_msaa_focus): 2 (default) the game's own MSAA resolve made
    // again for the focus views when it is one by structure (dxil::msaa_resolve_shape), else our box resolve; 1 the box
    // resolve; 0 the focus views off while the game's resolve feeds the final pass (as before).
    int msaaFocus = 2;
    // Focus screen masks (a mod's opt-in, SqvfrD3D12MultiViewStart::screenMasks, with the player's [experiment]
    // focus_screen_masks, on unless 0): a screen-space mask's producer (a per-eye full-screen pass rebuilding positions
    // from depth, dxil::producer_shape) made again per eye into its focus view with its eye-atlas reads in slice 1, and
    // the focus twins' reads of a mask through its bindless index (dxil screenMasks) pointed at that slice 1 through a
    // table of ours (a root table appended to every root signature, kFrames x 8 slots at the end of a heap tail, only past
    // the post stage's share of it).
    // Needs stages post (the heap tail) and per eye (the producer's draw).
    bool screenMasks = false;
    // The GPU profile ([experiment] mv12_gpu_profile=1, off by default; d3d12_gpu_profile.h): timestamps around our work
    // and the game's lists, the A/B phases (each list latches one at its reset), pipeline statistics on request.
    // [experiment] mv12_aa_trace=1 (a diagnostic, off by default): each pass kept single that reads three or more
    // textures and writes a texture of the eye's or the atlas's size, said once per pipeline with its bindings (the
    // inputs of an upscaler the core has no call of, such as a game's FSR): "focus aa: trace:".
    bool aaTrace = false;
    bool gpuProfile = false;
    bool gpuProfileStats = false;
    bool gpuProfileSplitPhases = false;  // (mv12_gpu_profile_split_phases=1: P4, P5 in the cycle)
    bool gpuProfileMaskPhase = false;  // (mv12_gpu_profile_mask_phase=1: P6, the focus screen masks off, in the cycle)
    uint32_t gpuProfileSettleS = 3;    // (mv12_gpu_profile_settle_s: a phase's first seconds not measured)
    // Batched ExecuteIndirect argument copies ([experiment] ace_multiview_ei_batch, on unless 0): one dispatch of ours
    // copies the arguments of a run of doubled ExecuteIndirects (the same buffers, nothing written to them between);
    // off, one dispatch and its barriers before each (as before).
    bool eiBatch = true;
    uint32_t gpuProfileStartS = 60, gpuProfilePhaseS = 20, gpuProfileCycles = 2;
    // Focus culling ([experiment] ace_multiview_focus_cull, 1 unless 0; d3d12_focus_cull_logic.h): 1, the game's
    // GPU instance culling found by its shader's reflection is run again after each of its dispatches with its
    // frustums remapped to the focus boxes (a margin wider: ace_multiview_focus_cull_margin_percent, 115), into
    // buffers of ours (compute only: the draws don't read them yet). ace_multiview_focus_cull_proof: 1 the frustums
    // left as the game's (our commands must equal the game's byte for byte), 2 a check that ours never hold more
    // instances; each a sampled readback with its line.
    uint32_t focusCull = 0, focusCullProof = 0, focusCullMarginPercent = 115;
    // ace_multiview_focus_cull_trace (a diagnostic, 0 off): one frame, this many frames after the first culling setup,
    // logged in submission order (each list's barriers, copies, dispatches and first focus draws on the followed
    // buffers).
    uint32_t focusCullTrace = 0;
    // ace_multiview_mask_writers (a diagnostic, off unless 1): a resolved mask slot's texture written by anything but
    // its producer (a draw into it, a dispatch's UAV, a copy, a resolve or a clear) named once per writer, capped.
    bool maskWriters = false;
    // Texture detail per view (a mod's opt-in, SqvfrD3D12MultiViewStart::peripheryMip; [experiment]
    // ace_multiview_periphery_mip=0 takes it out): every stereo twin's pixel shader adds a per-view mip bias to its
    // implicit-LOD samples (dxil Options::mipBias; row 6.y the eyes', 6.z the focus views'), and a split list draws its
    // eyes by the focus-flag twin too (flag 0), so the eyes get the bias in either mode. The bias itself is live
    // (set_periphery_mip, through the constants): 0 draws as the game.
    bool peripheryMip = false;
    // A quarter-width stereo pair widened to its target's halves (a mod's opt-in, SqvfrD3D12MultiViewStart::
    // widenQuarterStereo; live off with set_rain_switches(false, ...)).
    bool widenQuarterStereo = false;
    // Frame generation's inputs (a mod's opt-in, SqvfrD3D12MultiViewStart::framegen): the eyes' vectors, depth and
    // reactive mask copied at the game's upscaler call (focus_aa_after_upscaler), the focus views' from focus_aa's
    // deferred list, each into a ring of 3 of ours, handed over by framegen_view.
    bool framegen = false;
    // [experiment] mv12_framegen_vector_check (a diagnostic, off unless 1): every 5 s a patch of an eye's vectors and of
    // its focus view's at the box's centre read back and compared (the line says PASS or CHECK).
    bool framegenVectorCheck = false;
    // Focus textures ([experiment] ace_multiview_focus_textures, 0 by default): 1, when the asked focus size doesn't fit
    // slice 1 (the eye), each room of the eye atlas gets a one-slice texture of the focus views' own size (2 focusW x
    // focusH) beside it, every stereo draw split (the eyes into the room as bound, the focus views into these), the
    // focus views drawn at the asked size (8192 a view at most). A size that fits stays in slice 1 (nothing made); 0:
    // slice 1 always, as before. Made past the memory guard (logged, SQVFR_MV12_FOCUS_TEXTURES_PAST_GUARD); a creation
    // that fails falls back to slice 1's capped size (SQVFR_MV12_FOCUS_TEXTURES_FAILED). MSAA rooms: slice 1 for now.
    bool focusTextures = false;
    // Live eyes ([experiment] ace_multiview_live_eyes, with the mod's SqvfrD3D12MultiViewStart::liveEyes): the eyes
    // drawn into a smaller region of the launch-size targets (set_eye_region; d3d12_multiview_live_eyes.h). Off: as
    // before, byte for byte.
    bool liveEyes = false;
    // Live eyes' mirror fix (SqvfrD3D12MultiViewStart::liveMirror, the mod's opt-in): while the eyes are live, the
    // game's whole copy of a submitted swapchain image into a texture of its size replaced by the live region
    // stretched over the whole (live_mirror.cpp). Off: the game's copies as it made them.
    bool liveMirror = false;
    // [experiment] multiview_focus_mask (SqvfrD3D12MultiViewStart::focusMask, the mod's opt-in, and the key): the
    // focus views' corners the compositor never shows at the near depth after the game's focus depth clear, focus AA's
    // copies filled there before an upscaler reads them (focus_corners.cpp). Off: the whole box drawn, as before.
    bool focusMask = false;
};

// xrCreateInstance, before the game makes its device: the hooks (through a device of our own: the vtables are the
// runtime's, shared by the game's). False with the reason logged (no D3D12, a hook refused).
bool early(const Options& options);
// xrCreateSession: the game's device and the queue that presents. Twins are bound and focus passes drawn only after
// a session started (false: none for the process, logged).
bool session(ID3D12Device* device, ID3D12CommandQueue* queue);
// Each frame (xrEndFrame): the focus views' geometry for the frames recorded from now on (a geometry that isn't
// usable, a box of 0 or a size that isn't finite, is ignored and logged).
void frame(const Geometry& geometry);
// The same from the box and the density: the eye size the service started with, the focus size within the room.
// offAxis: the centres are off each eye's forward axis (the compositor's way), placed with eye_tangents' FOV.
void frame_from(Geometry geometry, double scale, double scaleY, bool offAxis = false);
// Each eye's FOV tangents (left, right, up, down) as the core located the game's views (the compositor's FOV): where an
// off-axis centre sits in the eye's NDC.
void eye_tangents(const float (&tan)[2][4]);
// The geometry the image debug_image last answered was drawn with (the focus passes' frame, not the latest).
bool debug_geometry(Geometry& out);
// Live eyes (Options::liveEyes): the share of each launch eye the eyes are drawn into from now on, each way (1: the
// launch size); taken once it has stood for 30 frames, at a frame's start (frame). True: taken for the settle, false:
// the launch size holds (logged once with the reason: the key, the opt-in, frame generation). `modHold`: the mod's own
// reason to hold (it logs that), the launch size meanwhile.
bool set_eye_region(double shareX, double shareY, bool modHold = false);
// The region the frame of the image debug_image last answered was drawn with: the share of each launch eye, from its
// top left. False (1, 1): the launch size.
bool drawn_eye_region(float& fx, float& fy);
// Live eyes now (the headset menu, the launcher's note): offered (Options::liveEyes: the key and the mod's opt-in), seen
// (a frame took it), the hold the last frame took (a LiveHold as int, 0 none: d3d12_multiview_live_eyes.h), the share
// asked, the launch eye size and the eyes' size as drawn.
struct LiveEyesState {
    bool offered = false, seen = false;
    int hold = 0;
    float askedX = 1, askedY = 1;
    uint32_t launchW = 0, launchH = 0, liveW = 0, liveH = 0;
    // (hold kPass) the pass's cause holds still: not tried again at the next share, only once the eye atlas's rooms,
    // the game's AA or post path or the rules change (a graphics setting); false: tried again at the next share
    bool still = false;
};
LiveEyesState live_eyes_state();
// The tests': the settle in frames (30 by default), and the counters (passes scaled, outside clears made).
void live_eyes_settle(uint32_t frames);
void live_eyes_for_tests(bool on);  // (Options::liveEyes switched after early: the tests' own A/B)
void live_eyes_counts(uint64_t& scaled, uint64_t& cleared);
// The region the game's work recorded on `list` is drawn with (latched at the list's first live use, the frame its
// focus draws take): the launch eye size and the live size (0, 0: the launch size). False: not known (no geometry yet,
// or live eyes off). The game's upscaler evaluation on that list is told by it (its jitter in the region's pixels).
bool list_eye_region(void* list, uint32_t& launchW, uint32_t& launchH, uint32_t& w, uint32_t& h);
// The mod's scope around the game's own upscaler call on `list` (SqvfrD3D12MultiView::live_upscaler_scope): its
// dispatches with no rule are let through while live (a room write still holds). False: live eyes off, no list, or a
// close without an open.
bool live_upscaler_scope(void* list, bool open);
// The mod's upscaler knowingly waits for eye `eye`'s feature (why 1-4, HandWait): a focus-texture set's wait for its
// first hand-back doesn't count this frame (bounded at kHandAllowMs).
void focus_upscale_wait(int eye, int why);
// (the tests' control) the mod's waits not allowed for: the hand-back clock as before.
void focus_upscale_wait_off_for_tests(bool off);
// The mod says the game's upscaler changed (its DLSS to its FSR, or back): both focus views' histories reset and the
// "no FSR once the mod's upscaler worked" rule starts over (logged).
void focus_aa_restart();
// (the tests) the mod's upscaler worked on focus view `eye` (no FSR in its place while it is asked), and its history.
bool focus_aa_mod_worked_for_tests(int eye, bool& history);
// (the tests) the control: copies between a room and a texture of one of its eyes left as the game gave them; and the
// counts of those moved and of eye textures cleared outside the region.
void live_eye_copy_old_for_tests(bool on);
void live_eye_counts(uint64_t& moved, uint64_t& cleared);
// (the tests) live eyes' arming (set_eye_region's first live request the mod doesn't hold), and the work it gates:
// lists that latched a region, ExecuteIndirects whose signature was looked up.
void live_arm_for_tests(bool on);
void live_work_counts(uint64_t& latches, uint64_t& indirectLooks);
// (the tests' controls) the region decided before comp_frame (last frame's set), and the focus quality's too-small
// share no longer making the set the live region wants; a refusal of the set in use, as a reader's.
void live_order_old_for_tests(bool on);
void focus_too_small_old_for_tests(bool on);
void focus_textures_refuse_for_tests(const char* why);
// Live eyes' constants (d3d12_multiview_live_consts.h): the mod's rules (replacing any before); the rules taken (each
// one refused is logged with its reason).
int32_t set_live_constants(const std::vector<LiveRule>& rules);
// The tests': patches recorded (GPU copies), eye calls given patched arguments; the control (the focus twins given
// the patched copy too).
void live_consts_counts(uint64_t& copies, uint64_t& bound);
void live_consts_control(bool focusPatched);
// The serial of the image debug_image last answered: the debug copies recorded up to it (changes only with new ones).
uint64_t debug_serial();
// The debug image (both focus views side by side, R8G8B8A8_UNORM, tonemapped) and its state, recorded on the queue now.
bool debug_image(ID3D12Resource*& image, D3D12_RESOURCE_STATES& state);
// F1b stage 1's final pass, traced back from the image the game submits to OpenXR: the game's D3D12 swap chain images
// (xrEnumerateSwapchainImages; swapchain_gone at xrDestroySwapchain) and, each xrEndFrame, its projection views'
// sub-images (the chain and the rect on it, view 0 then 1). The draw, copy or resolve that writes such an image from
// the room is the final pass: a draw made again into a texture of ours (the focus image), a copy or resolve read from
// the room's slice 1.
struct SubmittedView {
    const void* chain = nullptr;
    int32_t x = 0, y = 0, w = 0, h = 0;
};
void swapchain_images(const void* chain, ID3D12Resource* const* images, uint32_t n);
void swapchain_gone(const void* chain);
void submitted(const SubmittedView* views, uint32_t n);
// The focus image's source as shown (FocusFrom: 0 none, 1 a room output (the post chain), 2 the final pass) and the final
// passes drawn again so far (the tests). A source is shown, or let go, once it has held for the hold (2 s; the tests
// set it); the debug source is the debug mode's only.
int post_source();
uint64_t final_passes();
void set_source_hold(uint32_t ms);
// The post chain (Options::postChain) for the lists recorded from now on (the tests), and the scene colour room the
// final pass is fed from now (null: none chosen yet).
void set_post_chain(bool on);
// The tests' control: the final pass's input chosen among its room reads only (the old behaviour) instead of among all
// its 2D texture reads.
void final_input_rooms_only(bool on);
// The tests' control: no display tail (the old behaviour): a display-referred final input fed from the scene copy too.
void display_tail_off(bool on);
// Whether a texture is a room texture (has our second slice).
bool is_room(const void* texture);
// The tests' control: focus_aa's deferred list without the display tail (its passes drawn once, in the game's list).
void deferred_tail_off(bool on);
// The tests' control: no texture of ours for a display tail texture outside the room (the tail refused, as before).
void tail_ours_off(bool on);
const void* scene_room();
// Focus screen masks (Options::screenMasks) for the creations and lists from now on (the tests: root signatures,
// heaps and pipelines made after it carry its parts), and its tallies so far.
void set_screen_masks(bool on);
void set_mask_writers(bool on);  // (the tests: ace_multiview_mask_writers)
// The heap tail a grown heap asks for (4096 unless set: the tests, as a game's heap near the device's limit leaves).
void set_tail_wanted(uint32_t n);
struct ScreenMaskCounts {
    uint64_t producerDraws = 0, producerRefused = 0, copies = 0, reads = 0, tableWrites = 0;
    uint64_t resolvedBits = 0;  // the slots resolved in the last frame
    uint32_t keys = 0;          // indices known (from the twins' reads)
};
ScreenMaskCounts screen_mask_counts();
// The compute mask producers' diagnostic lines logged since the last call, the last 64 (the tests).
std::vector<std::string> screen_mask_ao_lines();
// The A/B switches and the census (Options), changed while running (the tests; a mod's live settings).
void set_switches(bool secondDraw, bool bind, bool census);
// The bisect switches (Options::rooms, root), for the creations from now on (the tests).
void set_touch(bool rooms, bool root);
// F1b's stages and the debug image, for the lists recorded from now on (the tests: a stage's hooks go in at `early`
// only, when it asks for one).
void set_stages(uint32_t stages, bool debugImage);
bool running();  // the hooks are in
// Our own D3D12 work outside the service (the compositor's textures, frame generation's D3D11On12 device): never a room
// texture, never hooked work. While one lives on this thread the service passes creations and calls through as asked
// (counted: framegen_counts' own* fields).
void own_begin();
void own_end();
struct OwnScope {
    OwnScope() { own_begin(); }
    ~OwnScope() { own_end(); }
    OwnScope(const OwnScope&) = delete;
    OwnScope& operator=(const OwnScope&) = delete;
};
// Whether the focus views are complete enough to show (the coverage gate, frame()): false while the stereo passes'
// draws still wait for twins; debug_image answers nothing then, and the eyes go out without focus views.
bool focus_ready();
// F1b stage 3 (kStageDlss): a texture the game hands its upscaler, traced to the room texture whose slice 1 holds its
// focus views: itself, the room texture it was copied from, the one a pass that made it read, else the only
// single-sample room texture of its format. `state`: that slice-1 subresource's state (stateFrom 1: as `list`'s
// barriers left it; 2: as the list closed last that moved it left it, `list` not moving it; 3: as 2, and that state is
// exact (carried_state_refusal: set by an explicit barrier, its list already submitted on the queue `list` runs on, a
// texture that doesn't decay); 0: not known, `state` 0). `carriedWhy`: why a stateFrom 2 isn't exact.
// `rect`, `density`: focus_rects of the frame being recorded.
struct FocusSource {
    ID3D12Resource* room = nullptr;
    UINT subresource = 0;  // slice 1, mip 0
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    int how = 0;  // 1 itself, 2 copied from it, 3 made by a pass that read it, 4 the room texture of its format
    uint32_t rect[2][4] = {};
    float density[2] = {};
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    int stateFrom = 0;
    const char* carriedWhy = "";
    // The room texture traced (the key the core's books take): `room` itself, or the room whose focus texture `room`
    // is when the list draws its focus views into focus textures (subresource 0 then, `rect` that texture's).
    ID3D12Resource* key = nullptr;
};
bool focus_source(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, FocusSource& out);
// Focus view `eye` of `source` copied out of slice 1 into `ours` at 0,0 (in `oursState`, put back after), on `list`:
// 1 copied, 2 copied through a stage of ours (a depth-stencil room texture: D3D12 copies those only whole), 0 refused
// (logged: slice 1's state not known, a format that doesn't copy).
int focus_copy(ID3D12GraphicsCommandList* list, const FocusSource& source, int eye, ID3D12Resource* ours,
               D3D12_RESOURCE_STATES oursState);
// Our upscaled focus view `eye` (`ours`, focusW x focusH, in `oursState`) into slice 1 of the room texture the game's
// upscaler output goes to: now when `gameOutput` is a room texture (1); else (2, pending for two frames) read in place
// of `gameOutput` by the game's next pass that reads it over that eye and is made again on slice 1 (its own work then
// applies to ours), or, when no such pass does, copied after the game's copy or pass that moves it into a room texture.
// 0: refused (logged). The core holds `ours` while pending; the caller keeps it alive until `list` has run.
int focus_hand_back(ID3D12GraphicsCommandList* list, ID3D12Resource* gameOutput, int eye, ID3D12Resource* ours,
                    D3D12_RESOURCE_STATES oursState);
// The focus view `eye` of the game's temporal-AA inputs anti-aliased by FSR at 1x and handed back (as focus_hand_back:
// 1 now, 2 pending, 0 not: logged). On `list` the core sets its own heaps, compute root signature and pipeline.
// kFocusAaModUpscaler (the mod's start flag): the mod's upscaler (set_focus_upscaler) in place of FSR, exact states
// only: a room state carried from a closed list, or a hand-back that would wait for a later list, is refused.
enum : int32_t {
    kFocusAaHdr = 1,
    kFocusAaDepthInverted = 2,
    kFocusAaReset = 4,
    kFocusAaAuto = 8,
    kFocusAaModUpscaler = 16,
    // the trigger is the game's own FSR dispatch: its told vector scale, the context's memory asked
    kFocusAaGameFsr = 32
};
// One focus view for the mod's upscaler, recorded on `list` under the core's own-calls scope and focus_aa's lock: inputs
// ours in NON_PIXEL_SHADER_RESOURCE (vectors RG16F in focus pixels, the box's move in), output ours in
// UNORDERED_ACCESS (left so). True: upscaled into `output`; false: FSR does it.
struct FocusUpscale {
    ID3D12GraphicsCommandList* list = nullptr;
    int eye = 0;
    ID3D12Resource *colour = nullptr, *depth = nullptr, *motion = nullptr, *output = nullptr;
    uint32_t width = 0, height = 0;
    float density[2] = {1, 1};  // focus pixels per eye pixel
    float jitter[2] = {};       // the eye's projection jitter x density (focus pixels)
    bool reset = false;
    const void* gameList = nullptr;  // (identity only) the game's list the trigger was seen on (spliced: not `list`)
    // The core's 1x1 copy of the game's exposure (a shader resource), null when the game gave none or its state
    // wasn't exact where the copy was recorded (`exposureWanted` then says the game gave one).
    ID3D12Resource* exposure = nullptr;
    bool exposureWanted = false;
    // Focus quality: the size `output` takes (larger than width x height below DLAA; else the same).
    uint32_t outWidth = 0, outHeight = 0;
    // Focus quality: the core's shift of the focus pass this image was drawn with (focus pixels), in `jitter` already
    // (0: none, the game's jitter alone).
    float shift[2] = {};
};
using FocusUpscaleFn = bool (*)(void* context, const FocusUpscale& in);
void set_focus_upscaler(FocusUpscaleFn fn, void* context);
// The state `list`'s own barriers (as recorded so far) left `resource`'s subresource in (an all-subresources barrier's
// too): false when none of them named it (never a state carried from another list). Needs stage post's tracking.
bool list_state(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, uint32_t subresource,
                D3D12_RESOURCE_STATES& out);
struct FocusAaInputs {
    ID3D12GraphicsCommandList* list = nullptr;
    int eye = 0;
    ID3D12Resource *colour = nullptr, *depth = nullptr, *motion = nullptr, *gameOutput = nullptr;
    float jitter[2] = {};       // eye render pixels
    float motionScale[2] = {};  // the game's vectors to eye render pixels (0: 1)
    int32_t flags = 0;
    float frameMs = 0, cameraNear = 0, cameraFar = 0, fovY = 0;  // (0: defaults)
    int32_t gameOutputState = -1;  // the game output's state now when the caller knows it (-1: this list's barriers)
    bool exactOnly = false;        // exact states only (as the strict flag) for this call: the final-pass site
    // (focus_aa's deferred list) "ours in, ours out": the inputs are textures of ours laid out as slice 1 (the focus
    // views at their rects; in `oursState`), the result goes into `oursOut`'s eye rect (also in `oursState`), no room
    // texture of the game's read or written; `geometrySlot` the constants slot the final pass was drawn with (-1: now).
    ID3D12Resource* ours[3] = {};
    ID3D12Resource* oursOut = nullptr;
    D3D12_RESOURCE_STATES oursState = D3D12_RESOURCE_STATE_COMMON;
    int geometrySlot = -1;
    // The game's exposure (1x1) for the mod's upscaler: at the trigger, the game's texture; in focus_aa, the core's
    // copy of it (`exposureWanted`: the game gave one, null when its state wasn't exact).
    ID3D12Resource* exposure = nullptr;
    bool exposureWanted = false;
    // Frame generation's (at the trigger, focus_aa_arm with Options::framegen): the game's reactive mask for the eye
    // (null: none), how its bits read (SqvfrFramegenView::reactiveBits), each input's eye base (depth, motion,
    // reactive; basesGiven false: fg_default_base_x), and the inputs' region size (the upscaler's render size; sizeGiven
    // false: the eye's).
    ID3D12Resource* reactive = nullptr;
    int32_t reactiveBits = 0;
    uint32_t inputBase[3][2] = {};
    bool basesGiven = false;
    uint32_t inputSize[2] = {};
    bool sizeGiven = false;
    // Focus quality (focus_aa's deferred list): the core's shift the focus image was drawn with (focus pixels), added
    // to the jitter the upscaler is told (0: none).
    float coreShift[2] = {};
    // ... the jitter check's: the slot that shift came from (UINT32_MAX: none followed) and the eye's measured jitter
    // at the trigger (eye px as drawn; `measuredKnown` false: none).
    uint32_t shiftSlot = UINT32_MAX;
    float measured[2] = {};
    bool measuredKnown = false;
};
int focus_aa(const FocusAaInputs& in);
// The game's upscaler call for `in.eye` just recorded on `in.list` (a mod's observer, after it returned): focus_aa runs
// before the game's next draw on that list (never at a barrier, heap, root signature, dispatch or copy: a wrapper's state
// restore records those inside its call; no draw before the list closes: declined that frame), its result into the room texture `in.gameOutput`
// when it is one, else into the scene colour's slice 1 (aa_run). 1 armed; 0 not (no automatic focus_aa, done already).
int focus_aa_arm(const FocusAaInputs& in);
// Frame generation's inputs (Options::framegen; SqvfrD3D12MultiView::framegen_view and framegen_caps). Views 0-1 the
// eyes (the game's upscaler inputs, copied at its call), 2-3 the focus views (focus_aa's vectors and depth, copied in
// its deferred list). Textures ours, resting in NON_PIXEL_SHADER_RESOURCE, in a ring of 3 per view; `fresh` only for
// the copy of the frame the focus image handed to the compositor was drawn in, once. `jitter` the content's shift in
// the view's texels; depth = depthTerms[0] + depthTerms[1] / distance (both 0 and `depth` null: not known).
struct FramegenView {
    ID3D12Resource *motion = nullptr, *depth = nullptr, *reactive = nullptr;
    uint32_t width = 0, height = 0;
    double depthTerms[2] = {};
    float jitter[2] = {};
    bool fresh = false;
    int32_t reactiveBits = 0;
    int why = 0;            // FgWhy (d3d12_multiview_framegen_logic.h)
    float frameTimeMs = 0;  // the game's FSR frame delta (2-100 ms) the eye's vectors came with, 0: none
    // With live eyes taken (set_framegen_takes_live_eyes): its size differs from the view's copy before (its frame
    // shown twice, not moved: framegen_live.h).
    bool sizeChanged = false;
};
bool framegen_view(int view, FramegenView& out);
struct FramegenCaps {
    bool vectors = false, depth = false, focusVectors = false;
};
FramegenCaps framegen_caps();
bool framegen_on();  // the mod asked for it and the service runs
// This session's frame generation takes a live eye size with each frame (the paced D3D12 engine runs it): frame
// generation no longer holds the eyes at the launch size; each eye's inputs are copied from its list's region, their
// textures of a new size made on a thread of their own (engine/multiview/framegen_live.h). Off (the default, the core
// engine and every other): the hold and the copies as before. Logged on a change.
void set_framegen_takes_live_eyes(bool on);
bool framegen_takes_live_eyes();
// (the tests) the provider on or off for the lists recorded from now on, and what it did so far.
void set_framegen_for_tests(bool on);
struct FramegenCounts {
    uint64_t eyeCopies = 0, focusCopies = 0, refusedState = 0, refusedOther = 0, handed[4] = {}, fresh[4] = {};
    uint64_t ownScopes = 0, ownExecutes = 0, ownRoots = 0, ownLists = 0, ownHeaps = 0;
};
FramegenCounts framegen_counts();
// (the tests) the frame the focus image handed last was drawn in (+1, as the service counts), 0: none.
uint64_t framegen_image_frame();
// (the tests) view `view`'s newest ring entry as copied (depth too, whatever the depth terms), fresh or not.
bool framegen_entry_for_tests(int view, FramegenView& out);
// (the tests) restore_compute / restore_after_ours put back every table record, as before the heap generations (the
// control), or (false) only those set under the heaps bound now.
void set_stale_tables_for_tests(bool on);
uint64_t stale_tables_skipped_for_tests();  // (records not put back as stale, since the process started)
// (the tests) the device the eyes' scale pass's objects were made on (null: none), and a session's start on `d` for it.
const void* framegen_scale_device_for_tests();
void framegen_session_for_tests(ID3D12Device* d);
// (the tests) focus_aa's switches as a mod and the player would set them; the deferred list's tallies so far.
void set_focus_aa_for_tests(bool on, int32_t flags);
void deferred_counts(uint64_t& deferredLists, uint64_t& finals, uint64_t& refused);
// (the tests) focus AA work queued on `list` as a trigger there would (its eye, input rooms, hand-back target).
bool queue_focus_job_for_tests(ID3D12GraphicsCommandList* list, int eye, ID3D12Resource* colour, ID3D12Resource* depth,
                               ID3D12Resource* motion, ID3D12Resource* target);
// (the tests) focus views done by the deferred list so far, and dropped.
void deferred_views(uint64_t& done, uint64_t& dropped);
// (the tests) the submitting thread's time in focus_aa's book and deferred lists so far, ms.
double deferred_cpu_ms(double* book = nullptr);
// (the tests) compute pipelines checked for a camera-motion packing pass so far, and found.
void camera_motion_counts(uint32_t& checked, uint32_t& found);  // (book: of it, the book and checks)
// (the tests) `resource` also held by the capture `list` has not submitted yet (as a texture its final pass reads).
bool hold_in_capture_for_tests(ID3D12GraphicsCommandList* list, ID3D12Resource* resource);
// (the tests) debug_image calls that found this frame's deferred list, and those that waited for it on another queue.
void deferred_image_counts(uint64_t& matched, uint64_t& waits);
int hand_back_as(ID3D12GraphicsCommandList* list, ID3D12Resource* gameOutput, int eye, ID3D12Resource* ours,
                 D3D12_RESOURCE_STATES oursState, int32_t known);
// Stage 1 on any adapter (the tests on WARP; the core at a mod's start, unless [experiment]
// ace_multiview_post_any_gpu=0; else NVIDIA only). False leaves a block already made as it is.
void post_any_adapter(bool any);
bool post_on();  // stage 1 not held off (the adapter, a failed slice probe)
// Safe validation (Options::validate): our calls checked and refused so far; set_validate for the tests.
void validate_counts(uint64_t& checked, uint64_t& refusedCalls);
void set_validate(bool on);
// The check (Options::check): on for the tests; its last verdict (the box edge's mean luma, focus and eye; held).
void set_check(bool on);
bool check_last(double& focus, double& eye, double& ratio, bool& held);
// The checks read back so far and the focus image source (FocusFrom) the last one read (the tests).
uint32_t check_count(int& lastSource);
// The slice probes read so far and the last one's counts (words of slice 0 our dispatch changed, of slice 1 that differ
// from slice 0); probe_now: the next doubled dispatch probed (the tests).
void probe_last(uint32_t& done, uint32_t& slice0Changed, uint32_t& slice1Differs);
void probe_now();
// The tail of ours a grown shader-visible heap has (its GetDesc answers the game's size), 0: not grown (the tests).
uint32_t heap_tail(ID3D12DescriptorHeap* heap);
// The memory guard's figures in place of the adapter's (the tests; budget 0: the adapter's again), and its share.
void vram_test(uint64_t usage, uint64_t budget);
void set_vram_guard(uint32_t percent);
void vram_restore_ms(double ms);  // (the tests: the guard's restore after that long under its lower mark; 0: 10 s)
void vram_guard_reset();          // (the tests: the guard as at the start, nothing shed, no shed history)
uint64_t vram_refused();          // things of ours the guard left out so far
// (the tests) ace_multiview_vram_guard_rooms: true, the guard leaves rooms and the focus views' textures out as before
void set_vram_guard_rooms(bool asBefore);
uint64_t vram_past();  // the focus views' own made past the guard so far
// (the tests) the focus image and its copy optional to the guard as before (the control); the next `n` creations of
// the focus image's textures fail as a full heap answers; its creations that failed so far (the image, stage, copy).
void focus_image_old_rule(bool on);
void focus_image_fail_next(uint32_t n);
uint32_t focus_image_failures();
// (the tests) the focus image and its stage let go (the next one is a first); the guard's answer now for 1 MB of each
// optional kind (the slice probe, focus culling's, frame generation's: how many refused) and of the focus image and
// its copy (how many made), the counts put back.
void focus_image_release();
void vram_kinds(int& optionalRefused, int& focusImageMade);
// (the tests) the bytes the memory guard counts for kind `what` (resource_guard.h's VramWhat) now; `bytes` of that kind
// booked for `r` as vram_room_for books them, then counted while `r` lives (tracked: vram_alive) or as made (not).
uint64_t vram_counted_for_tests(uint32_t what);
void vram_book_for_tests(ID3D12Resource* r, uint32_t what, uint64_t bytes, bool tracked);
// (the tests) focus aa's FSR context for `eye`: 1 alive, 0 none (`fsrOn`: FSR started); forget: each eye as a new
// device's (its context let go, the mod's upscaler not worked there yet; its textures and history kept).
int focus_aa_fsr_for_tests(int eye, bool& fsrOn);
void focus_aa_forget_for_tests();
// (the tests) focus textures: on or off live (Options::focusTextures), the time a new size must hold before they are
// made (0: at once), the next `n` creations failing as a full heap answers; the focus texture of `room` in the set in
// use (no reference; null: none), and the set's size per view (0: none in use).
void set_focus_textures(bool on);
// (the tests) a shader's declared rows for a cbuffer as live eyes' constants read them: queued as its pipeline is made,
// then the render thread's first call that needs them; the disassemblies done on the worker and on the render thread.
// workerOff: the control, every read on the render thread as before.
uint32_t live_declared_for_tests(bool workerOff, const std::vector<uint8_t>& code, uint32_t space, uint32_t reg,
                                 uint64_t& onWorker, uint64_t& onRender);
// (the tests) the share the focus views are drawn at for a render scale asked, and the focus upscale gate's runs it made.
float comp_share_for_tests(float renderScale, uint64_t& gateRuns);
void focus_textures_settle_ms(uint32_t ms);
// (the tests) video memory at a set's size change: 0 measured, 1 short (the old set let go first), 2 room; holdOff: the
// control, the focus image not held while a drop-first change waits. drop_waiting: one waits now (the image held).
void focus_textures_memory_for_tests(int shortOrRoom, bool holdOff);
bool focus_textures_drop_waiting();
void focus_textures_fail_next(uint32_t n);
ID3D12Resource* focus_texture_of(ID3D12Resource* room);
// The focus geometry the latest frame published (its focus size, capped, in focus textures); false: none yet.
bool geometry_latest(Geometry& out);
void focus_textures_size(uint32_t& w, uint32_t& h);
// (the tests' control) the store scale (rows 3.w, 5.w) left at 1 with focus textures: reads by atlas UV off.
void focus_textures_scale_off(bool off);
// (the tests' control) a refusal applied whatever set the refusing list drew with (comp_frame's epoch check off).
void focus_textures_refuse_any_epoch(bool on);
// (the tests' control) the final pass over a focus texture drawn at the atlas's viewport (its UV over the atlas).
void focus_textures_final_atlas_vp(bool on);
// (the tests' control) no hold of the focus image for a set the upscaler hasn't handed back into yet.
void focus_textures_hand_hold_off(bool off);
// (the tests) focus textures' lifetime: lists executed again without a reset after their set was let go; the sets alive
// now; the control: every list keeps its set to its next reset.
uint64_t focus_textures_reexecuted();
uint32_t focus_textures_sets_alive();
void focus_textures_keep_list_sets(bool on);
// (the tests) the set in use's epoch (0: none) and the sets asked for so far; the eye the next rooms are made for (its
// last value out; 0, 0: the size offered); the controls, each bit the rule before it: 1 rooms of every size counted,
// 2 no set kept when every texture is reused, 4 past the guard with nothing new, 8 the hold by the set's epoch alone.
uint64_t focus_textures_epoch();
uint64_t focus_textures_makes();
void focus_textures_room_eye(uint32_t w, uint32_t h, uint32_t& oldW, uint32_t& oldH);
void focus_textures_old_rooms_rule(uint32_t bits);
// (the tests) the per-second line's skip count named `name` (kCompSkipNames) so far. Old-rule bits continued: 16 every
// dispatch with a set counted as a mask depth fill under MSAA, 32 a room read only through a 2D view of its top mip.
uint64_t focus_textures_skipped(const char* name);
// Focus groups ([experiment] ace_multiview_focus_group, on unless 0; live: each list takes it at its reset): with focus
// textures, a pass's focus draws recorded and drawn after its eyes' draws in one bind of the focus textures' targets
// (0: one bind and one restore per focus draw, as before). Says a line when it changes.
void set_focus_group(bool on);
// Focus quality ([experiment], live, on unless 0): ace_multiview_focus_upscale (0: always DLAA, whatever the mod's
// render scale), ace_multiview_focus_jitter (0: ACE's jitter for the focus views), ace_multiview_focus_mip (0: no
// texture detail bias for the drawn size). Says a line when one changes.
void set_focus_quality_keys(bool upscale, bool jitter, bool mip);
// (the tests) focus quality: our output texture's size now (0: none); the control: the deferred redraw reads the scene
// copy (the drawn size) in its place.
void focus_upscale_texture_size(uint32_t& w, uint32_t& h);
void focus_upscale_scene_for_tests(bool on);
// (the tests) focus quality's controls, the old rules: an eye not upscaled holds the image until both are (no current
// frame's views after kUpHoldFrames); every frame counted as drawn (a pause counts as a drop); the gate not run while
// DLAA is asked (stale when a lower mode comes back). Resets the look. And the current frame's images published.
void focus_upscale_hold_rules_for_tests(bool holdForever, bool idleRuleOff, bool staleGate);
uint64_t focus_upscale_current_images();
// (the tests) our deferred list's close taken as failed (nothing submitted); ranAtRecord: the control, each eye's run
// stored for the gate as its focus AA is recorded (the old rule) instead of at the submission.
void focus_aa_close_fail_for_tests(bool fail, bool ranAtRecord);
// (the tests) focus quality's control: the game's list publishes below DLAA too (no hold for it).
void focus_upscale_game_publish_for_tests(bool on);
// (the tests) the final pass's focus-textures line and the deferred redraw's said again (their budget spent by a gate).
void focus_upscale_said_reset_for_tests();
// (the tests) focus quality's gate open (below DLAA without focus AA running: sizes alone).
void focus_upscale_gate_open_for_tests(bool on);
// (the tests) below DLAA the game list's final pass isn't drawn again (only the deferred redraw publishes): the times
// skipped; the comparison: drawn again as before; the control: the deferred redraw's capture skipped too.
uint64_t focus_upscale_final_skipped();
// (the tests) focus quality: images held below DLAA so far by why (UpHold, d3d12_multiview_logic.h).
uint64_t focus_upscale_held(int why);
void focus_upscale_game_final_for_tests(bool on);
void focus_upscale_capture_skip_for_tests(bool on);
// (the tests) focus quality's MSAA control: multisampled rooms not looked for (focus textures, a share below 1).
void focus_upscale_msaa_check_off_for_tests(bool on);
// Focus quality now, as the core decided it this frame (the headset menu's Focus views line): the share the mod asked,
// what is drawn and output a view, and what keeps a share below 1 from running (kNone: it runs).
enum class UpscaleOff : uint8_t {
    kNone,
    kDlaaAsked,        // the mod asked 1 (or sends no render scale)
    kKeyOff,           // [experiment] ace_multiview_focus_upscale=0
    kTexturesOff,      // ace_multiview_focus_textures=0
    kNoDevice,         // no session yet
    kMsaa,             // the game's MSAA rooms
    kTexturesRefused,  // a reader can't take focus textures
    kTexturesFailed,   // focus textures not made at that size (memory)
    kTexturesNotMade,  // focus textures for the size not made yet (their settle time)
    kNoFocusAa,        // focus AA hasn't run on both eyes for over a second
    kSettling,         // both eyes' focus AA runs, for less than a second
    kBackoff,          // focus AA stopped and came back: a wait before below DLAA again (UpscaleGateRules)
    kCapped,           // below DLAA too often this minute or session: DLAA (protects NVIDIA's driver)
    kTooSmall,         // the focus views too small to draw smaller (upscale_pair)
};
struct UpscaleState {
    bool seen = false;  // a frame decided it
    float asked = 1.0f;
    UpscaleOff off = UpscaleOff::kDlaaAsked;
    uint32_t drawnW = 0, drawnH = 0, outW = 0, outH = 0;
    // The focus views drawn smaller than asked (no focus textures: slice 1 holds at most the eye's size), the size asked
    // a view, and whether the eye rooms are multisampled (the game's MSAA, whatever share is asked).
    bool capped = false;
    uint32_t askedW = 0, askedH = 0;
    bool msaa = false;
};
UpscaleState focus_upscale_state();
// (the tests) the newest slot's constants of view `view` (0 the flag-0 rows, 1 the focus rows, 4-5 a per-eye eye's):
// false before a frame made them.
bool slot_rows(uint32_t view, float (&rows)[kRows * 4]);
// (the tests) the eyes' measured jitter as if read back: `n` frames from `first` (+1, as the service counts) of a
// sequence `xy` (eye pixels) repeated; 0 clears it.
void jitter_sequence_for_tests(uint64_t first, const float (*xy)[2], size_t period, size_t n);
// (the tests) focus quality's slot watch: images drawn with two slots so far, and whether the game's jitter is back
// for the session; `reset` starts it again.
void focus_shift_watch(uint64_t& mixed, bool& fallback, bool reset = false);
// (the tests) the focus-flag and per-eye twins made from now on carry the focus views' mip bias (as early() decides).
void set_focus_mip_twins(bool on);
// (the tests) focus groups' counts so far: groups drawn, focus draws in them, the replays by what called them (the
// GroupWhy order: targets, barrier, copy, resolve, clear, dispatch, draw, query, heaps, bundle, immediate, raster,
// ours, close, full, vertex buffer slots past 15), stereo draws kept per draw by why (GroupKeep: off, render pass,
// two viewports, UAV, stream output, broken, indirect not followed, indirect of another root signature); target binds
// (each bind or restore of the focus textures' targets).
struct FocusGroupCounts {
    uint64_t groups = 0, draws = 0, binds = 0;
    uint64_t flushes[16] = {};
    uint64_t kept[8] = {};
    uint64_t viewsBack = 0;  // root views the put-back set again
};
FocusGroupCounts focus_group_counts();
// (the tests' controls) bits 0-15: those reasons don't replay the group (close and full always do); 1 << 24 / 1 << 25:
// a replayed ExecuteIndirect's resets not marked (root views / constants and buffers); 1 << 26: the replay's put-back
// left out; 1 << 28: a render pass's end not followed (the list stays "in a render pass"); 1 << 29:
// the bindings an ExecuteIndirect leaves reset not followed; 1 << 30: the root constants not replayed; 1 << 31: the
// draws replayed in reverse order.
void focus_group_test(uint32_t bits);
// (the tests) the state hooks out and in again, the groups' flush hooks refused when `refuse` (groups off, the state
// hooks in); true when the state hooks are in.
bool focus_group_rehook(bool refuse);
// (the tests) the group flush hook at `index` (group_hooks' order) refused as it goes in, the later ones never reached
// as at a first install; -1 none. The control: a slot never hooked taken as "left in" going out (the old rule).
void focus_group_refuse_slot(int index);
void focus_group_null_left_rule(bool on);
bool focus_group_hooks_in();
int focus_group_slots_ours(int& total);  // group slots holding our hook (of `total`)
// (the tests) EndRenderPass as refused at instance creation (its slot the runtime's again), or hooked again: the state
// hooks go out and in; true when focus groups' hooks are in.
bool focus_group_end_pass_refused(bool refused);
// (the tests) [experiment] mv12_aa_trace on or off ("focus aa: trace:" lines).
void focus_aa_trace_for_tests(bool on);
// (the tests) the wait for a set's first hand-back: its time part (1000 ms by default); the control: the count before it
// (frames with inputs taken and none handed back in a row, any other frame starting it over; the hold on each one).
void focus_textures_no_hand_ms(uint32_t ms);
uint64_t focus_textures_holds();  // final passes whose focus image was held for want of a hand-back
void focus_textures_old_hand_rule(bool on);
// (the tests) the count of packing passes found (a frame without one then gets no focus AA): set, the old one back.
uint32_t packing_found_for_tests(uint32_t set);
// (the tests) the guard's kept pixel shaders not read yet (their bytes) and the answers kept.
void focus_textures_kept(size_t& shaders, uint64_t& bytes, size_t& answers);
bool vram_shedding();  // the guard shedding (over the OS's budget a while, or at once for the focus views' own)
// (the tests) whether `room` is booked as holding focus views this frame or last (every target of a pass with focus
// draws: scene_composite's inputs), and whether the debug source's tallies (each pass's first render target) have it.
void slice1_booked(const void* room, bool& drawn, bool& firstTarget);

// The room census's busiest pipeline so far this second (the tests): draws into room targets outside a stereo pass.
struct RoomCensusRow {
    uint64_t draws = 0;
    uint32_t viewports = 0, colourTargets = 0;
};
bool room_census_first(RoomCensusRow& out);
// A pipeline's table census row this second, and the copy census's rows (the tests).
struct PassCensusRow {
    uint64_t draws = 0, dispatches = 0;
    uint32_t roomSrv = 0, roomUav = 0, otherUav = 0;
};
bool pass_census_of(ID3D12PipelineState* pso, PassCensusRow& out);
size_t copy_census_rows();
// The census's sample frame made the current one (the tests), with this budget; forget: scan every pair again.
void census_sample_now(double budgetMs, bool forget);
struct CensusCost {
    double ms = 0;
    uint32_t scanned = 0, skipped = 0, repeats = 0;
    bool spent = false;
};
CensusCost census_cost();                                 // the current sample frame's
void twin_queue(uint64_t& cachedHits, uint64_t& misses);  // twins queued with their shaders in the disk cache, or not
void coverage_gate(double share, uint32_t inARow);        // the gate's bar (the tests; default 99.5% for 30 frames)
bool active();  // a session started and the service hasn't failed safe: twins and focus passes allowed
// All or none (instance doubling): the clean frames before doubling turns on (30 by default; the tests), whether the
// lists reset from now on double, and what kept it off.
void doubling_frames(uint32_t n);
bool doubling_on();
struct DoublingCounts {
    uint64_t blockers = 0, mixed = 0, twinWaits = 0, stereoDraws = 0, doubled = 0;
    int64_t pending = 0;
    bool sessionOff = false;
};
DoublingCounts doubling_counts();
// The argument copy's work so far (the tests): ExecuteIndirects doubled, batches, dispatches and barriers of ours.
struct EiCounts {
    uint64_t doubled = 0, batches = 0, dispatches = 0, barriers = 0;
};
EiCounts ei_counts();
// Batched argument copies (Options::eiBatch) for the ExecuteIndirects recorded from now on; cuts false (the tests'
// control): a run never ends at a write to its buffers.
void set_ei_batch(bool on, bool cuts = true);
// Focus culling (Options::focusCull) for the lists recorded from now on, and the tests' controls: the n-th mirrored
// barrier (counted from this call, 0 the first; -1 none) left out, the template copies into the commands buffers not
// mirrored, only the first `constants` of the game's constants given to ours (the rest 0; 0: all), a margin of ours,
// a readback at every finalize.
struct FocusCullTest {
    int skipBarrier = -1;
    bool skipCommandCopies = false;
    uint32_t constants = 0;
    float margin = 0;  // 0: the option's
    bool sampleEach = false;
    bool noFocusDraw = false;   // (a split draw's focus call left out)
    uint32_t idleFrames = 0;    // frames a setup may go unused before it's let go (0: 300)
    uint64_t mostBytes = 0;     // ours in all at most (0: 1 GB)
    bool skipCulling = false;   // (control) the cullings not made again: their finalizes not whole
    bool recordedOnly = false;  // (control) ours read once a whole finalize is recorded, not yet submitted
    bool allUavs = false;  // (control) every UAV of another pipeline taken as a possible buffer write (no reflection)
    bool deferReflection = false;     // compute pipelines made from now on: their reflection left pending (no worker)
    bool noInlineReflection = false;  // (control) a pending reflection not read at the dispatch: a possible write
    bool ringSlots = false;           // (control) our views in heap-tail ring slots each dispatch, no fixed slots
    bool noGeometryFallback = false;  // (control) a dual culling with no focus geometry skipped (not whole)
    uint32_t traceIn = 0;             // the trace (ace_multiview_focus_cull_trace) armed for that many frames on
    bool noGeometry = false;          // the focus geometry taken as not known yet (a session's first frames)
    bool masksBlock = false;   // (control) a split draw with no mask slot of ours to read a blocker, no focus views
    uint32_t guardPoison = 0;  // written into our first culled command's instanceCount before the guard checks it
    bool noGuard = false;      // (control) the guard on our culled commands checks nothing (no bound)
};
void set_focus_cull(uint32_t mode, uint32_t proof, const FocusCullTest& test = {});
// Records that name a resource by address without holding it (screen masks' read values, upscaler input traces) are
// dropped when it is released or another is made at its address; false keeps them (the tests' control). The count:
// addresses dropped from the mask values so far. The mask_test_* calls name a texture as a read value would (null:
// that test value cleared) and ask whether any read value names it (pending drops applied first).
void set_records_forget(bool on);
uint64_t mask_records_forgotten();
void mask_test_name(ID3D12Resource* r);
bool mask_test_named(ID3D12Resource* r);
// The tests: `r` held as a mask our producer wrote is (a reference in maskProduced, let go only by the frames' trim).
void mask_test_hold(ID3D12Resource* r);
// The tests: the lock of the resources' liveness records taken by the calling thread, which signals `held` (an event's
// HANDLE, or null) and then never returns (a thread killed holding it at a process's end).
void hold_records_lock_for_tests(void* held);
// The tests: false, the service's references are released at the module's end too (as before); and `r`'s liveness
// sentinel fired as D3D12 fires it (its records dropped, through the same guard).
void set_exit_unreleased_for_tests(bool on);
void drop_for_tests(ID3D12Resource* r);
// The tests: the focus AA's textures now, a device change for it (aa_reset_for: its textures into the grave), and
// whether the grave holds `r` (let go kGraveFrames frames on).
void focus_aa_textures_for_tests(std::vector<ID3D12Resource*>& out);
void focus_aa_device_change_for_tests(ID3D12Device* d);
bool grave_holds_for_tests(const void* r);
// Texture detail per view (Options::peripheryMip): the mip levels added to the eyes' implicit-LOD samples from the next
// frame's constants on (0: the game's detail; clamped to 0-4), live. set_periphery_mip_twins: the opt-in for the twins
// made and the lists recorded from now on (the tests).
void set_periphery_mip(float eyeLevels);
// The rain switches ([experiment] ace_multiview_flags_width and ace_multiview_oit_composite, live, 1 by default): a
// quarter-width stereo pair widened (with Options::widenQuarterStereo), and the scene colour's composite (a full-screen
// draw into the stereo-drawn scene colour, reading rooms drawn this frame or last) made again on slice 1 with the chain
// off. 0 restores the behaviour before them. Each change logged.
void set_rain_switches(bool flagsWidth, bool oitComposite);
// [experiment] ace_multiview_flags_eyes_game (live, 1 by default): a widened flags pass's stereo draws drawn for the
// eyes by the game's own pipeline (as without multi-view) and for the focus views by the pipeline's focus-flag twin
// (made for every stereo pipeline while on); 0: drawn by the doubled twin as before. Logged on a change.
void set_flags_eyes_game(bool on);
// [experiment] ace_multiview_live_slice1 (live, 1 by default): a live periphery with the focus fitting slice 1 keeps
// the focus views there, the eyes drawn by their own call (every stereo draw split), no focus textures made for the
// region; 0: the focus textures for the region as before (d3d12_multiview_live_eyes.h live_slice1_refused). Logged
// on a change.
void set_live_slice1(bool on);
// [experiment] ace_multiview_live_census (live, 0 by default): every dispatch and every draw into room textures judged
// as live periphery would judge it, at any size and with live periphery never asked, nothing drawn changed: each shader
// that would hold the launch size named once a session ("live eyes: census: would hold: ..."). Logged on a change.
void set_live_census(bool on);
// [experiment] ace_multiview_live_compute_pass (live, 1 by default): a dispatch with no rule doesn't hold a live
// periphery when its recorded tables prove it touches no eye's image (d3d12_multiview_live_eyes.h live_unruled_verdict);
// 0: every one holds, as before. Only where live eyes are opted in. Logged on a change.
void set_live_compute_pass(bool on);
// [experiment] ace_multiview_live_holds_off (live, 0 by default): a diagnostic. A pass's hold (kPass) is logged once a
// kind and not applied: the eyes stay live, the picture may be wrong. A hold never changes the frame it is found in,
// so going on draws what the game gave, within its own targets. Not skipped: frame generation, MSAA rooms, the mod's
// hold, the key and the opt-in (frame and composition state, not a pass's), and our ring of constants running out
// (kConstRoom: an eye call would read a constant not written).
void set_live_holds_off(bool on);
// The four views under the game's MSAA (recon: ace/multiview-msaa), live, 0 by default, each change logged:
// [experiment] ace_multiview_resolve_census: each distinct ResolveSubresource / ResolveSubresourceRegion of the game's
// named once ("d3d12 multiview: resolve census: first: ...", a fixed table, "table full" once) and a count each second.
// [experiment] ace_multiview_msaa_trace: a refusal of the game's resolve made again for the focus views, or of the MSAA
// depth fill, named once a reason with what the list had bound ("d3d12 multiview: msaa trace: ...").
// [experiment] ace_multiview_live_slice1_msaa (1 by default, an off switch): slice-1 mode takes multisampled rooms (the
// eyes live under the game's MSAA); 0 holds the launch size with multisampled rooms on every route (LiveHold::kMsaaOff:
// no focus textures for the region either). Nothing of these adds work to the game's lists.
void set_resolve_census(bool on);
void set_msaa_trace(bool on);
// [experiment] ace_msaa_vectors_log (live, 0 by default): a recorder for frame generation's vectors under the game's
// MSAA (multiview/msaa_vectors_log.h; recon: framegen/ace-msaa-vectors). Off: nothing recorded, one load per call.
void set_msaa_vectors_log(bool on);
// [experiment] ace_msaa_depth_fill_own_list (live, 0 by default): under the game's MSAA the mask producers' depth room's
// slice 1 filled in the list that writes that room (where its state is exact), not at the producer's draw.
void set_msaa_depth_fill_own_list(bool on);
// (the tests) the multisampled scene depth, as a stereo pass into a multisampled scene colour names it (null: none).
void set_msaa_depth_room_for_tests(ID3D12Resource* depth);
// [experiment] framegen_msaa_vectors (live, 0 by default): frame generation's eye vectors under the game's MSAA from its
// resolve's own camera rows, proven each frame on the GPU (engine/multiview/msaa_vectors.h); the cockpit (nearer than
// cockpitCm) by the head alone; limitPpm the proof's limit (millionths of the identity's terms); a camera cut (moved
// past cutCm or turned past cutDeg in a frame) shown as drawn.
void set_msaa_vectors(bool on, uint32_t cockpitCm, uint32_t limitPpm, uint32_t cutCm, uint32_t cutDeg);
// The poses each eye of the frame was rendered with (the projection views the game submits), at its xrEndFrame before
// the layer's own work: the frame's vectors are made then. Tangents left, right, up, down.
struct MsaaVectorsEye {
    float q[4] = {0, 0, 0, 1};
    float p[3] = {};
    float tan[4] = {};
};
void msaa_vectors_frame(const MsaaVectorsEye (&eyes)[2]);
void set_live_slice1_msaa(bool on);
// [experiment] ace_multiview_focus_textures_msaa (live, 1 by default, an off switch): multisampled rooms take focus
// textures of their own sample count (a focus past the eye's size under the game's MSAA, drawn there as into rooms, the
// focus image by our box resolve); 0 keeps the focus views in slice 1 at its capped size, as before. Logged on a change.
void set_focus_textures_msaa(bool on);
// [experiment] ace_multiview_shadow_dump (live, 0 by default): a diagnostic. Twice a session, a mask producer's mask,
// the depth and normals its focus redraw reads (each eye's and the focus views' versions) read back on our own list
// after the frame and written into logs\captures (shadow_dump.cpp).
void set_shadow_dump(bool on);
// The tests: the dump asked now (1 the launch one, 2 the live one; 3 the live one read after the frame only, 4 the live
// one with no read after a refused producer's eye draw: the controls), and how many of its shots came back not read.
void shadow_dump_for_tests(int when);
int shadow_dump_not_read_for_tests();
// [experiment] ace_multiview_leave_out (live, empty by default: off): a diagnostic. Chosen pipelines' focus work
// (doubled draws, per-eye redraws, post draws and dispatches made again) left out of the focus views, the eyes drawn
// as always: "list" (the numbered list of pipelines with focus work written, frozen once a session in the order of
// their original shader hashes), "half:<i>/<n>" (group i of n of it), "list:<a>-<b>,<c>" (its numbers), or
// "hash:<h>[,...]" (any pipeline with one of these vs/ps/cs hashes). _leave_out_dump (0/1): on a change to 1 while
// one pipeline is named, that one kept and its next focus call and its eye's described. _leave_out_fill (black,
// white): a left-out post or per-eye redraw's focus view cleared instead. Lines: "d3d12 multiview: leave out: ...",
// "in force: set <n> ..." once a change is in force for a whole frame (leave_out.cpp).
void set_leave_out(const char* text, bool dump, const char* fill);
// [experiment] ace_multiview_live_mask_fix (live, 1 by default): 0 writes row 15.zw as 0 in the focus, no-mask and
// per-eye rows, so a focus view's read of an unresolved mask slot lands at the launch coordinates (the behaviour
// before that fix; no twin made again). "d3d12 multiview: live mask fix: in force: ..." once a frame has used it.
void set_live_mask_fix(bool on);
// [experiment] ace_multiview_live_read_fix (live, 1 by default): 0 writes row 15.xy as 0, so a focus view's screen reads
// by an index (dxil Options::screenReads: water, glass) land at the launch coordinates, as before that fix (no twin
// made again). "d3d12 multiview: live read fix: in force: ..." once a frame has used it.
void set_live_read_fix(bool on);
// [experiment] ace_multiview_live_mirror_fix (live, 0 by default): while the eyes are live, the game's whole copy of a
// submitted swapchain image into a texture of its size (the desktop mirror) is replaced by a pass of ours that stretches
// the live region over the whole; 0: the game's copy as given. "d3d12 multiview: live mirror fix: ..." lines
// (live_mirror.cpp; "in force" on each change).
void set_live_mirror_fix(bool on);
// The size the core draws its focus views at once the change in progress settles (focus textures to be made, a mode
// or size sent): each view's drawn w x h and its output ow x oh (equal at DLAA). 1 pending; 0 none, settled (0s); 2
// none to make now but not settled (refused, failed and tried again, video memory short): a mod keeps its own rest.
int focus_size_next(uint32_t& w, uint32_t& h, uint32_t& ow, uint32_t& oh);
// [experiment] ace_multiview_focus_hold_size (live, 1 by default): while a size that needs focus textures settles, the
// size drawn before kept, not slice 1's capped one (focus_hold_logic.h), once the mod read focus_size_next this
// session; "d3d12 multiview: focus textures: settling: ..." once a change. (the tests) the frames held so far.
// focus_hold_session: a new session (the mod's reading of the size to come forgotten), also the tests'.
void set_focus_hold_size(bool on);
void focus_hold_session();
uint64_t focus_held_frames();
void focus_drawn_for_tests(uint32_t& w, uint32_t& h, bool& capped, bool& textures);  // (the last frame's)
// [experiment] ace_multiview_live_patch_ahead (live; the layer turns it on for ACE, off for other games; 0: off): a
// live constant patch whose source is in an upload heap made in a list of ours run right before the game's list, all of
// its patches under one barrier pair, not between its draws; others in place. A recording started with the key off
// stays in place. "d3d12 multiview: live eyes: patches by source last second: ..." (with the key either way). (the
// tests) our list after the game's (the control); counts; a source's heap as the patches see it (0 not known, else
// D3D12_HEAP_TYPE: only an UPLOAD range known whole goes ahead), and a range noted as a buffer made there (no sentinel:
// the tests' address of a newer buffer).
void set_live_patch_ahead(bool on);
void live_ahead_after_for_tests(bool on);
void live_ahead_counts(uint64_t& ahead, uint64_t& inPlace, uint64_t& preLists, uint64_t& upload);
int live_ahead_heap_for_tests(uint64_t va, uint64_t bytes);
void live_buffer_note_for_tests(uint64_t va, uint64_t bytes, int heapType);
// (the tests) the mirror passes drawn so far; the control: our compute state left bound after the pass.
uint64_t live_mirror_draws();
void live_mirror_keep_state_for_tests(bool on);
void live_mirror_own_heap_for_tests(bool on);  // (off: no heap of our own for a list without our tail, as before)
void live_scaled_pass_for_tests();             // (an eye pass scaled into the region: the final pass's tag live)
uint64_t live_mirror_work_for_tests();         // (work past the key's check: none with the key 0)
void live_mirror_any_hook_gen_for_tests(bool on);  // (the control: heaps taken as known though the hooks moved)
bool state_hooks_for_tests(bool on);  // (the state hooks put in or taken out: lists begun before don't follow theirs)
void live_mirror_opt_for_tests(bool on);  // (Options::liveMirror switched after early)
// (the tests) the writing list's region taken as not known (list_geometry's refusal); a new session's reset on `d`
// (what session() calls); our pass made for device `d` (the old one's objects retired; null: retired, no device); the
// retired objects still held after the frames in flight; the calls into the runtime marked on this thread now.
void live_mirror_unlatched_for_tests(bool on);
void live_mirror_session_for_tests(ID3D12Device* d);
bool live_mirror_device_for_tests(ID3D12Device* d);
uint32_t live_mirror_retired_for_tests();
int runtime_call_depth();
// Calls into the OpenXR runtime (the layer marks each one on its thread): no copy recorded inside one, nor on a list
// made inside one, is ever taken for the mirror fix (a runtime's own copy of the image on the game's device).
void runtime_call(bool enter);
// The paced D3D12 presenter's calls into the runtime, on its thread inside OwnScope (layer/framegen_paced_d3d12): a list
// made inside one is the runtime's, never the game's, also when another thread records it later. Only those: lists made
// in any other scope of ours stay as they are.
void presenter_runtime_call(bool enter);
struct PresenterRuntimeCall {
    PresenterRuntimeCall() { presenter_runtime_call(true); }
    ~PresenterRuntimeCall() { presenter_runtime_call(false); }
    PresenterRuntimeCall(const PresenterRuntimeCall&) = delete;
    PresenterRuntimeCall& operator=(const PresenterRuntimeCall&) = delete;
};
bool runtime_list_for_tests(const void* list);  // (the tests) a list kept as the runtime's
// The region a swapchain image was last written with (the game's draw or copy into it, this frame or the last): the
// launch eye size and the region's (w, h 0: the launch size). False: no such write seen.
bool submitted_image_region(const void* image, uint32_t& launchW, uint32_t& launchH, uint32_t& w, uint32_t& h);
// The live size a swapchain image's final pass was drawn at (the layer's uncomposed frames): w, h 0 the launch size
// (drawn whole, or no eye pass scaled for it). False: no trusted tag (live eyes not asked, no final pass into it since
// its acquire, a write over it since, or older than the last frame): the old behaviour.
bool image_live_tag(const void* image, uint32_t& w, uint32_t& h, uint32_t& launchW, uint32_t& launchH);
// Why an image has (or lacks) a trusted tag, for the layer's "at work" line.
enum TagState : int {
    kTagTrusted = 0,
    kTagNone,         // never tagged (or forgotten: its chain gone or made again)
    kTagAcquired,     // set before this acquire, no final pass since
    kTagStale,        // set more than a frame ago
    kTagClear,        // written over: a clear,
    kTagWholeCopy,    // a whole copy,
    kTagResolve,      // a resolve,
    kTagCopyRegion,   // a copy (CopyTextureRegion),
    kTagLaunchDraw,   // a draw by a list at the launch size,
    kTagLaunchFinal,  // a full-screen pass by a list at the launch size after the live final pass
    kTagStates
};
int image_live_tag_state(const void* image);
// The game acquired this swapchain image: its tag no longer trusted until a final pass draws into it again.
void image_tag_acquired(const void* image);
void live_tag_old_keep_for_tests(bool on);     // (the control: a live tag kept for any list's later pass)
void live_tag_launch_list_for_tests(bool on);  // (the writing list taken as one at the launch size)
void live_tag_rules_for_tests(bool off);  // (the control: the acquire and same-acquire rules off)
void image_live_tag_set_for_tests(const void* image, uint32_t w, uint32_t h, uint32_t launchW, uint32_t launchH);
// [experiment] ace_multiview_sky_eye_log (at launch, 0 by default): 1 measures the sky's shared ray grid against both
// eyes (sky_eye.cpp: the shaders read for it, a copy of the rows once a frame, "d3d12 multiview: sky eye: ..." lines);
// 0 none of it. "d3d12 multiview: sky eye: measuring on|off" when set. The tests: the copies recorded so far.
void set_sky_eye_log(bool on);
uint64_t sky_eye_copies_for_tests();
// (the tests) a verdict case on made-up pipelines and textures; `control` the old rule. 0: A untied with a slot unread,
// released, B made at its address, A's slot read late, B on the grid's map (B's verdict); 1: a tied pipeline's map
// remade (its verdict; `held` the reads the rows were held); 2: one read that can't tell (its verdict); 3: another
// pipeline carrying the rule unmeasured (judge: 0 blocked, 1 remap); 5: a tied pipeline's map in hop 1 while the
// chain's walk is closed and 20 frame counts go by (its verdict). Verdicts: 0 none, 1 tied, 2 untied.
int sky_eye_verdict_case_for_tests(int which, bool control, int* held = nullptr);
// (the tests' controls) the old ways: 1 the chain by count, 2 the first grid of rays measured, 4 no check of the sky
// reading another grid frame to frame, 8 the missing-stamp line by time; 0 none
void sky_eye_old_for_tests(int ways);
// (the tests) the next `n` frame counts' first sky pipeline's textures read as not told (an index copy not back)
void sky_eye_miss_for_tests(int n);
// (the tests) reads whose sky pipelines named different grids, so far (the game's sky for every view)
uint64_t sky_eye_differ_reads_for_tests();
// (the tests) a fake grid writer whose grid goes back and forth, released and made again at its address, then one
// real change: the "changed" lines said after it was made again (`alternatingAfter`: still taken as back and forth);
// `control`: the change check kept across the writer made again (as before)
// `readBetween`: a read while no writer is known, between the release and the new one (the made-again line still
// said; its control, old way 2048, loses it)
int sky_eye_change_case_for_tests(bool control, int* alternatingAfter = nullptr, int* madeAgainSaid = nullptr,
                                  bool readBetween = false);
// (the tests) `n` new textures into the chain's hop 0 at once: whether its cap's line was said (the chain kept as it was)
bool sky_eye_chain_cap_for_tests(int n);
// [experiment] ace_multiview_sky_eye_fix (0 by default, live once on at launch): 1 remaps the twins' sky reads per eye
// (rows 10-13) where the measured grid is understood (one eye's, or the centre's), every sample at the eye's UV reads a
// texture made from the grid's map, and the eye's read is off by 0.75 map texel or more; it also turns the measuring
// on. On at launch: the twins carry the rule; off live: every eye's rows the game's read. "d3d12 multiview: sky eye fix:
// in force: ..." once a frame has used it. The tests: the launch's choice set again (-1: not chosen), the rows now, and
// the session's objects let go as another device's session would.
void set_sky_eye_fix(bool on);
void sky_eye_fix_launch_for_tests(int on);
// [experiment] ace_multiview_sky_own_map (1 by default for ACE, 0 for other games; live once on at launch): 1 makes the right eye and its focus
// view read the right eye's own version of the sky's map where the game made one (ACE: a grid and an upscale per eye,
// the sky reading the left eye's through one index): found only for certain (its twin in the chain from the right
// eye's grid, same shader, size and format, made in the same frame count, its view like the left's, readable at the
// sky's draw as recorded), else the game's sky. Wins over the stretching fix when both are on. "d3d12 multiview: sky
// own map: ..." lines. The tests: the launch's choice set again, and the pairs in force now (`clear`: then let go
// unsaid, as a run's start).
void set_sky_own_map(bool on);
void sky_own_launch_for_tests(int on);
int sky_own_pairs_for_tests(bool clear = false);
// (the tests) the own map's guards: `r` taken as made now (a texture made again at its address after its views),
// the heap scans so far, and whether any frame slot's constants hold a pair now (as a list not yet run reads them)
void sky_made_now_for_tests(const void* r);
uint64_t sky_own_scans_for_tests();
bool sky_own_rows_hold_pairs_for_tests();
// (the tests) the pairs let go between the next `frames` frames' rows and their copies; heaps made from now with
// (1) or without (0) slot stamps; a copy from a heap with none stamped fresh (the control) or not known
void sky_rows_hook_for_tests(int frames);
void view_ages_for_tests(int on);
void view_ages_copy_fresh_for_tests(bool fresh);
void sky_eye_rows_for_tests(float (&h)[2][8]);
void sky_eye_reset_for_tests();
// (the tests) the measuring on, and a pipeline read as a sky (its shaders read on the packing worker, after its twin)
bool sky_eye_measuring_for_tests();
bool sky_eye_known_for_tests(const void* pso);
bool sky_eye_grid_known_for_tests(const void* pso);
// [experiment] ace_multiview_live_tile_fix (live, 1 by default): 0 writes row 15.xy as 0, so a focus view's screen-tile
// lookup (dxil Options::screenTiles) reads the eyes' tile lists at the launch layout's tile, as before that fix (no
// twin made again). "d3d12 multiview: live tile fix: in force: ..." once a frame has used it.
void set_live_tile_fix(bool on);
// [experiment] ace_multiview_live_tile_wipe (live, 0 by default): while live, after each eye dispatch of a tile list's
// writer (dxil tile_writer: its stores at (stride x groupId.y + groupId.x) << shift), every entry of the launch grid
// outside the live grid set to 0 (nothing listed), so a read of a leftover shows. "d3d12 multiview: live tile wipe:
// ..." lines (tile_wipe.cpp).
void set_live_tile_wipe(bool on);
// [experiment] ace_multiview_live_block (live, 16 by default; 32 or 64): live sizes in whole blocks of it on both axes,
// at least one block and never above the launch size. "d3d12 multiview: live eyes: live sizes in whole N-pixel blocks
// ..." on a change; the "live eyes: on" line names it.
void set_live_block(uint32_t block);
// [experiment] multiview_focus_mask: the player's [quad] focus_mask, its shape (corner radius as a share; a custom
// outline's points: not served, the box stays whole) and margin, read live. "d3d12 multiview: focus corners: ..."
// lines.
// (the tests) the masked clears, the fills and those not filled; the control without the fill; the option switched
// after early; the fill on copies of the tests' own.
void set_focus_corners(bool on, float radius, int points, const float* point, int marginTexels);
void focus_corners_counts(uint64_t& clears, uint64_t& fills, uint64_t& failed);
void focus_corners_no_fill_for_tests(bool on);
void focus_corners_margin_for_tests(int texels);  // (-1: the margin's own rule)
void focus_mask_for_tests(bool on);
bool focus_corners_fill_for_tests(ID3D12GraphicsCommandList* l, const Geometry& g, int eye, ID3D12Resource* colour,
                                  ID3D12Resource* depth, ID3D12Resource* vectors, uint32_t w, uint32_t h,
                                  D3D12_RESOURCE_STATES rest);
void focus_corners_filled_for_tests(bool left, bool right);  // (each eye's last fill taken as done or not)
bool focus_textures_on_for_tests();  // (the key as it stands: a gate that switches it puts it back)
// The tests: the frames of focus work seen before the list freezes (30 by default).
void leave_out_collect_frames_for_tests(uint32_t frames);
// The tests: a graphics pipeline's leave-out record put at `pso`'s address (as one made there and released), and the
// compute route's notes for `pso` made again (what its creation hooks do), so a pipeline made at a reused address is
// reproduced whatever the heap gives.
void leave_out_graphics_at_for_tests(void* pso, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc);
void compute_made_for_tests(void* pso, const D3D12_SHADER_BYTECODE& cs);
// (the tests) the shader hashes the logs name a pipeline by (0 0: none); the control: a pipeline made leaves an
// earlier one's entry at its address, as before
std::pair<uint64_t, uint64_t> pipeline_hashes_for_tests(const void* pso);
void pipeline_forget_off_for_tests(bool off);
// (the tests) a pipeline made at `pso` (its generation one more); its generation; the packing worker's checks of a
// compute shader queued at generation `gen`, run now (as the worker, late); the control: written whatever was made
// since; whether an MSAA resolve record is kept at `pso`
void pipeline_made_for_tests(const void* pso);
uint64_t pipeline_gen_for_tests(const void* pso);
void packing_check_for_tests(const void* pso, const std::vector<uint8_t>& cs, bool msaa, bool sky, uint64_t gen);
void packing_claim_off_for_tests(bool off);
// (the tests) the control: a compute stream loaded from a pipeline library isn't noted (as before); a compute
// pipeline's thread group size as x*10000 + y*100 + z (0: not known)
void library_compute_off_for_tests(bool off);
uint32_t compute_threads_for_tests(const void* pso);
bool msaa_pipe_known_for_tests(const void* pso);
// The tests: every stereo pass and its target taken as a widened flags pass's (their atlas is too small for a quarter
// pair: a stereo pair is 64 px an eye at least); a widened flags target's rect clears cleared whole (true, the
// default) or left as the game made them (the control).
void set_flags_test_all(bool on);
void set_flags_rect_clear(bool whole);
// Widened flags passes' stereo draws split (the eyes by the game's pipeline, the focus views by its flag twin) and the
// game's rect clears of a widened flags target cleared whole, so far (not ABI counters: internal).
struct FlagsCounts {
    uint64_t splitDraws = 0, rectClears = 0;
    uint64_t plainWidened = 0;  // quarter-width pairs widened into a target that isn't a room
};
// The tests: Options::widenQuarterStereo set or cleared after early (the tests' session has no mod start flags).
void set_quarter_widen_test(bool on);
FlagsCounts flags_counts();
// The spray ghost (dev keys, live, off by default; recon: ace/multiview-spray-ghost). [experiment]
// ace_multiview_ghost_probe: each flags room's clears named once a second, and every 60 frames a pair of frames
// copied on the GPU (exact states only, never in a render pass) and compared on a thread of its own ("d3d12
// multiview: ghost probe: ..." lines). ace_multiview_ghost_bisect: from the first flags pass, one switch changed at a
// time, 20 s a phase (ghost_probe_logic.h ghost::Phase; "d3d12 multiview: ghost bisect: ..." lines). The candidate
// fixes: ace_multiview_flags_whole_clear (a widened flags pass's rooms cleared whole at its first draw each frame; a
// DSV or UAV rect clear of a flags room made whole) and ace_multiview_flags_two_viewports (a widened flags pass keeps
// the game's two viewports, the four only around its focus draws).
void set_ghost_probe(bool on);
void set_ghost_bisect(bool on);
void set_flags_fixes(bool wholeClear, bool twoViewports);
void set_ghost_phase_test(int phase);  // (the tests: the bisect's phase forced, -1 none)
void set_four_around_test(bool off);   // (the tests' control: a two-viewport flags pass's focus draws get no four)
struct GhostCounts {
    uint64_t wholeClears = 0, dsvWhole = 0, uavWhole = 0, twoVpPasses = 0, probes = 0, shots = 0;
    uint64_t slice0Ours = 0,
             slice0Game = 0;  // the probe's audit: our writes to slice 0 of a room; the game's we issued
};
GhostCounts ghost_counts();
// (the tests: a write of ours into subresource `sub` of `room` noted by the probe's audit, as a slice copy's would be)
void ghost_audit_test(ID3D12Resource* room, uint32_t sub);
void set_periphery_mip_twins(bool on);
struct PeripheryMipCounts {
    bool on = false;        // the twins carry the bias (the mod's opt-in, not taken out)
    float levels = 0;       // the eyes' bias now
    uint64_t twins = 0;     // twin pixel shaders made with the bias (rewritten or from the cache)
    uint64_t samples = 0;   // samples biased in the rewritten ones
    uint64_t without = 0;   // twins whose pixel shader refused the bias (made without it: the log says why)
    uint64_t eyeDraws = 0;  // split draws whose eyes the focus-flag twin drew
    // Twins whose biased pipeline D3D12 refused: made again without the bias, that failing too, and made without it
    // from the start (refused in an earlier launch: the twin cache remembers).
    uint64_t retried = 0, retryFailed = 0, skipped = 0;
};
PeripheryMipCounts periphery_mip_counts();
// (the tests) every biased twin's pipeline refused as if by D3D12 (`refuse`), and the unbiased retry on or off.
void twin_bias_refusal_for_tests(bool refuse, bool retry);
// What it did so far, and the last sample read (the tests read the samples pending now, after the GPU is idle).
struct FocusCullCounts {
    uint64_t cullPipes = 0, finalizePipes = 0, dispatches = 0, dual = 0, finalizes = 0, barriers = 0, copies = 0,
             skipped = 0, samples = 0, proofPass = 0, proofCheck = 0;
    bool off = false;
    uint32_t commands = 0, equal = 0, greater = 0, culled = 0;
    uint64_t gameInstances = 0, ourInstances = 0;
    std::vector<uint32_t> gameCounts, ourCounts;  // each command's instanceCount, the last sample's
    uint64_t splitDraws = 0, splitIndirect = 0, splitCulled = 0, splitBlocked = 0, flagTwins = 0;
    uint64_t dropped = 0, refollows = 0, setups = 0, setupsRefused = 0, setupsLetGo = 0,
             notCulled = 0;  // copies not made into ours (they didn't fit), followed buffers replaced
    // split focus ExecuteIndirects drawn from the game's, by why (CullLeft)
    uint64_t left[12] = {};
    uint64_t orderViolations = 0, suspendedNow = 0;  // (setups suspended now)
    uint64_t uavsKnown = 0;                          // compute pipelines whose UAV bindings were read
    uint64_t reflectedInline = 0, fixedViews = 0, ringViews = 0, eyesFrustums = 0, geometryMismatches = 0;
    uint64_t splitEyeMasks = 0;  // split draws whose focus views read the eye masks (no mask slot of ours to read)
    uint64_t oursBytes = 0;      // our buffers now
    uint64_t vramCull = 0;       // ... as the memory guard counts them (made through it)
    bool shed = false;           // the memory guard let them go (culling off until it restores)
    // The guard on our culled commands: finalizes of ours it checked, the times it found an instanceCount past the
    // visible instances' capacity (read back with the samples), setups refused for it; focus ExecuteIndirects whose
    // arguments didn't fit our commands (drawn from the game's).
    uint64_t guardRuns = 0, guardTrips = 0, guardRefused = 0, argsRefused = 0;
};
// Why a split focus ExecuteIndirect was drawn from the game's commands (FocusCullCounts::left): ours missing (or the
// list's events full), no finalize of ours recorded, our last recorded not whole, no vertex buffer at the instances,
// the setup not culled, suspended, no finalize of ours submitted yet, the last submitted not whole, not a culling's
// commands, focus culling off, the focus call not made (no focus constants, or the tests' control).
enum CullLeft : int {
    kLeftMissing,
    kLeftNoFinalize,
    kLeftIncomplete,
    kLeftNoVb,
    kLeftNotCulled,
    kLeftSuspended,
    kLeftNotSubmitted,
    kLeftSubmittedNotWhole,
    kLeftNotCulling,
    kLeftOff,
    kLeftNoFocusCall,
    kLefts
};
FocusCullCounts focus_cull_counts(bool readNow = false);
// Off for the rest of the process, `why` logged (a fail-safe: from here on every list records as the game asks; the room
// slices stay, the game's views addressing slice 0).
void fail_safe(const char* why);

enum Count : uint32_t {
    kRootsAppended,
    kRootsRefused,
    kRoomTextures,
    kTwinsMade,
    kTwinsRefused,
    kTwinsFromCache,
    kStereoPasses,
    kDoubledDraws,
    kDoubledIndirect,
    kPerEyeDraws,
    kStereoDrawsNoTwin,
    kCopiesNarrowed,
    kSliceClears,
    kViewSlotsFull,     // a game view of a room texture left single: our view slots full
    kFailSafe,          // 1 once the service failed safe
    kBarriersMirrored,  // a game barrier on a subresource of slice 0 mirrored to slice 1's
    kTwinsDropped,      // twins let go with the game's pipeline (released, or made again at its address)
    kRoomsDropped,      // room textures the game released
    kTwinBinds,         // a twin bound in place of the game's pipeline at a draw
    // Draws in a stereo pass not drawn into the focus views, by why:
    kNoTwinNotStereoVs,  // its vertex shader isn't a stereo one (one instance into viewport 0: ACE's tyres are)
    kNoTwinRootRefused,  // a stereo vertex shader, its root signature without our parameter (the 64-DWORD budget)
    kNoTwinNeverSeen,    // a pipeline made before our hooks or some way they don't see
    kNoTwinPending,      // its twin not made yet (the worker)
    kNoTwinRefused,      // its twin refused (the log names why)
    // The game's pipeline library (its PSO cache): loads that found the pipeline, loads that didn't (the game then
    // compiles it: a desc that differs from the stored one, e.g. its root signature with our parameter), pipelines made.
    kLibraryHits,
    kLibraryMisses,
    kPipelinesMade,
    kDebugPassesEnded,  // a twinned pass into the debug source ended (its slice 1 copied)
    kCachedGiven,       // the game made a pipeline with its cached blob (D3D12_CACHED_PIPELINE_STATE)
    kCachedRefused,     // ... and D3D12 refused it (a blob made for another desc: the game then compiles it)
    kFramesHeld,        // frames whose focus views were held back (coverage gate: draws still waiting for twins)
    kSliceCopies,       // region copies between two room textures made for slice 1 too
    // F1b stage 1 (post): full-screen draws and dispatches made again on slice 1; passes into room textures kept
    // single (the log names why); veils resampled; passes left single for want of heap-tail slots; final-output copies.
    kPostDraws,
    kPostDispatches,
    kPostSingle,
    kVeilsResampled,
    kPostRingFull,
    kFinalCopies,
    // F1b stage 2 (per eye): per-eye draws made again into their eye's focus view; those waiting for their per-eye
    // twin (or refused one: the log names why); per-eye twins made.
    kPerEyeDoubled,
    kPerEyeWaiting,
    kPerEyeTwins,
    kSliceResolves,  // F1b (post): resolves between two room textures made for slice 1 too
    // F1b stage 3: upscaler inputs traced to their room texture (focus_source), and focus outputs handed back into slice
    // 1 (now or after the pass that moves the game's output into a room texture), or dropped (logged).
    kFocusSources,
    kHandBacks,
    kHandBacksDropped,
    kPerEyeUavKept,    // F1b stage 2: per-eye draws kept eye only, their shaders (or root signature) writing a UAV
    kVeilsMade,        // F1b stage 1: veil textures of ours made (again when the game's veil changed size or format)
    kVeilsRetired,     // ... retired (the game's veil released or changed)
    kHandsRead,        // F1b stage 3: hand-backs read in place of the game's output by the pass made again on slice 1
    kSliceProbes,      // F1b stage 1: slice probes read (slice 0 unchanged by our doubled dispatch, slice 1 its own)
    kSliceProbeFails,  // ... that found slice 0 changed (stage 1 then off for the session)
    kPostHeld,         // frames whose focus image was held: last frame's post wasn't whole (the log names why)
    kFocusCopies,      // F1b stage 3: focus views copied out of slice 1 for the mod's upscaler (focus_copy)
    kFocusAa,          // focus views anti-aliased by FSR and handed back (focus_aa)
    kFocusAaResets,    // ... their histories reset (a first frame, a size or density change, a box jump, the game's)
    // Focus textures (Options::focusTextures): sets of them made (a set: one per room of the atlas), sets made past the
    // memory guard (the mod's notice: "may stutter"), creations that failed (slice 1's capped size used instead).
    kFocusTexturesMade,
    kFocusTexturesPastGuard,
    kFocusTexturesFailed,
    kFocusUpscaled,      // focus views upscaled by focus AA from a smaller drawn size (Geometry::renderScale below 1)
    kGameMsaaResolves,   // the game's own MSAA resolve dispatches seen (msaa_resolve_seen: its MSAA running now)
    kFocusFsrPastGuard,  // focus AA's FSR contexts made past the memory guard (AMD's query over what it allows)
    kCounts
};
uint64_t count(Count which);

// Our hooks' time on the game's threads until the first frame (logged there), by kind. Pipelines, root signatures and
// resources: ours apart from D3D12's (the call passed on); views and command lists: ours with D3D12's own (at most).
enum HookKind : uint32_t { kHookPipelines, kHookRoots, kHookResources, kHookViews, kHookLists, kHookKinds };
struct HookTime {
    uint64_t calls = 0, threads = 0;
    double oursMs = 0, d3d12Ms = 0, slowestMs = 0;
};
HookTime hook_time(HookKind kind);
void hook_timing(bool always);  // timed after the first frame too (the tests)

// ---- the pieces, for the tests ----

// The root signature `blob` with one root CBV appended (b`reg` space`space`, visibility all). False with `why`: not
// readable, over 64 DWORDs with it, or the space already used.
bool append_root_cbv(const void* blob, size_t size, uint32_t reg, uint32_t space, std::vector<uint8_t>& out,
                     uint32_t& index, std::string& why);
// The same, and when `maskSpace` (focus screen masks) a descriptor table after it: 8 SRVs at t0 space `maskSpace`, pixel
// stage, volatile; `maskIndex` its parameter, UINT32_MAX when it didn't fit (the space used, or the budget: logged by
// the caller, that root signature's twins then read no masks).
bool append_root_params(const void* blob, size_t size, uint32_t reg, uint32_t space, uint32_t maskSpace,
                        std::vector<uint8_t>& out, uint32_t& index, uint32_t& maskIndex, std::string& why);

// The twin's two shaders (dxil_rewrite), from the disk cache when there.
struct TwinShaders {
    std::vector<uint8_t> vs, ps;  // ps empty: the game's PS stays (none, or one that doesn't read SV_Position)
    bool fromCache = false;
    std::string why;  // refused: the reason
    // Focus screen masks: the reads rewritten, a producer's reads mapped (its SRV bindings, space << 16 | register)
    std::vector<dxil::MaskRead> maskReads;
    bool producer = false;
    std::vector<uint32_t> producerMapped, producerUnmapped;
    std::string producerWhy;  // a producer found but not mapped: why (its per-eye twin stays a plain one)
    // Texture detail per view (mipBias): its pixel shader carries the bias (false: refused, `biasWhy` says why, and
    // the twin made without it), and the samples it biased (0 from the cache).
    bool biased = false;
    int biasedSamples = 0;
    std::string biasWhy;
    // Screen tiles (dxil Options::screenTiles, the pixel shader twins of a session with live eyes): its lookups
    // rewritten, left (why) and pixel / 16 values that aren't lookups; tileRefused: the rule's rewrite failed and the
    // twin was made without it (why). Also from the cache (a sidecar file beside the shaders).
    int tileLookups = 0, tileLeft = 0, tileStray = 0;
    std::string tileWhy, tileRefused;
    // Screen reads (dxil Options::screenReads, the same sessions): reads rewritten (moved: past pos / size), left
    // (a form the rule doesn't know), looked alike, not at the position, why; readsRefused as tileRefused. Also from
    // the cache (a sidecar file).
    int readsLive = 0, readsMoved = 0, readsLeft = 0, readsAlike = 0, readsNotAtPos = 0;
    std::string readsWhy, readsRefused;
    std::vector<dxil::MaskRead> readsAt;  // (where each rewritten read's index is: buffer, register, component)
    // The sky eye fix (dxil Options::skyEye): the samples at the eye's screen UV remapped per eye (0: none, skyWhy
    // says why); skyRefused as tileRefused. Also from the cache (a sidecar file).
    bool volumeRead = false;
    int skySamples = 0;
    int skyOwnHandles = 0;  // (the sky own map: its handles that look up the right eye's index)
    std::string skyWhy, skyRefused;
};
// perEye: a per-eye pipeline's twin (kPerEyeToPair, its pixel shader's focus view from viewport 1; F1b stage 2).
// screenMasks: the pixel shader's focus screen masks rules too (dxil screenMasks; a per-eye one maskProducer too), what
// they did in its mask fields (also from the cache: a sidecar file beside the shaders).
// (the tests) a pixel shader rewrite made to fail whenever it runs with a rule: bit 0 the screen-read rule, 1 the
// tile rule, 2 the mip bias, 3 every rewrite, 4 the sky eye rule; 0 off
void twin_rule_faults_for_tests(uint32_t bits);
TwinShaders twin_shaders(const D3D12_SHADER_BYTECODE& vs, const D3D12_SHADER_BYTECODE& ps, uint32_t space, uint32_t reg,
                         const std::wstring& cacheDir, bool perEye = false, bool screenMasks = false,
                         bool focusFlag = false, bool mipBias = false);
// The cache's file stem: both containers' hashes, the twin rewrite's version (raise kTwinRewriteVersion with every change
// to the twin transforms: the old files are then never read) and a hash of the options the rewrite runs with.
inline constexpr uint32_t kTwinRewriteVersion = 7;  // (7: mask reads scaled by rows 3.w, 5.w)
// mipBias: the pixel shader's per-view mip bias (its own files; without it the names stay as they were).
std::string twin_cache_key(const D3D12_SHADER_BYTECODE& vs, const D3D12_SHADER_BYTECODE& ps, uint32_t space,
                           uint32_t reg, uint32_t version = kTwinRewriteVersion, bool perEye = false,
                           bool screenMasks = false, bool focusFlag = false, bool mipBias = false);
bool is_stereo_vs(const D3D12_SHADER_BYTECODE& vs);  // reads SV_InstanceID, writes SV_ViewportArrayIndex

}  // namespace simqvfr::mv12
