// Assetto Corsa's mod: stage W0 of its QVFR, "widened MSAA buffers only" (mod_w0_logic.h). The layer offers the game the
// periphery's eye size (qvfr_focus_own_targets) and the game renders each eye exactly as it natively would at that size;
// the core creates the game's eye-size multisampled textures wider (SqvfrHost::texture_widen, armed here at each
// views_offered), and nothing is drawn into the room yet: the headset shows the eyes as the game drew them.
//
// What W0 does at the draws: a pixel shader that asks a widened multisampled texture its size (the game's depth copy,
// PS_361: resinfo x TEXCOORD, ldms) is swapped for its MS-dims twin (the service's kMultiViewMsDimsTwin) with the asked
// size in its constant buffer row (MultiViewPixelConstants at pixel slot 9), and put back after the draw. A pixel shader
// the service never saw made (no kMultiViewShaderSeen: made before the game's device was adopted, so no twin can exist)
// that reads a widened multisampled texture reads an asked-size copy of it instead (mod_asked_copy.h; ac_unseen_copy),
// the game's view put back after the draw. Every eye-size multisampled texture is widened, whatever its bind flags
// (ac_widen_any_bind: CSP's shader-read-only copy of the depth, refreshed by CopyResource, too). The game's copies and
// resolves are observed (SqvfrD3D11Observers::copy, resolve_replace): one between a widened texture and one of the asked
// size, which D3D11 drops, is done by W0 on the eye's part (mod_asked_copy.h copy_part / resolve_part; ac_copy_fix), or
// said as one that can't be (a destination no draw can write); each distinct one said once, counted in the summary and
// the verdict. Everything else observes and logs: the live eye tracker (mod_tracker.h) says
// where the eyes' scene parts, side passes and posts are; the log says what was widened, that the eyes' viewports stayed
// the game's, the twins' share of the scene draws, the unseen readers and their copies, cbCamera's screen size, and once
// per session the verdict; self-checks compare the game's depth copies (the mid-scene one the soft particles read, the
// post's) with the multisampled depth's eye part, with a negative control and, for the mid-scene one, a grid read back
// (a minimum contrast before judging, and a squeeze detector: the copy against the eye's depth squeezed to asked/real of
// its width); ac_save saves eye 0's final at the ac_probe_at frames.
//
// What the mid-scene depth copy's shader is fed (0.3.5): at its draw on the check and ac_save frames (and the post's
// depth copy's), the bound pixel shader's marks and each bound constant buffer's first 64 bytes (a GPU copy read back
// frames later), the real width, the asked one, their reciprocals and ratio flagged. Custom Shaders Patch's generic
// region reader (its PS_14264: (TEXCOORD * gRegion.zw + gRegion.xy) * gSize, Load) takes the texture's size from its
// constants, not from the texture: fed the real width, it reads the eye squeezed. ac_depth_copy_fix (default on): every
// frame, a draw of the mid-scene copy's shape (a full-screen draw into an eye-size R32_FLOAT x1 target in an eye's scene
// part) whose pixel shader the service saw (no MS-dims mark: not the twin's case; not unseen) reading a widened
// multisampled texture has its constants read once (per shader); when they hold the REAL width, the draw reads a
// STRETCHED copy of the eye's part (mod_asked_copy.h: the eye's part over the whole real width, per sample, nearest), so
// "TEXCOORD * real width" lands on the right eye texel; the asked width: nothing needed; neither: nothing done.
//
// The stretch by measurement (0.3.6, ac_stretch_measure, the default): the headset showed the mid-scene copy squeezed
// with neither width in its pixel shader's constants and GetDesc not the leak (the mechanism unknown: its vertex shader?
// a size encoded otherwise?). So the trigger is the squeeze itself, measured on each candidate pass's output
// (mod_w0_logic.h "Stretch candidates": a plain full-screen draw in an eye's scene part or post into an eye-size
// single-sampled target whose seen, unmarked pixel shader reads a widened multisampled texture; keyed by its pixel and
// vertex shaders, its target's format and its widened sources): 1:1 -> left alone; squeezed -> its draws read the
// stretched copy of each widened source, measured again: 1:1 -> verified, else the stretch off again (CHECK). One line per
// candidate (its shaders' hashes and the service's facts about their bytecode, what it reads) and per judgement; the
// constants of both stages (one line per buffer: floats and int32s, size-like values flagged) and both stages' shader
// resources dumped at its first measured draw and on the check frames. ac_dump_shaders (ini only) has the core write
// every shader's bytecode to the captures folder's shaders\ for offline study.
//
// The repair in the shader (0.3.7, ac_sample_scale, the default): the dumped shaders showed the squeezed candidates
// declare the widened source as a plain Texture2D and sample it at TEXCOORD (a multisampled view read through a
// Texture2D declaration is a 2D texture of the REAL width), and the undecided one doesn't declare the widened source at
// all. With the core's sample-scale twins and resource records on: a candidate measured squeezed whose sources its pixel
// shader samples through a Texture2D declaration draws with its sample-scale twin (each source's row asked / real in
// MultiViewPixelConstantsScaled at pixel slot 9: the asked texture's texel coordinates, exact, no copy), measured again;
// not 1:1 -> the stretch takes over as before. A candidate whose widened sources its pixel shader declares none of is
// NOT READ (never measured; it can't be a copy of them). ac_sample_scale 0: 0.3.6's stretch alone.
//
// 0.4.0: the mid-scene depth check takes the pass in whichever eye draws it first in a check frame, and a check its grid
// couldn't judge (a depth too uniform at that moment) is tried again 30 scene frames on (at most 20 times a session); the
// grid judges a low-contrast depth (a cockpit's raw depth near 1) when 1:1 and squeezed are told apart. Stage W1 (the
// second view into the room, ac_w1) lives in this class too, its code in mod_w1.cpp (mod_w1_logic.h says what it does).
//
// 0.5.0: stage W2 (ac_w2; mod_w2.cpp, mod_w2_logic.h): W1's second view drawn with the focus view's camera into a viewport
// of the focus view's size in the room, its final picture a colour transfer of the eye's own post, and the four views
// handed to the core's compositor (qvfr_views_atlas_rects, the record by qvfr_take_frame).
//
// 0.6.0: stage W3 (ac_w3; mod_w3_logic.h, its code in mod_w2*.cpp): the box follows the core's every frame (the gaze,
// converged by the scene depth), taken once a frame for both eyes and recorded as drawn; the focus view's size follows
// the headset menu live inside a room sized once for the menu's largest within a VRAM cap; W3's compares (8-bit steps at
// the eye's density, low-passed, and the seam across the box's edge), the W2 numbers kept for reference.
//
// Threads: the observers run on the game's render thread (its immediate context) and own the frame's state; the OpenXR
// calls (settings, offered, attach/detach under the hooks' install, frame_end) touch atomics only, or the host's
// thread-safe entries.
#pragma once

#include <atomic>
#include <map>
#include <chrono>
#include <memory>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <d3d11.h>

#include "mod.hpp"
#include "mod_api.h"
#include "mod_asked_copy.h"
#include "mod_layout_probe.h"
#include "mod_tracker.h"
#include "mod_release_logic.h"
#include "mod_w0_logic.h"
#include "mod_w1_logic.h"
#include "mod_w2_logic.h"
#include "mod_w3_logic.h"
#include "mod_w4_logic.h"
#include "mod_w5_logic.h"
#include "mod_gate_logic.h"
#include "mod_mask_draw.h"
#include "mod_fg_probe_logic.h"
#include "mod_fgen_draw.h"
#include "mod_fgen_logic.h"
#include "mod_jitter_logic.h"
#include "mod_player_logic.h"
#include "mod_upscale_logic.h"
#include "mod_cars_live_logic.h"
#include "mod_upscale_measure.h"
#include "mod_upscale_watch_logic.h"
#include "mod_stall_logic.h"
#include "mod_cars_logic.h"
#include "mod_look_logic.h"
#include "mod_draw_memo.h"
#include "mod_fence_draw.h"
#include "mod_fence_logic.h"
#include "mod_resolve_draw.h"
#include "mod_resolve_logic.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11DeviceContext1;
struct ID3D11Buffer;
struct ID3D11Texture2D;
struct ID3D11PixelShader;
struct ID3D11VertexShader;
struct ID3D11ShaderResourceView;
struct ID3D11RenderTargetView;
struct ID3D11ClassInstance;
struct ID3D11InputLayout;
struct ID3D11Query;
struct ID3D11DepthStencilView;
struct ID3D11ComputeShader;
struct ID3D11UnorderedAccessView;
struct ID3D11SamplerState;

namespace acmod {

class W0 {
public:
    explicit W0(const SqvfrHost* host) : host_(host) {}
    W0(const W0&) = delete;
    W0& operator=(const W0&) = delete;

    void configure(const W0Settings& settings) { settings_ = settings; }
    const W0Settings& settings() const { return settings_; }
    // The scene frames to save eye 0's final at (ac_probe_at's, with ac_save).
    void save_at(const std::vector<uint64_t>& frames) { saveAt_ = frames; }
    // QVFR started (qvfr_start): the launch's layout, for the room.
    void started(const LayoutScales& layout);
    bool active() const { return started_.load() && !off_.load(); }
    // views_offered (each session): the eye size; the widening rule armed (or cleared with ac_widen 0). A line.
    std::string offered(uint32_t width, uint32_t height);
    // The session's device and context (AddRef'd by the caller; kept until detach). Before the hooks go in.
    void attach(ID3D11Device* device, ID3D11DeviceContext* context);
    // After the hooks are out: the session's objects let go.
    void detach();
    void frame_end();
    void fault(const char* where);

    // The probe's view (render thread, between the observers): the frame W0 is in (its first call of a new frame
    // finishes the one before), what the tracker decided for the pass bound now, and the last finished frame's eyes.
    void sync(void* context);
    uint64_t frame() const { return current_; }
    std::string pass_note() const;
    std::string frame_note(uint64_t frame) const;

    // The observers' work (render thread).
    void on_targets(void* context, uint32_t count, void* const* rtvs, void* dsv);
    void on_clear_depth(void* context, void* dsv, uint32_t flags);
    void on_clear_target(void* context, void* rtv);
    // `entry` (SQVFR_D3D11_*), `count` and `instances`: the draw's (the mid-scene check knows a full-screen pass by them).
    void on_draw(void* context, int32_t entry = SQVFR_D3D11_DRAW, uint32_t count = 0, uint32_t instances = 1);
    // The game's copies (SqvfrD3D11Observers::copy) and resolves (resolve_replace): true when W0 did it itself on the
    // eye's part (a copy or resolve between a widened texture and one of the asked size, which D3D11 drops).
    bool on_copy(void* context, const SqvfrCopyCall* call);
    bool on_resolve_replace(void* context, void* dst, uint32_t dstSub, void* src, uint32_t srcSub, uint32_t format);
    // `entry` (SQVFR_D3D11_*), `count` and `start`: a plain Draw's own (the negative control draws it again).
    void on_draw_after(void* context, int32_t entry, uint32_t count, uint32_t start);
    void on_clear_state(void* context);
    void on_viewports(void* context, uint32_t count, const void* in);
    void on_resolve(void* context, void* dst, void* src);

    // ---- W1 (mod_w1.cpp): the second view into the room, the eye's own camera ----
    void configure_w1(const W1Settings& settings) { w1Settings_ = settings; }
    const W1Settings& w1_settings() const { return w1Settings_; }
    // The core's draw_replace (only installed with ac_w1): true when W1 drew the draw itself (instancing's doubled
    // draw, the state set in on_draw), the game's call then not passed on.
    bool on_draw_replace(void* context, int32_t entry, const SqvfrDrawCall* call);
    // ExecuteCommandList (only observed with ac_w1): NVIDIA's two views off before the game's list runs.
    void on_execute(void* context);

    // ---- W5 (mod_w5.cpp, mod_w5_logic.h): instancing ready for the headset (the redraw, the census, the A/B) ----
    void configure_w5(const W5Settings& settings) { w5Settings_ = settings; }
    const W5Settings& w5_settings() const { return w5Settings_; }

    // ---- W2 (mod_w2*.cpp): the focus view in the room, its picture by a colour transfer, the four views composed ----
    void configure_w2(const W2Settings& settings) { w2Settings_ = settings; }
    const W2Settings& w2_settings() const { return w2Settings_; }
    // qvfr_start's focus box shares (of each eye's tangent width and height).
    void w2_start(double focusFraction, double focusFractionY);
    // The core's threads (xrLocateViews): the views as the game gets them, the box centre, the convergence's aim.
    void w2_note_views(const SqvfrView* views, uint32_t count);
    void w2_set_gaze(const float (&tan)[2][2], const int32_t (&valid)[2], bool sample);
    void w2_set_aim(const float (&tan)[2], bool valid);
    // xrEndFrame (the core's compose; on the thread the game draws on): the record (`take` false: the latest, not taken)
    // and the atlas of the four views (null: nothing composed this frame).
    bool w2_take_frame(SqvfrViews4Frame& frame, bool take);
    void* w2_atlas(void* const (&eyes)[2], const int32_t (&rects)[2][4], float (&uv)[4][4]);
    // The atlas's cell (0.9.1, the core's qvfr_target_sizes: each view's region fits one; 0 x 0 before the first atlas):
    // the core's focus_layer takes an atlas two cells wide and high as a scene frame and sizes its swapchain from it.
    void w2_atlas_cell(int32_t (&cell)[2]) const {
        cell[0] = w2AtlasCell_[0].load();
        cell[1] = w2AtlasCell_[1].load();
    }
    double w2_fixation_m();
    int32_t w2_multi_view() const;

    // ---- W3 (mod_w2.cpp, mod_w2_results.cpp, mod_w3_logic.h): the box following, live sizes, W3's compares ----
    void configure_w3(const W3Settings& settings) { w3Settings_ = settings; }
    const W3Settings& w3_settings() const { return w3Settings_; }
    // Live (the core's live settings, after xrEndFrame): the box's shares, the focus view's scales of the native eye,
    // and the mod's live switches (ac_w3_follow, ac_w2_residual), read by the mod from its settings.
    void w3_set_box(double focusFraction, double focusFractionY);
    void w3_set_focus_scales(double focus, double focusHeight);
    void w3_set_live_switches(int follow, long long residualPercent);

    // ---- W4 (mod_w4.cpp, mod_w4_logic.h): the focus picture by the game's own post, replayed ----
    void configure_w4(const W4Settings& settings);
    const W4Settings& w4_settings() const { return w4Settings_; }
    // After any draw went on (SqvfrD3D11Observers::draw_call_after, installed with ac_w4): an eye post's pass of a known
    // role recorded; after the tone pass and the final, the focus view's replay.
    void on_draw_call_after(void* context, const SqvfrDrawCall* call);
    // Live (the mod's page in the headset menu, after xrEndFrame): ac_w4 off shows W3's transfer again, on the replay
    // (only where the session started with ac_w4 1: the observer it needs goes in at the session's start). -1: as is.
    void w4_set_live(int on);

    // ---- 0.9.5: the focus mask (mod_mask.cpp, mod_mask_logic.h), the gate's lines and the cost (mod_gate.cpp) ----
    // The core's threads (qvfr_set_focus_mask, at launch and live): the shape, the margin, on or off.
    void mask_set(bool on, const SqvfrFocusArea& area, int32_t marginTexels);
    // ... and the part of the box the headset shows (qvfr_set_focus_visible), folded into the area asked for.
    void mask_set_visible(const float (&visible)[4]);
    // The off-test launch (qvfr_off_test at the start): the game drawn as stock, W0 only observing it to time its eyes'
    // scene parts and its render thread (the cost's stock numbers, kStockFile). Before the session's attach.
    void measure_stock();
    bool stock() const { return stock_.load(); }
    // [experiment] qvfr_off_test=N: from N s on, QVFR passes through for the rest of the session (as a give-up).
    void off_test_running();

    // ---- 0.9.5: the frame generation probe (mod_fg_probe.cpp, mod_fg_probe_logic.h; ac_fg_probe, off by default) ----
    void configure_fg(bool on) { fgOn_ = on; }
    bool fg_on() const { return fgOn_; }
    // The thread an OpenXR entry came on (any thread): 0 the frame's end (frame_end), 1 a locate (qvfr_note_views).
    void fg_thread(int which);
    // ---- 0.9.6: the jitter-follow probe (mod_jitter.cpp, mod_jitter_logic.h; ac_jitter_probe, off by default) ----
    void configure_jitter(bool on) { jitterOn_ = on; }
    bool jitter_on() const { return jitterOn_; }
    // qvfr_jitter_views (the core's locate thread): inside the window, the located FOV moved by the phase's offset.
    void jitter_views(SqvfrView* views, uint32_t count);
    // The game's buffer writes (the update and unmap observers, installed with the probe on).
    void on_update(void* resource, const void* box, const void* data);
    void on_unmap(void* resource);

    // ---- 0.9.8: frame generation's inputs (mod_fgen.cpp, mod_fgen_logic.h, mod_fgen_draw.h; ac_framegen, off) ----
    // The settings and what the core offers (sqvfr::framegen_wanted, sqvfr::vectors_offered), after configure_w2.
    void configure_fgen(const FgenSettings& s, bool wanted, bool offered);
    // framegen_caps (any thread): vectors and depth for the four views this launch.
    bool fgen_caps() const { return fgenCaps_.load(); }
    // framegen_view (xrEndFrame, the game's thread): view `view`'s inputs made for the frame being submitted.
    bool fgen_view(int32_t view, SqvfrFramegenView& out);
    // 0.9.9, the UI mask (mod_fgen.cpp; ac_fg_ui_mask, default 1 with ac_framegen). qvfr_ui_mask (xrEndFrame, right after
    // the atlas, the game's thread): this frame's mask laid out as the atlas, or null.
    void* fgen_ui_mask();
    // framegen_caps' uiMask (any thread): the HUD's draw recognised this session, the mask being made.
    bool fgen_ui_caps() const { return uiCaps_.load(); }
    // The hooks take draw_call_after for it (the launch's settings).
    bool fgen_ui_wanted() const { return fgenCaps_.load() && fgenSettings_.uiMask; }

    // ---- 0.9.11: the upscaler service (mod_upscale.cpp, mod_upscale_logic.h; ac_upscale, ini only, off by default) ----
    // The settings and what the core offers (sqvfr::upscale_offered, sqvfr::vectors_offered), after configure_w4.
    void configure_upscale(const UpscaleSettings& s, bool offered, bool vectors);
    // The hooks take draw_call_after for it (the launch's settings).
    bool upscale_wanted() const { return upWanted_; }

    // ---- 0.9.22: the player's features (mod_player.cpp, mod_player_logic.h) ----
    // The developer keys [mod_ac] sets ("key=value") and how many of the player's own settings it sets: the surface gate.
    void configure_surface(const std::vector<std::string>& devKeys, int settings) {
        surface_.devKeys = devKeys;
        surface_.settings = settings;
    }
    // 0.9.24: what the launcher's one-time reset turned off ([launcher] switches_reset_ac_did; empty: not said).
    void configure_reset_did(const std::string& did) { resetDid_ = did; }

    // ---- 0.9.13: the look probe (mod_look.cpp, mod_look_logic.h; ac_look_probe, ini only, off by default) ----
    void configure_look(const LookSettings& s) { lookSettings_ = s; }
    // ac_w4_check_resolve 1 (ini only, the control of 0.9.13's W4 check): the check replays the game's resolve even where
    // the eye was upscaled in place (unlike pictures: the 0.9.12 check).
    void configure_w4_check_resolve(bool on) { w4CheckResolve_ = on; }
    // ac_w4_side_whole 1 (ini only, the control of 0.9.13's side-input crop): a replayed pass's screen-space side inputs
    // bound whole, as 0.9.12 did.
    void configure_w4_side_whole(bool on) { w4SideWhole_ = on; }
    bool look_on() const { return lookSettings_.on; }
    // ---- 0.9.17: the fence measure and plain QVFR's cycle (mod_fence.cpp, mod_fence_logic.h;
    // ac_qvfr_ab, ini only) ----
    void configure_fence(const FenceSettings& s) { fenceSettings_ = s; }
    // The dispatch observer (installed with the probe on only): a compute dispatch reading or writing a widened texture.
    void on_dispatch(void* context);
    // ---- 0.9.18: the resolve watch (mod_resolve_watch.cpp, mod_resolve_logic.h; ac_resolve_watch, ini only) ----
    void configure_resolve(const ResolveSettings& s) { resolveSettings_ = s; }
    bool resolve_watch_on() const { return resolveSettings_.watch; }
    // The watch's device calls (the map and update observers, installed with ac_resolve_watch).
    void on_map(void* context, void* resource, uint32_t type);
    void on_update_call(void* context, void* resource);

  private:
    struct PsInfo {
        bool seen = false;         // the service saw it made (kMultiViewShaderSeen)
        bool identified = false;   // carries kMultiViewShaderIdentity (its hash and facts below)
        uint64_t hash = 0;
        uint32_t facts = 0;
        bool marked = false;       // asks a multisampled texture its size (kMultiViewMsDimsRegisters)
        uint32_t registers[4] = {};
        ID3D11PixelShader* twin = nullptr;  // its MS-dims twin (a reference held while cached)
        bool positionTwin = false;          // has a pixel-position twin (reads SV_Position)
        // 0.3.7: the texture registers it declares (kMultiViewShaderResources; `resourcesKnown` false: not recorded),
        // those it samples through a Texture2D declaration (kMultiViewSampleScaleRegisters) and its sample-scale twin.
        bool resourcesKnown = false;
        uint32_t declared[4] = {};
        uint32_t scaleRegisters[4] = {};
        ID3D11PixelShader* scaleTwin = nullptr;  // a reference held while cached
        ID3D11PixelShader* posTwin = nullptr;    // W1: its pixel-position twin (a reference held while cached)
    };
    struct VsInfo {
        bool twin = false;  // the backend's vertex twin
        bool seen = false;  // the service saw it made (kMultiViewShaderSeen)
        bool identified = false;
        uint64_t hash = 0;
        uint32_t facts = 0;
        // W1: both twins (references held while cached; dropped with the cache).
        ID3D11VertexShader* nvTwin = nullptr;
        ID3D11VertexShader* instTwin = nullptr;
    };
    struct Widened {
        bool known = false, widened = false;
        uint32_t askedW = 0, askedH = 0, w = 0, h = 0, format = 0, samples = 0;
    };
    // A stretch candidate's widened multisampled source: its slot, its texture (compared only), sizes and view.
    struct StretchSource {
        uint32_t slot = 0;
        const void* resource = nullptr;
        Widened w;
        uint32_t viewFormat = 0;
        bool scalar = false;  // read for one value a texel (a depth, one channel): judged by sample 0 and the average
    };
    struct Candidate {
        uint32_t id = 0;
        const void* ps = nullptr;  // compared only
        const void* vs = nullptr;
        uint32_t targetFormat = 0;
        StretchSource sources[4];
        uint32_t nSources = 0;
        StretchState state = StretchState::Undecided;
        uint32_t tries = 0;        // measures in this state
        uint64_t nextFrame = 0;    // the frame (current_) it may be measured again from
        bool inFlight = false;     // a measure read back is pending
        bool dumped = false;       // its constants and resources dumped (at its first measured draw)
        uint64_t draws = 0, stretchedDraws = 0;
        std::string what;          // its pass, target and sources, for its lines
        // 0.3.7: its sources are all sampled through a Texture2D declaration and its pixel shader has a sample-scale
        // twin (squeezed -> Rescaled); draws with the twin bound.
        bool rescalable = false;
        uint64_t scaledDraws = 0;
    };
    struct MeasureRead {
        ID3D11Texture2D* staging[2] = {};
        uint32_t w = 0, h = 0;
        uint64_t frame = 0;
        uint32_t candidate = 0;  // its id
        uint32_t session = 0;
        bool sample0 = false;
        StretchState during = StretchState::Undecided;
        unsigned long long sceneFrame = 0;
    };
    struct CameraRead {
        ID3D11Buffer* staging = nullptr;
        uint64_t frame = 0;
    };
    // A game view swapped for its asked-size copy for one draw (put back in on_draw_after).
    struct UnseenSwap {
        uint32_t slot = 0;
        ID3D11ShaderResourceView* game = nullptr;
        ID3D11ShaderResourceView* copy = nullptr;
    };
    // An unseen reader, said once a session: its pixel shader (compared only) and slot.
    struct UnseenReader {
        const void* ps = nullptr;
        uint32_t slot = 0;
    };
    enum class Check { None, Mid, Post };

    void log(const std::string& line) const;
    void tick(ID3D11DeviceContext* context);
    void begin_frame(uint64_t frame, ID3D11DeviceContext* context);
    void finish_frame();
    void summary();
    Target describe(void* view, bool depth) const;
    Widened widened_of(void* resource);
    const PsInfo& ps_info(ID3D11PixelShader* ps);
    const VsInfo& vs_info(ID3D11VertexShader* vs);
    void dims_check(ID3D11DeviceContext* context);
    void unseen_reader(ID3D11DeviceContext* context, ID3D11PixelShader* ps);
    void note_writes(uint32_t count, void* const* rtvs, void* dsv);
    void save_pixel_slot(ID3D11DeviceContext* context);
    void restore(ID3D11DeviceContext* context);
    void restore_unseen(ID3D11DeviceContext* context);
    std::string pass_kind() const;
    // The self-checks: the pass's eye-size R32F copy just drawn (B) against the widened multisampled depth `msDepth`'s
    // sample 0 at the eye (A), each as grey in a texture of the mod's own, compared under `tag`.
    void check_before(ID3D11DeviceContext* context, ID3D11ShaderResourceView* midDepth);
    // The mid-scene depth copy, known by what it writes: eye 0's first side pass in its scene part drawing a full-screen
    // draw into an eye-size single-sampled R32_FLOAT target (on a check frame or an ac_save dust frame). `fallback`: a
    // multisampled depth view the pass reads, for A when W0's own view of the eye's depth can't be made.
    void mid_check_before(ID3D11DeviceContext* context, int32_t entry, uint32_t count, uint32_t instances);
    // W0's own shader view of the eye's multisampled depth (depthResource_), made at need; null when it can't be read.
    ID3D11ShaderResourceView* own_depth_view();
    // The ac_save dust frames: the eye's depth (A) and the mid-scene copy (B) as grey, saved.
    void save_mid(ID3D11DeviceContext* context);
    // A draw of the mid-scene depth copy's shape (any eye): a plain full-screen draw into an eye-size single-sampled
    // R32_FLOAT target, viewport 0,0 WxH, in the eye's scene part (a side pass).
    bool mid_copy_shape(int32_t entry, uint32_t count, uint32_t instances) const;
    // ac_depth_copy_fix: such a draw whose seen, unmarked pixel shader reads a widened multisampled texture: its
    // constants read once; fed the real width: the stretched copy bound for the draw (put back in on_draw_after).
    void depth_copy_fix(ID3D11DeviceContext* context, int32_t entry, uint32_t count, uint32_t instances);
    // ac_stretch_measure (mod_w0_stretch.cpp): a stretch candidate's draw: found or made, measured after it when due
    // (measure_after), its sources' stretched copies bound while it is Stretched or Verified (put back in on_draw_after).
    bool candidate_shape(int32_t entry, uint32_t count, uint32_t instances) const;
    void stretch_candidates(ID3D11DeviceContext* context, int32_t entry, uint32_t count, uint32_t instances);
    // A Rescaled / RescaleVerified candidate's draw (0.3.7): its pixel shader swapped for its sample-scale twin, each
    // widened source's row (asked / real) in the pixel slot's buffer (scaleCb_); put back in on_draw_after (restore).
    bool bind_scale_twin(ID3D11DeviceContext* context, ID3D11PixelShader* twin, const Candidate& c);
    // A full-screen pass into a single half-size target outside the measured candidates that samples a widened
    // multisampled texture through a Texture2D declaration (Custom Shaders Patch 0.3.2's half-size previous frame, read by
    // the windscreen's rain): its sample-scale twin bound, not measured. Each kind said once a session.
    void other_scale_reader(ID3D11DeviceContext* context, int32_t entry, uint32_t count, uint32_t instances);
    struct OtherScaleSaid {
        uint64_t ps = 0;
        int eye = 0;
        uint32_t w = 0, h = 0;
    };
    std::vector<OtherScaleSaid> otherScaleSaid_;
    void measure_after(ID3D11DeviceContext* context);
    bool make_measure_tools();
    void read_measures(ID3D11DeviceContext* context);
    void release_measures();
    Candidate* candidate_by_id(uint32_t id);
    std::string shader_names(const PsInfo* ps, const VsInfo* vs) const;
    // The bound pixel shader's marks, the viewport and scissor, and each bound PS constant buffer's first 64 bytes (a GPU
    // copy, read back by read_dumps frames later), under `label`. `ps` the game's pixel shader (the fix's verdict is
    // kept for it when `forFix`).
    // 0.3.6: the vertex stage's too (`vs`, or the bound one when null), one line per buffer (floats and int32s, size-like
    // values flagged: mod_w0_logic.h flag_values), and both stages' shader resources listed at once.
    void cb_dump(ID3D11DeviceContext* context, ID3D11PixelShader* ps, const std::string& label, bool forFix,
                 ID3D11VertexShader* vs = nullptr);
    void read_dumps(ID3D11DeviceContext* context);
    // The mid-scene check's grid (A, A squeezed, B at each point), right after the checked draw; read by read_grids.
    void grid_read(ID3D11DeviceContext* context);
    void read_grids(ID3D11DeviceContext* context);
    void mid_resolve();
    void mid_retry();
    CopySide side_of(void* resource) const;
    std::string side_text(const CopySide& s) const;
    std::string place_text() const;
    // One line per distinct copy (kind, both sides, outcome) a session, and the counts.
    void copy_seen(const char* kind, const CopySide& src, const CopySide& dst, CopyPlan plan, bool replacedOk,
                   const std::string& note);
    bool compare_copy(ID3D11DeviceContext* context, ID3D11ShaderResourceView* msDepth, ID3D11Resource* flat,
                      const char* tag);
    void self_check(ID3D11DeviceContext* context);
    void negative_control(ID3D11DeviceContext* context, int32_t entry, uint32_t count, uint32_t start);
    bool make_check_tools();
    bool check_textures();  // checkA_ / checkB_ (RGBA16F, the eye's size) and their targets, made at need
    void camera_copy(ID3D11DeviceContext* context);
    void read_cameras(ID3D11DeviceContext* context);
    void collect_results(ID3D11DeviceContext* context);
    void eye0_final_done(ID3D11DeviceContext* context);
    void release_caches();
    void clear_vs_cache();
    void clear_ps_cache();
    W0Tally tally() const;
    // 0.9.0: the health line (a player's launch: ac_checks 0), and the session's give-up (mod_release_logic.h): checked
    // at each scene frame's end; once given up, no second view and nothing composed until the session ends.
    std::string health() const;
    void give_up_check();
    // How the core's multi-view service saw the session's device (adopted, hooked at its creation, hooked late) and
    // what it saw made on it since (SQVFR_MVS_COUNT_SESSION_*).
    std::string device_note() const;
    // Why the eye targets aren't widened on an adopted device (adoption against the rule's first match).
    std::string not_widened_note() const;

    const SqvfrHost* host_;
    W0Settings settings_;
    std::vector<uint64_t> saveAt_;
    std::atomic<bool> started_{false}, off_{false};
    std::atomic<uint32_t> offeredW_{0}, offeredH_{0};
    LayoutScales layout_;
    bool layoutKnown_ = false;
    Room room_;
    std::atomic<bool> armed_{false};  // the rule set at the last views_offered

    // The session (attach/detach).
    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* context_ = nullptr;
    uint32_t sessions_ = 0;
    int64_t sessionQpc_ = 0;  // the session's start (attach)
    std::atomic<uint64_t> frame_{0};

    // ---- The render thread's own ----
    uint64_t current_ = UINT64_MAX;
    Tracker tracker_;
    BindKind boundKind_ = BindKind::None;
    void* boundRtv_ = nullptr;
    bool singleColourOnly_ = false;
    void* boundResource_ = nullptr;
    uint32_t boundFormat_ = 0, boundSamples_ = 0, boundW_ = 0, boundH_ = 0;
    bool drawnSinceBind_ = false;
    float lastVp_[4] = {};
    uint32_t lastVpCount_ = 0;
    // The eye's scene target and depth as the tracker sees them, and whether they are widened.
    void* sceneResource_ = nullptr;
    void* depthResource_ = nullptr;
    Widened sceneWide_, depthWide_;
    bool sceneSaid_ = false;
    std::vector<std::string> widenedSaid_;  // the widened textures seen, each said once per session
    // Eye 0's final (the eye-size 8-bit target its post's last 8-bit pass drew into).
    void* finalResource_ = nullptr;
    bool finalPending_ = false;
    // The MS-dims swap in flight (draw -> draw_after).
    bool swapped_ = false;
    ID3D11PixelShader* prevPs_ = nullptr;
    ID3D11ClassInstance* prevInstances_[16] = {};
    uint32_t prevInstanceCount_ = 0;
    ID3D11Buffer* prevCb_ = nullptr;
    uint32_t prevCbFirst_ = 0, prevCbCount_ = 0;
    ID3D11Buffer* dimsCb_ = nullptr;
    std::vector<uint8_t> dimsUploaded_;
    ID3D11ShaderResourceView* swapDepthSrv_ = nullptr;  // the widened depth the swapped draw reads (self-check)
    uint32_t swapRegister_ = 0;
    // The unseen readers' asked-size copies (ac_unseen_copy), the swaps in flight, and the readers said.
    AskedCopies copies_;
    std::vector<UnseenSwap> unseenSwaps_;
    std::vector<UnseenReader> unseenSaid_;    // (shader, slot) said once a session
    std::vector<const void*> unseenShaders_;  // distinct unseen pixel shaders that read a widened texture (the session's)
    std::string unseenKinds_;                 // their passes and resources, for the summary
    std::vector<std::string> skippedSaid_;
    bool marksSeen_ = false;  // the core marks the shaders it sees (SQVFR_MVS_MARK_SEEN): an unmarked one is unseen
    // The self-check in flight (on_draw -> on_draw_after): which, the widened depth the draw reads (a reference), and
    // whether the mod changed what the draw reads (a twin or a copy: the negative control draws it again without).
    Check check_ = Check::None;
    ID3D11ShaderResourceView* checkSrv_ = nullptr;
    bool checkChanged_ = false;
    bool midDone_ = false, postDone_ = false;  // this check frame's
    bool unseenDraw_ = false;                  // the draw in flight is an unseen reader of a widened texture
    bool dustPending_ = false;                // this frame is an ac_save dust frame (the mid-scene pass saved)
    bool midSave_ = false;                     // the checked draw's output saved after it (save_mid)
    std::string midReads_;                     // what the mid-scene pass reads (its multisampled views), for its line
    bool midOwnDepth_ = false;                 // A is W0's own view of the eye's depth (else the pass's own read)
    void* depthViewOf_ = nullptr;              // the depth resource depthSrv_ views (compared only)
    ID3D11ShaderResourceView* depthSrv_ = nullptr;
    bool depthSrvTried_ = false;
    ID3D11PixelShader* saveMs_ = nullptr;      // the dust saves' grey shaders (raw depth mapped for save_region)
    ID3D11PixelShader* saveFlat_ = nullptr;
    // The copies and resolves seen this session (each distinct one said once).
    std::vector<std::string> copySaid_;
    uint64_t copyNotSaid_ = 0;
    // Caches by object address, dropped when the service says shaders were made since (a new object may sit there).
    std::unordered_map<const void*, PsInfo> psInfo_;
    std::unordered_map<const void*, VsInfo> vsInfo_;
    LastLookup<PsInfo> psLast_;  // 0.9.7: the last lookup of each (forgotten with its cache)
    LastLookup<VsInfo> vsLast_;
    uint64_t psGeneration_ = UINT64_MAX, vsGeneration_ = UINT64_MAX;
    // The self-check's own objects.
    bool checkTried_ = false;
    ID3D11DeviceContext* deferred_ = nullptr;
    ID3D11VertexShader* checkVs_ = nullptr;
    ID3D11PixelShader* checkMs_ = nullptr;
    ID3D11PixelShader* checkFlat_ = nullptr;
    ID3D11Texture2D* checkA_ = nullptr;
    ID3D11Texture2D* checkB_ = nullptr;
    ID3D11RenderTargetView* checkArtv_ = nullptr;
    ID3D11RenderTargetView* checkBrtv_ = nullptr;
    ID3D11Texture2D* scratch_ = nullptr;  // the negative control's R32F (the game's draw again, without the copy)
    ID3D11RenderTargetView* scratchRtv_ = nullptr;
    bool selfCheckPending_ = false;
    // The checks' last outcomes (the process's): 0 not checked, 1 PASS, 2 FAIL (for the negative control: 1 the compare
    // failed as it must, 2 it passed: the check can't tell a squeezed copy there).
    int midResult_ = 0, postResult_ = 0, negResult_ = 0;
    bool cameraWanted_ = false;
    uint32_t selfChecks_ = 0;
    std::vector<CameraRead> cameraReads_;
    // The constant buffer dumps in flight: per bound slot a staging copy of the whole buffer and the range bound.
    struct CbDump {
        ID3D11Buffer* staging[2][14] = {};  // [0] the pixel stage's, [1] the vertex stage's
        uint32_t bytes[2][14] = {}, first[2][14] = {}, count[2][14] = {};
        uint64_t frame = 0;
        const void* ps = nullptr;  // compared only
        bool forFix = false;
        uint32_t realW = 0, askedW = 0, realH = 0, askedH = 0;
        unsigned long long sceneFrame = 0;  // the scene frame dumped (the lines come frames later)
        std::string head, label;
    };
    std::vector<CbDump> dumps_;
    // What each seen, unmarked pixel shader of the mid-scene copy's shape is fed (by address; cleared each session).
    std::unordered_map<const void*, SizeHint> sizeHint_;
    std::vector<const void*> fixSaid_;
    bool scaleDraw_ = false;     // the draw in flight is drawn by its sample-scale twin (0.3.7)
    ID3D11Buffer* scaleCb_ = nullptr;  // MultiViewPixelConstantsScaled for those draws
    std::vector<uint8_t> scaleUploaded_;
    bool stretchDraw_ = false;  // the draw in flight reads W0's stretched copy (ac_depth_copy_fix)
    bool stretchMeasured_ = false;  // ... because its squeeze was measured (ac_stretch_measure)
    uint64_t stretchDraws_ = 0, stretchCopies_ = 0;
    // Stretch candidates (ac_stretch_measure; the session's), the measure in flight, the reads pending, the tools.
    std::vector<Candidate> candidates_;
    uint32_t nextCandidate_ = 1;
    bool candidatesFullSaid_ = false;
    int measureCandidate_ = -1;                       // index of the draw in flight's candidate to measure after it
    ID3D11ShaderResourceView* measureSrv_ = nullptr;  // its primary source as the game bound it (a reference)
    bool measureSample0_ = false;
    uint64_t measureFrameCounted_ = UINT64_MAX;
    uint32_t measuresThisFrame_ = 0;
    std::vector<MeasureRead> measures_;
    bool measureTried_ = false;
    ID3D11PixelShader* measurePs_ = nullptr;
    ID3D11Buffer* measureCb_ = nullptr;
    ID3D11Texture2D* measureTex_[2] = {};
    ID3D11RenderTargetView* measureRtv_[2] = {};
    uint32_t measureW_ = 0, measureH_ = 0;
    // The grids in flight (the mid-scene check's and the ac_save frames').
    struct GridRead {
        ID3D11Texture2D* staging = nullptr;
        uint32_t w = 0, h = 0;
        uint64_t frame = 0;
        bool check = false;  // the self-check's (its outcome waits for it)
        uint32_t checkNo = 0, realW = 0, askedW = 0;
        unsigned long long sceneFrame = 0;
    };
    std::vector<GridRead> grids_;
    ID3D11PixelShader* gridPs_ = nullptr;
    ID3D11Buffer* gridCb_ = nullptr;
    ID3D11Texture2D* gridTex_ = nullptr;
    ID3D11RenderTargetView* gridRtv_ = nullptr;
    bool gridTried_ = false;
    // The mid-scene check's outcome waits for both its compare and its grid.
    int midCompare_ = -1;
    GridKind midGrid_ = GridKind::Unknown;
    bool midWaiting_ = false;

    // Counts: since the session's start (the verdict) and since the last summary.
    struct Counts {
        uint64_t sceneFrames = 0, sceneViewports = 0, sceneViewportsOther = 0, dimsDraws = 0, unhandled = 0;
        uint64_t sceneDraws = 0, sceneDrawsVsTwin = 0, sceneDrawsPsTwin = 0, sampledFrames = 0, resolvesWidened = 0;
        uint64_t sceneDrawsPsUnseen = 0, sceneDrawsVsUnseen = 0;  // in the sampled frames: shaders the service never saw
        uint64_t framesNoEyes = 0;
        // Unseen readers: their draws, the copies made, reused, skipped (a view not copied), not copied (ac_unseen_copy 0).
        uint64_t unseenDraws = 0, copies = 0, copiesReused = 0, copiesSkipped = 0, notCopied = 0;
        // The game's copies and resolves touching a widened texture: all, through with matching sizes, through as
        // D3D11 refuses them at any size (not the widening's doing), replaced, dropped; and those between eye-size
        // multisampled textures neither of them widened (through).
        uint64_t gameCopies = 0, gameCopiesThrough = 0, gameCopiesStockFail = 0, gameCopiesReplaced = 0,
                 gameCopiesFailed = 0, gameCopiesUnwidened = 0;
        double gameCopyMs = 0;  // the copy observer's own time (the replacements' issue included)
        double copyIssueMs = 0;  // the copies' CPU time (record, execute), inside checkMs
        double checkMs = 0;  // the draw observer's own time (the PS look-up, the swap, the copies)
        // Stretch candidates: draws reading a stretched copy, the copies made and reused, their CPU time to issue, the
        // measures issued (ac_stretch_measure).
        uint64_t stretchDraws = 0, stretchCopies = 0, stretchReused = 0, measures = 0;
        uint64_t scaleDraws = 0;  // draws swapped to their sample-scale twin (ac_sample_scale)
        double stretchIssueMs = 0;
        std::string lastOtherViewport, dimsPasses;
    } counts_, sinceSummary_;
    bool cameraRead_ = false;
    float cameraScreen_[2] = {}, cameraNearFar_[2] = {}, cameraAlt_[4] = {};
    bool verdictSaid_ = false;
    uint64_t sceneFramesTotal_ = 0;  // the process's
    uint64_t summaryFrame_ = 0;
    std::chrono::steady_clock::time_point summaryTime_{};
    uint64_t sampledLast_ = UINT64_MAX;
    uint64_t shapeChangesSaid_ = 0;
    bool faultSaid_ = false;
    std::atomic<bool> gaveUp_{false};  // 0.9.0: QVFR given up for this session (the render thread sets it)
    std::string gaveUpWhy_;            // (the render thread's; read by health on the same thread)
    // W0's mid-scene check, tried again when its grid couldn't judge (a depth too uniform at that moment).
    uint64_t midRetryAt_ = 0;  // the process's scene frame to try again at (0: none)
    uint32_t midRetries_ = 0;
    int midEye_ = -1;          // the eye whose pass the last mid-scene check took

    // ---- W1 (mod_w1.cpp) ----
    struct W1Counts {
        uint64_t sceneDraws = 0, doubled = 0, outside = 0, positionTwins = 0, positionNoTwin = 0, pixelUnknown = 0;
        uint64_t skips[static_cast<uint32_t>(W1Skip::Count)] = {};
        uint64_t toggles = 0, frames = 0;
        uint64_t clearsColour = 0, clearsDepth = 0;  // the game's clears of widened targets (the whole view: the room too)
        double cpuMs = 0;
        double gpuOn = 0, gpuOff = 0;
        uint64_t gpuOnFrames = 0, gpuOffFrames = 0;
    };
    // The GPU time of the eyes' scene parts in a timed frame (timestamps at each eye's depth clear and at its post's
    // first draw), read back frames later.
    struct W1Timing {
        ID3D11Query* disjoint = nullptr;
        // eye 0 start, end, eye 1 start, end; W2: eye 0's snapshot start, end, eye 1's, the atlas's start, end; W4 (10-17):
        // per tracker eye e at 10 + 4e: its tone pass's probe and replays start, end, its final's start, end
        ID3D11Query* ts[18] = {};
        bool stamped[18] = {};
        uint64_t frame = 0;
        bool on = true;  // the second view drawn in that frame
        int backend = 0; // W5: the backend that drew it (kW5Nvidia, kW5Instancing)
        bool ended = false;
        bool busy = false;  // begun, not read back yet
    };
    // The game's state a doubled draw changed, put back in on_draw_after.
    struct W1Saved {
        ID3D11VertexShader* vs = nullptr;
        ID3D11ClassInstance* vsInstances[16] = {};
        uint32_t vsInstanceCount = 0;
        float vp[6] = {};       // the one viewport (x, y, w, h, min, max)
        uint32_t scissorCount = 0;
        long scissors[16][4] = {};  // the game's scissor rects (D3D11_RECT: left, top, right, bottom)
        ID3D11Buffer* vsCb = nullptr;
        bool ps = false;        // the pixel shader swapped for its pixel-position twin
        ID3D11PixelShader* psShader = nullptr;
        ID3D11ClassInstance* psInstances[16] = {};
        uint32_t psInstanceCount = 0;
        ID3D11Buffer* psCb = nullptr;
        bool instanced = false; // drawn by instancing (draw_replace), with ...
        ID3D11InputLayout* layout = nullptr;      // the game's layout (a reference) and
        ID3D11InputLayout* layoutTwin = nullptr;  // its twin to bind around the doubled draw (raw: the layout holds it)
    };
    void w1_session_start();
    void w1_session_end();
    void w1_frame_begin(ID3D11DeviceContext* context);
    // Whether the targets just bound take the second view: an eye scene bind (colour and depth, or one of them) whose
    // every target is widened alike; the asked and real width.
    void w1_targets(uint32_t count, void* const* rtvs, void* dsv, BindKind kind);
    bool w1_candidate() const;
    // Before a draw (the end of on_draw): a scene draw gets the twin, two viewports and scissors, the remap and its
    // pixel shader's position twin (counted either way); any other draw turns NVIDIA's two views off first.
    void w1_before(ID3D11DeviceContext* context, int32_t entry);
    void w1_after(ID3D11DeviceContext* context);
    void w1_views_off(ID3D11DeviceContext* context);
    bool w1_views_on(ID3D11DeviceContext* context);
    W1Skip w1_vertex(ID3D11DeviceContext* context, ID3D11VertexShader* vs, ID3D11VertexShader*& twin, bool instanced);
    W1Skip w1_layout(ID3D11DeviceContext* context, W1Saved& s);
    void w1_pixel(ID3D11DeviceContext* context, W1Saved& s);
    bool w1_buffers();
    // An eye's scene part ended (its post's first draw): the GPU stamp, the compares (and ac_save) on their frames.
    void w1_scene_end(ID3D11DeviceContext* context);
    void w1_eye_start(ID3D11DeviceContext* context);
    void w1_stamp(ID3D11DeviceContext* context, int slot);
    void w1_read_timings(ID3D11DeviceContext* context);
    bool w1_compare(ID3D11DeviceContext* context, int eye);
    void w1_collect(ID3D11DeviceContext* context);
    void w1_summary(const W1Counts& s, uint64_t frames);
    W1Tally w1_tally() const;
    void w1_release();

    W1Settings w1Settings_;
    bool w1Nvidia_ = false, w1FellBack_ = false, w1NoBackendSaid_ = false;
    bool w1InstancedTwins_ = false;  // the service attaches instanced twins (asked at the session's start)
    bool w1Bindable_ = false;     // the targets bound now take the second view
    bool w1Widened_ = false;      // the targets bound now are all widened (in a scene part or not)
    uint32_t w1AskedW_ = 0, w1RealW_ = 0, w1H_ = 0;
    bool w1OffFrame_ = false, w1Timed_ = false, w1CompareFrame_ = false, w1SaveFrame_ = false;
    bool w1Draw_ = false;         // the draw in flight is doubled (state saved in w1Saved_)
    bool w1ViewsOn_ = false;      // NVIDIA's two views are on in the game's context now
    int w1PostEye_ = -1;          // the eye whose post's start was taken this frame (its scene end)
    W1Saved w1Saved_;
    ID3D11Buffer* w1RemapCb_ = nullptr;   // the vertex twins' remap: the identity (the eye's own camera)
    ID3D11Buffer* w1PixelCb_ = nullptr;   // the pixel-position twins' remap: the room's pixels read as the eye's
    uint32_t w1PixelFor_[3] = {};         // the asked width, real width, height it was made for
    ID3D11PixelShader* w1DepthPs_ = nullptr;
    ID3D11Buffer* w1DepthCb_ = nullptr;
    ID3D11Texture2D* w1Grey_[2] = {};     // the depth as grey: the eye's part (A) and the room (B)
    ID3D11RenderTargetView* w1GreyRtv_[2] = {};
    uint32_t w1GreyW_ = 0, w1GreyH_ = 0;
    bool w1ToolsTried_ = false;
    std::vector<W1Timing> w1Timings_;
    W1Timing* w1Timing_ = nullptr;        // this frame's, while it is stamped
    std::vector<uint64_t> w1RefusedSaid_; // vertex shaders refused a twin, said once a session (by hash)
    uint32_t w1ComparesQueued_ = 0;
    bool w1FirstSaid_ = false;
    W1Compares w1Colour_, w1Depth_;
    W1Counts w1c_, w1Since_;
    bool w1VerdictSaid_ = false;
    bool w1SettingsSaid_ = false;

    // ---- W5 (mod_w5.cpp) ----
    // A scene draw instancing (or NVIDIA's) can't double, waiting for the game's own call to go on (draw_call_after): its
    // second view drawn then by the game's own call again (w5_redraw).
    struct W5Pending {
        bool on = false;
        int32_t entry = 0;
        W1Skip why = W1Skip::None;
        uint64_t vs = 0;
        int backend = 0;
    };
    void w5_session_start(bool instancedTwins, int32_t serviceBackend);
    void w5_frame(ID3D11DeviceContext* context);
    // A scene draw counted (the census, the backend's, the left-out list for one drawn into the eye alone).
    void w5_count(ID3D11DeviceContext* context, int32_t entry, W5Way way, W1Skip why);
    uint64_t w5_vs_hash(ID3D11DeviceContext* context);
    bool w5_redraw_wanted(W1Skip why) const;
    void w5_redraw(ID3D11DeviceContext* context, const SqvfrDrawCall* call);
    ID3D11RasterizerState* w5_scissor_state(ID3D11RasterizerState* game);
    void w5_scene_cpu(bool start);
    void w5_compare(uint64_t frame, bool ok);
    void w5_summary(uint64_t frames);
    void w5_release();
    W5Tally w5_tally() const;
    int w5_backend_of(uint64_t frame) const;

    W5Settings w5Settings_;
    W5Pending w5Pending_;
    W5Backend w5b_[2];
    W5Census w5Census_, w5CensusSince_;
    W5LeftOut w5Left_;
    std::string w5Why_;
    bool w5NvidiaThere_ = false, w5Ab_ = false, w5RefusedTest_ = false, w5FirstRedrawSaid_ = false;
    bool w5SwitchSaid_ = false, w5FailSaid_ = false;
    uint64_t w5Switches_ = 0, w5FellBackFrame_ = 0, w5AfterFallBack_ = 0;
    int w5FrameBackend_ = 0;      // the backend of the frame being drawn
    double w5CpuMark_ = 0;        // w1c_.cpuMs at the frame's start
    int64_t w5SceneStart_ = 0;    // QueryPerformanceCounter at an eye's scene part's start (0: none open)
    double w5SceneCpuFrame_ = 0;  // this frame's scene parts' wall time so far
    uint64_t w5FrameNo_[1024] = {};
    uint8_t w5FrameBk_[1024] = {};
    std::vector<std::pair<void*, ID3D11RasterizerState*>> w5Raster_;  // the game's state -> ours with the scissor on
    LayoutProbe layoutProbe_;  // 0.8.1: layouts made before the device was seen, measured (ac_w5_layout_probe)
    uint32_t w5LayoutSaid_ = 0;
    void w5_layout_news();
    // ---- W2 (mod_w2.cpp, mod_w2_atlas.cpp, mod_w2_results.cpp) ----
    // One tracker eye's geometry this frame: the view it is, its edges and the focus box's (tangents), the focus picture's
    // rectangle on the eye, the focus viewport in the room, the twins' remap and the pixel remap, the fit's rectangle.
    struct W2Eye {
        bool valid = false;
        int view = -1;
        float eyeTan[4] = {}, focusTan[4] = {};
        W2Rect f, fv;
        float remap[4] = {1, 0, 1, 0};
        float remap0[4] = {1, 0, 1, 0};  // 0.9.11: the remap before the upscaler's jitter shift (equal without it)
        float pixel[16] = {};  // sqvfr::MultiViewPixelRemap
        uint32_t fit[4] = {};
        bool fitOk = false;
        bool compare = false, save = false;  // the frame's self-check (ac_checks) and ac_save
        bool proof = false;  // 0.9.0: W4's replay check alone (a chain found by structure waits for one to be shown)
        uint32_t fw = 0, fh = 0;             // the focus view's pixel size this frame (W3: live)
        float centre[2] = {};                // the box's centre (tangents) this frame
    };
    // An eye's snapshot (its scene end): the room and the eye's "before" resolved, with the geometry drawn with.
    struct W2Snap {
        uint64_t frame = UINT64_MAX;
        bool done = false;
        W2Eye g;
    };
    struct W2Tex {
        ID3D11Texture2D* tex = nullptr;
        ID3D11ShaderResourceView* srv = nullptr;
        ID3D11RenderTargetView* rtv = nullptr;
        uint32_t w = 0, h = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    };
    // A texture known to hold an eye's final (the game's, or a copy of it: OpenComposite's swapchain images).
    struct W2Known {
        void* texture = nullptr;
        int eye = -1;
        uint64_t frame = 0;
    };
    // OpenComposite's copy of an eye's final into a submitted image: the atlas reads the final (or a copy held at that
    // moment), not the swapchain image the core hands over already released.
    struct W2Source {
        void* dst = nullptr;
        ID3D11Texture2D* src = nullptr;  // (a reference held: the game may let it go before xrEndFrame)
        int eye = -1;
        int32_t entry = 0;  // SQVFR_D3D11_COPY_*
        W2EyeCopy copy;
        uint32_t srcW = 0, srcH = 0, srcFormat = 0, srcSamples = 0;
        uint64_t epoch = 0, frame = 0;  // w2Epoch_ and current_ at the copy
        bool rewritten = false, held = false;
    };
    struct W2Counts {
        uint64_t frames = 0, composed = 0, notComposed = 0, reused = 0, otherViewportDraws = 0;
        uint64_t eyeReads[3] = {};  // the atlas's eye reads by W2EyeSource
        double cpuMs = 0;
        double gpuTransfer = 0;
        uint64_t gpuTransferFrames = 0;
    };
    // The census of a frame's passes outside the doubled scene parts.
    struct W2Census {
        uint64_t sceneDraws = 0, sideDraws = 0, sidePasses = 0, postDraws = 0, postPasses = 0, postMultiDraws = 0,
                 final8Passes = 0, outsideDraws = 0, outsidePasses = 0;
    };
    struct W2Pass {
        bool open = false;
        uint64_t frame = 0, draws = 0;
        int eye = -1;
        Phase phase = Phase::None;
        BindKind kind = BindKind::None;
        uint32_t format = 0, w = 0, h = 0;
    };
    void w2_session_start();
    void w2_session_end();
    void w2_release();
    void w2_frame_begin(ID3D11DeviceContext* context);
    void w2_projection_check();
    bool w2_buffers();
    void w2_eye_start(ID3D11DeviceContext* context);
    // W1's doubled draw: viewport 1 the focus viewport, the remap for the draw's viewport bound at the vertex slot, the
    // game's first scissor mapped. False: no focus geometry for this eye (drawn into the eye alone).
    bool w2_draw(ID3D11DeviceContext* context, const float (&vp)[6], D3D11_VIEWPORT (&two)[2], uint32_t scissors,
                 const long (&scissor0)[4], long (&scissor1)[4]);
    bool w2_texture(W2Tex& t, uint32_t w, uint32_t h, DXGI_FORMAT format, bool rtv);
    bool w2_tools();
    ID3D11ShaderResourceView* w2_scene_view();
    void w2_snapshot(ID3D11DeviceContext* context, int eye);
    void w2_note_final(void* resource);
    void w2_note_copy(ID3D11DeviceContext* context, const SqvfrCopyCall& call);
    void w2_note_written(void* resource);
    void w2_note_targets(uint32_t count, void* const* rtvs);
    bool w2_sources_open() const;
    void w2_sources_clear();
    bool w2_hold(ID3D11DeviceContext* context, W2Source& s, const D3D11_BOX* box);
    // The atlas's read of view `v`'s eye: the resource, its subresource and box (w2_eye_source).
    W2EyeSource w2_eye_read(int v, void* image, const int32_t (&rect)[4], uint64_t epoch, DXGI_FORMAT typeless,
                            ID3D11Resource*& resource, UINT& sub, D3D11_BOX& box);
    int w2_eye_of(void* image) const;
    bool w2_on_render_thread();
    void w2_refuse(const char* why);
    void w2_save(ID3D11DeviceContext* context, const int (&eyeOf)[2], const W2Atlas& layout);
    void w2_collect(ID3D11DeviceContext* context);
    void w2_census_draw();
    void w2_pass_start();
    void w2_pass_done();
    std::string w2_census_text(const W2Census& c, uint64_t frames, const char* over) const;
    W2Tally w2_tally() const;
    void w2_summary(uint64_t frames);
    void w2_verdict_now();

    W2Settings w2Settings_;
    std::atomic<unsigned long> renderThread_{0};  // the thread the observers run on (the game's render thread)
    // The core's threads' (under w2Mutex_): the views' edges, the box centre, the aim, the box's shares.
    std::mutex w2Mutex_;
    float w2ViewTan_[2][4] = {};
    bool w2ViewsKnown_ = false;
    float w2Gaze_[2][2] = {};
    bool w2GazeValid_[2] = {};
    bool w2GazeSample_ = false;
    float w2Aim_[2] = {};
    bool w2AimValid_ = false;
    double w2Fx_ = 0, w2Fy_ = 0;
    // The render thread's.
    bool w2Capable_ = false, w2Fits_ = false;
    W2Eye w2Frame_[2];
    W2Snap w2Snap_[2];
    int w2ViewOfEye_[2] = {0, 1};
    bool w2OrderSeen_ = false;
    void* w2FinalOf_[2] = {};
    std::vector<W2Known> w2Known_;
    std::vector<W2Source> w2Sources_;  // by submitted image (at most kW2Sources)
    uint64_t w2Epoch_ = 0;             // the xrEndFrames W2 has seen (a source is this frame's when it matches)
    bool w2HeldMode_ = false;          // the atlas reads held copies (ac_w2_eye_source 2, or a rewrite seen)
    ID3D11Texture2D* w2Held_[2] = {};  // per game eye: its final copied at OpenComposite's copy
    uint32_t w2EyeSourceSaid_ = 0;     // the W2EyeSource lines said this session (bits)
    bool w2Pending_ = false, w2Reuse_ = false, w2HaveRecord_ = false;
    SqvfrViews4Frame w2Record_ = {};
    uint64_t w2ComposedFrame_ = UINT64_MAX;
    std::vector<std::string> w2Refused_;
    std::vector<std::string> w2PassesSaid_;
    bool w2VerdictSaid_ = false, w2ThreadSaid_ = false, w2OrderSaid_ = false, w2FormatSaid_ = false, w2FitSaid_ = false;
    bool w2GeometrySaid_ = false, w2ProjectionSaid_ = false;
    int w2ProjectionMatch_ = 0;
    // 0.9.2, the FOV crop: boxes kept inside the cropped view (w2_keep_boxes_inside: frames, frames with the eyes moved
    // apart, said once), and the self-check's crop line (ac_checks: the last verdict said, 0 none, 1 PASS, 2 FAIL; the
    // located width it was said for).
    uint64_t w2CropKept_ = 0, w2CropApart_ = 0;
    bool w2CropKeepSaid_ = false;
    int w2CropCheck_ = 0;
    double w2CropCheckW_ = 0, w2CropCheckH_ = 0, w2CropCheckOx_ = 0, w2CropCheckOy_ = 0;
    void w2_crop_check();
    bool w2_crop_on() const;
    W2Counts w2c_, w2Since_;
    W2Census w2Census_, w2CensusSince_;
    W2Pass w2Pass_;
    W2Compares w2Focus_, w2Scene_;
    sqvfr::Fixation w2Fixation_;
    // GPU objects.
    ID3D11Buffer* w2RemapCb_ = nullptr;      // the twins' remap for the eye's whole viewport (per eye)
    ID3D11Buffer* w2RemapDrawCb_ = nullptr;  // ... for a draw with another viewport
    ID3D11Buffer* w2PixelCb_ = nullptr;      // the pixel-position remap (per eye)
    bool w2ToolsTried_ = false, w2ToolsOk_ = false;
    ID3D11VertexShader* w2Vs_ = nullptr;
    ID3D11PixelShader* w2ResolvePs_ = nullptr;
    ID3D11PixelShader* w2ApplyPs_ = nullptr;
    ID3D11PixelShader* w2UpscalePs_ = nullptr;
    ID3D11ComputeShader* w2FitCs_ = nullptr;
    ID3D11ComputeShader* w2CurveCs_ = nullptr;
    ID3D11ComputeShader* w2FitQCs_ = nullptr;  // the low-quantile fit's (ac_w2_fit 1)
    ID3D11ComputeShader* w2CurveQCs_ = nullptr;
    bool w2QuantileOk_ = false;  // FitQ and CurveQ made (else the mean fit, said once)
    ID3D11ComputeShader* w2ResidualCs_ = nullptr;
    ID3D11Buffer* w2K_ = nullptr;
    ID3D11SamplerState* w2Sampler_ = nullptr;
    ID3D11Buffer* w2Acc_ = nullptr;
    ID3D11UnorderedAccessView* w2AccUav_ = nullptr;
    ID3D11ShaderResourceView* w2AccSrv_ = nullptr;
    ID3D11Buffer* w2Curve_ = nullptr;
    ID3D11UnorderedAccessView* w2CurveUav_ = nullptr;
    ID3D11ShaderResourceView* w2CurveSrv_ = nullptr;
    ID3D11Buffer* w2Resid_ = nullptr;
    ID3D11UnorderedAccessView* w2ResidUav_ = nullptr;
    ID3D11ShaderResourceView* w2ResidSrv_ = nullptr;
    ID3D11ShaderResourceView* w2SceneSrv_ = nullptr;
    void* w2SceneSrvOf_ = nullptr;
    W2Tex w2FocusPre_[2], w2EyePre_[2], w2FocusFinal_[2], w2EyeCrop_[2], w2Composite_, w2EyeFull_;
    ID3D11Texture2D* w2Atlas_ = nullptr;
    ID3D11ShaderResourceView* w2AtlasPostSrv_ = nullptr;
    W2Atlas w2AtlasDesc_;
    std::atomic<int32_t> w2AtlasCell_[2] = {0, 0};  // w2AtlasDesc_'s cw / ch, for w2_atlas_cell
    uint32_t w2AtlasFormat_ = 0;
    // ---- W3 ----
    W3Settings w3Settings_;
    W3Room w3Room_;
    bool w3RoomSet_ = false;           // the room, once a process (the game's targets are made once)
    // Under w2Mutex_: the live focus scales and switches, the gaze's sequence.
    double w3Focus_ = 0, w3FocusH_ = 0;
    bool w3Follow_ = true;
    uint32_t w3Residual_ = 100;
    uint64_t w3GazeSeq_ = 0;
    // Render thread.
    uint64_t w3GazeSeqAtFrame_ = UINT64_MAX;
    bool w3HavePrev_ = false;
    float w3PrevCentre_[2][2] = {};
    // 0.8.1: the box's latency (w3_eye_latency) and ac_w3_box_at_eye's second take.
    bool w3HavePrevFrame_ = false;
    float w3PrevCentreFrame_[2][2] = {};
    int64_t w3LocateQpc_ = 0;  // the latest stereo locate's time (under w2Mutex_)
    int64_t w3TakeQpc_ = 0, w3BoxLocateQpc_ = 0;
    uint64_t w3SeqAtTake_ = 0, w3SeqAtEye0_ = UINT64_MAX, w3SeqAtEye1_ = UINT64_MAX, w3EyeFrame_ = UINT64_MAX;
    W3Latency w3Latency_;
    void w2_take_box(bool again);
    void w3_eye_latency(int e);
    W3Focus w3Size_;
    uint32_t w3LastW_ = 0, w3LastH_ = 0;
    std::vector<std::string> w3ClampSaid_;
    bool w3LiveSaid_ = false, w3SettingsSaid_ = false;
    struct W3Counts {
        uint64_t followFrames = 0, gazeFrames = 0, staleGaze = 0, lateGaze = 0, sizeChanges = 0, clamps = 0;
        uint64_t recordChecks = 0, recordMismatch = 0;
        double maxMoveDeg = 0;
    } w3c_;
    float w3Drawn_[2][4] = {};   // the focus edges each tracker eye drew with this frame (its remap's)
    bool w3DrawnValid_[2] = {};
    uint64_t w3DrawnFrame_[2] = {UINT64_MAX, UINT64_MAX};
    W3Compares w3FocusC_, w3SceneC_;
    // The measure's GPU part and its reads.
    ID3D11ComputeShader* w3MeasureCs_ = nullptr;
    ID3D11Buffer* w3K_ = nullptr;
    bool w3ToolsTried_ = false, w3ToolsOk_ = false;
    struct W3Read {
        ID3D11Texture2D* out = nullptr;  // the measure's grid (A then B, side by side), kept until read
        ID3D11Texture2D* staging = nullptr;
        uint32_t gw = 0, gh = 0;
        uint64_t frame = 0;
        bool focus = true;
        int view = 0;
        // W4: kind 0 the scene (W3's room vs eye), 1 the focus picture (W3's judge), 2 W4's replay check; with ac_save,
        // the pair the measure compared (A over its region, B the focus picture), saved if it fails (kept until read).
        int kind = 0;
        int eye = -1;  // the game's eye the measured view is (W4's split)
        uint64_t sig = 0;  // W4's replay check: the chain's signature (w4_chain_signature) it proves or refuses
        bool known = true; // ... a chain of known shaders (else found by structure)
        bool extras = false;  // ... with extra passes (w4_check_pass's stricter rule)
        bool upEye = false;   // ... replayed on the eye's scene upscaled in place, as its post read it (0.9.13)
        float bShift[2] = {};  // B's uv shift (0.9.13: the scene compare's jitter difference, the views' own)
        // 0.9.14, kind 3 (W4's pass check): the pass (its slot in w4Pass_, its pixel shader, how it was found), its place
        // in the chain, and whether its output is HDR (tone mapped by the measure) or 8-bit.
        int passSlot = -1;
        uint64_t passHash = 0;
        W4By passBy = W4By::None;
        int passIndex = 0, passOf = 0;
        bool passHdr = false;
        ID3D11Texture2D* saveA = nullptr;
        ID3D11Texture2D* saveB = nullptr;
        int32_t saveARect[4] = {}, saveBRect[4] = {};
        // 0.9.5: where the grid lies (its first cell's eye pixel, the focus rectangle on the eye), the focus view's size,
        // and the shape's map while the mask was on (null: the whole box compared, as before).
        int32_t origin[2] = {};
        float f[4] = {};
        uint32_t fw = 0, fh = 0;
        std::shared_ptr<const MaskMap> maskOutside;
    };
    std::vector<W3Read> w3Reads_;
    bool w3_tools();
    // Records W3's measure on the deferred context `d` (executed with W2's list): A `a` (texel = eye pixel + aShift, valid
    // inside aBounds x0, y0, x1, y1 in eye pixels), B `b` (the focus view's texture over g's focus rectangle), over
    // `region` (eye pixels x, y, width, height).
    // `kind` (W3Read's): 0 the scene, 1 the focus picture, 2 W4's replay check, 3 W4's pass check (0.9.14). Returns the
    // read queued (null: none).
    W3Read* w3_measure(ID3D11DeviceContext* d, bool focus, int view, ID3D11ShaderResourceView* a,
                       const int32_t (&aShift)[2], const int32_t (&aBounds)[4], ID3D11ShaderResourceView* b,
                       const W2Eye& g, const int32_t (&region)[4], int kind = -1, const float* bShift = nullptr);
    // 0.9.13: B's uv shift for W3's scene compare of tracker eye e this frame (the jitter difference; 0, 0 unjittered).
    void up_scene_shift(int e, float (&uv)[2]) const;
    void w3_read(ID3D11DeviceContext* context, bool all);
    // ac_save with W4: a measure's pair copied (A over its region, B whole) on the deferred context, kept in its read.
    void w3_keep_pair(ID3D11DeviceContext* d, W3Read& r, ID3D11ShaderResourceView* a, const int32_t (&aShift)[2],
                      const int32_t (&aBounds)[4], ID3D11ShaderResourceView* b, const int32_t (&region)[4]);
    // ... saved when its compare failed (3 failures a session at most); `what` names B.
    void w3_save_pair(ID3D11DeviceContext* context, const W3Read& r, const char* what);
    W3Tally w3_tally() const;
    void w3_frame_geometry(double& fx, double& fy, bool& follow, uint32_t& fw, uint32_t& fh);
    // cbCamera's projection (+64.., the first eight floats), read with the camera.
    float cameraProj_[8] = {};
    bool cameraProjRead_ = false;

    // ---- W4 (mod_w4.cpp) ----
    // An eye post's pass of a known role, recorded at its draw (draw_call_after): the game's pixel shader (and the
    // resolve's pixel-position twin), its constant buffers copied (W4's own buffers, by role and slot), its samplers and
    // shader resources (references), the slot its input sits in, its target's formats.
    struct W4Pass {
        bool seen = false;
        int eye = -1;
        uint64_t frame = UINT64_MAX;
        ID3D11PixelShader* ps = nullptr;
        ID3D11PixelShader* twin = nullptr;
        ID3D11Buffer* cb[14] = {};  // W4's snapshots (not references: w4Cb_ owns them)
        CbRanges cbRanges;          // the range each is bound with
        ID3D11SamplerState* samplers[16] = {};
        ID3D11ShaderResourceView* srvs[16] = {};
        int inputSlot = -1;
        DXGI_FORMAT inputView = DXGI_FORMAT_UNKNOWN;  // the format the pass reads its input with
        void* target = nullptr;                        // its render target 0's texture (compared only)
        DXGI_FORMAT targetFormat = DXGI_FORMAT_UNKNOWN, rtvFormat = DXGI_FORMAT_UNKNOWN;
        bool box = false;  // 0.8.0: the resolve as the game's ResolveSubresource (W4's own box average of the samples)
        W4By by = W4By::None;
        W4Layout layout = W4Layout::Tex;  // an extra pass's (w4_pass_layout); a role's from w4_role_facts
        uint64_t vs = 0;                  // 0.9.14: the game's vertex shader at its draw (its hash, else its pointer)
    };
    // 0.8.0: a ResolveSubresource of the eye's widened scene colour this frame (before its post): the chain's resolve.
    struct W4HwResolve {
        uint64_t frame = UINT64_MAX;
        void* dst = nullptr;  // compared only
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN, texFormat = DXGI_FORMAT_UNKNOWN;
    };
    // A texture of W4's: a role's output at the focus view's size (or the check's), its views by format.
    struct W4Img {
        ID3D11Texture2D* tex = nullptr;
        ID3D11RenderTargetView* rtv = nullptr;
        ID3D11ShaderResourceView* srv[2] = {};
        DXGI_FORMAT srvFormat[2] = {};
        uint32_t w = 0, h = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN, rtvFormat = DXGI_FORMAT_UNKNOWN;
    };
    // Where a replay draws: the part of the eye it shows (eye UV x0, y0, w, h), its size, and where the resolve reads (the
    // room's focus viewport, or the eye's own pixels for the check).
    struct W4Geometry {
        float eyeUv[4] = {};
        uint32_t w = 0, h = 0;
        float msOffset[2] = {};
    };
    void w4_session_start();
    void w4_session_end();
    void w4_release();
    void w4_frame_begin();
    void w4_drop_passes();
    void w4_drop_pass(W4Pass& p);  // its references released
    void w4_prune_extras(int from);
    bool w4_tools();
    bool w4_image(W4Img& img, uint32_t w, uint32_t h, DXGI_FORMAT format, DXGI_FORMAT rtvFormat);
    ID3D11ShaderResourceView* w4_view(W4Img& img, DXGI_FORMAT format);
    // `slot`: a role's (its index), or an extra pass's (kW4Roles + k, `role` W4Role::Count).
    void w4_record(ID3D11DeviceContext* context, int slot, W4Role role, int eye, ID3D11PixelShader* ps,
                   const PsInfo& info);
    // The slots replayed up to the tone pass, in order (the roles seen, the extra passes before the tone pass).
    int w4_replay_order(int (&slots)[kW4Roles + kW4MaxExtra]) const;
    bool w4_probe(ID3D11DeviceContext* context, int which, const SqvfrDrawCall* call, uint32_t texcoords);
    // Records `role`'s replay on the deferred context into `out` from `in` (null: the resolve's multisampled source).
    bool w4_replay(W4Role role, const W4Pass& p, const W4Geometry& geo, W4Img* in, W4Img& out, int probe);
    void w4_after_tone(ID3D11DeviceContext* context, int eye, const SqvfrDrawCall* call);
    void w4_after_final(ID3D11DeviceContext* context, int eye, const SqvfrDrawCall* call);
    // 0.9.14, the pass check (a chain by structure not proven yet, on its replay check's frames): each pass's output over
    // the check's rectangle copied right after its draw (w4_snap), measured against the check replay's (w4_pass_measures).
    bool w4_pass_check_on(int eye) const;
    void w4_snap(ID3D11DeviceContext* context, int eye, int slot);
    void w4_pass_measures(int eye);
    void w4_drop_snaps();
    void w4_fall_back(int eye, const std::string& why);
    // 0.8.0: the game's ResolveSubresource of the eye's scene colour (on_resolve_replace); a draw's facts for w4_match;
    // the chain reset for an eye's post (the hardware resolve seeded); a replay check's verdict on a chain by structure.
    void w4_note_resolve(void* dst, uint32_t format);
    bool w4_facts(ID3D11DeviceContext* context, const PsInfo& info, int eye, W4DrawFacts& d);
    void w4_chain_reset(int eye);
    void w4_draw_after(ID3D11DeviceContext* context, const SqvfrDrawCall* call);  // a post draw: W4's recognition
    void w4_prove(uint64_t sig, bool known, bool ok, const W3Measure& m, uint64_t frame);
    bool w4_wants_check() const;
    // w2_atlas's part: view `v`'s focus picture from eye `e`'s replay into W2's focus final (true), or not this frame.
    bool w4_compose(ID3D11DeviceContext* d, int v, int e, const W2Eye& g);
    void w4_check_measure(ID3D11DeviceContext* d, int v, int e, const W2Eye& g, ID3D11ShaderResourceView* atlas,
                          uint32_t cellX);
    void w4_result(const W3Read& r, const W3Measure& m, bool ok);
    void w4_summary(uint64_t frames);
    W4Tally w4_tally() const;

    W4Settings w4Settings_;
    std::atomic<bool> w4Live_{true};
    std::vector<W4Shader> w4Shaders_;
    bool w4ShadersBad_ = false;
    std::string w4ShadersWhy_;
    W4Pass w4Pass_[kW4Roles + kW4MaxExtra];  // the current eye's (one eye after the other): the roles, the extras
    W4ChainSeen w4Chain_;
    W4ChainSeen w4EyeChain_[2];     // each eye's this frame (why an eye wasn't replayed, said at the atlas)
    int w4ChainEye_ = -1;
    uint64_t w4ChainFrame_ = UINT64_MAX;
    uint32_t w4PostDraws_ = 0;      // draws seen in the current eye's post (the chain's order)
    bool w4ToneDone_[2] = {};       // this frame: eye e's tone pass replayed (the final may follow)
    uint64_t w4Done_[2] = {UINT64_MAX, UINT64_MAX};  // the frame eye e's focus picture was replayed in
    uint64_t w4CheckDone_[2] = {UINT64_MAX, UINT64_MAX};  // ... and its replay check
    uint32_t w4DoneW_[2] = {}, w4DoneH_[2] = {};
    W4Geometry w4CheckGeo_[2];
    ID3D11Buffer* w4Cb_[kW4Roles + kW4MaxExtra][14] = {};
    uint32_t w4CbBytes_[kW4Roles + kW4MaxExtra][14] = {};
    W4Img w4Img_[kW4Roles + kW4MaxExtra];  // the roles' and extras' (shared by the eyes); the final per eye below
    W4Img w4Final_[2];
    W4Img w4ChkImg_[kW4Roles + kW4MaxExtra];
    W4Img w4ChkFinal_[2];
    W4Img w4Snap_[2][kW4Roles + kW4MaxExtra];  // 0.9.14: the pass check's copies of the game's outputs, by eye and slot
    uint32_t w4SnapMask_[2] = {};              // ... the slots copied this frame
    ID3D11Texture2D* w4Probe_[2][3] = {};  // [0] the tone pass's, [1] the final's: 2x2 RGBA32F, TEXCOORD0..4
    ID3D11RenderTargetView* w4ProbeRtv_[2][3] = {};
    ID3D11ShaderResourceView* w4ProbeSrv_[2][3] = {};
    bool w4ToolsTried_ = false, w4ToolsOk_ = false;
    ID3D11VertexShader* w4VsPosUv_ = nullptr;
    ID3D11VertexShader* w4VsTex_ = nullptr;
    ID3D11PixelShader* w4Probe5Ps_ = nullptr;
    ID3D11PixelShader* w4Probe4Ps_ = nullptr;
    ID3D11PixelShader* w4CopyPs_ = nullptr;
    ID3D11PixelShader* w4CropPs_ = nullptr;  // 0.9.13: a side input over the part of the eye drawn
    std::map<std::pair<const void*, int>, W4Img> w4Crops_;
    std::vector<std::string> w4CropSaid_;
    std::vector<std::string> w4LayoutSaid_;  // 0.9.14: passes whose layout their vertex shader decided, said once
    static constexpr uint32_t kW4CropMinW = 64;
    void w4_crop_sides(const W4Pass& p, const W4Geometry& geo, const void* key, ID3D11ShaderResourceView* (&crops)[16]);
    ID3D11PixelShader* w4BoxPs_ = nullptr;          // 0.8.0: the box resolve (the hardware resolve's replay)
    ID3D11ShaderResourceView* w4MsSrv_ = nullptr;   // ... its view of the eye's widened multisampled scene colour
    void* w4MsSrvFor_ = nullptr;
    DXGI_FORMAT w4MsSrvFormat_ = DXGI_FORMAT_UNKNOWN;
    ID3D11Buffer* w4VsCb_ = nullptr;
    ID3D11Buffer* w4RemapCb_ = nullptr;
    ID3D11RasterizerState* w4Raster_ = nullptr;
    std::vector<std::string> w4Said_;  // the fall-back reasons and one-off lines said this session
    std::string w4ChainText_;
    bool w4ChainSaid_ = false, w4ProbeSaid_[2] = {};
    struct W4Counts {
        uint64_t views = 0, replayed = 0, fellBack = 0, checks = 0, gpuFrames = 0, frames = 0;
        uint64_t hardwareResolves = 0, byStructure = 0;
        double gpuMs = 0, cpuMs = 0;
    } w4c_, w4Since_;
    W4HwResolve w4Hw_[2];
    int w4Latest_ = -1;                 // the last pass seen in the current eye's post (a role, or kW4Roles + k)
    W4Reasons w4Reasons_;               // why focus pictures took the transfer, counted (0.8.0)
    std::string w4Why_[2];              // eye e's reason this frame (w4_fall_back), with its frame
    uint64_t w4WhyFrame_[2] = {UINT64_MAX, UINT64_MAX};
    uint64_t w4DoneSig_[2] = {};        // the chain eye e's replay ran with (its signature), known shaders or not
    bool w4DoneKnown_[2] = {true, true};
    bool w4DoneExtras_[2] = {};
    bool w4DoneHw_[2] = {};
    W4Proof w4Proof_;  // chains by structure: proven, failing (checked again later) or refused this session
    W3Compares w4Judge_, w4Check_;
    uint64_t w4SavedFails_ = 0;
    // The split: the latest measures by frame, view (and the scene's by eye), joined into one line when all are in.
    struct W4SplitAt {
        uint64_t frame = UINT64_MAX;
        int view = -1, eye = -1;
        W4Split s;
        bool said = false;
    };
    std::vector<W4SplitAt> w4Splits_;

    // ---- 0.9.5: the focus mask ----
    void mask_session_start();
    void mask_session_end();
    void mask_eye_start(int eye);
    void mask_before_draw(ID3D11DeviceContext* context);  // at a scene draw in an eye's pass (w1_before)
    void mask_scene_end(ID3D11DeviceContext* context, int eye);
    void mask_collect(ID3D11DeviceContext* context);
    bool mask_mesh(ID3D11DeviceContext* context, uint32_t w, uint32_t h, uint32_t ow, uint32_t oh);
    bool mask_active() const { return maskT_.on && maskMeshVertices_ > 0; }
    std::mutex maskMutex_;  // the core's threads' (mask_set) against the render thread's
    bool maskOn_ = false;
    SqvfrFocusArea maskArea_ = {};
    int32_t maskMargin_ = 16;
    float maskVisible_[4] = {0, 0, 1, 1};
    uint64_t maskGen_ = 0;
    // The render thread's.
    MaskDraw maskDraw_;
    uint64_t maskMeshGen_ = UINT64_MAX;
    uint32_t maskMeshW_ = 0, maskMeshH_ = 0, maskMeshVertices_ = 0;
    std::shared_ptr<const MaskMap> maskOutside_, maskPlanned_;  // the margin-0 mesh's map (the shape), the drawn one's
    // ... and both on the check's own cells at this size (mask_cell_grid: exact at any size)
    std::shared_ptr<const MaskCellGrid> maskOutsideCells_, maskPlannedCells_;
    bool maskPending_[2] = {};
    uint64_t maskDrawnView_[2] = {UINT64_MAX, UINT64_MAX};  // the frame the mask was drawn for view v
    bool maskSkipSaid_ = false, maskFirstSaid_ = false, maskNoServiceSaid_ = false;
    uint32_t maskMeshSaid_ = 0;
    MaskTally maskT_;
    struct MaskRead {
        ID3D11Texture2D* staging = nullptr;
        MaskCells cells;
        std::shared_ptr<const MaskCellGrid> outside, planned;
        uint64_t frame = 0;
        int eye = -1;
    };
    std::vector<MaskRead> maskReads_;

    // ---- 0.9.5: the gate's lines and the cost ----
    void gate_lines();
    void cost_frame();                                  // finish_frame: the render thread's CPU, the frame's wall time
    void cost_eye_start(ID3D11DeviceContext* context);  // an eye's depth clear
    void cost_scene_end(ID3D11DeviceContext* context);  // its post's first draw
    void cost_begin_frame(ID3D11DeviceContext* context);
    void cost_release();
    GateCost cost_now() const;
    void stock_write();
    std::atomic<bool> stock_{false};
    struct CostTiming {
        ID3D11Query* disjoint = nullptr;
        ID3D11Query* ts[4] = {};
        bool stamped[4] = {};
        bool busy = false, ended = false, quiet = false;
        uint64_t frame = 0;
    };
    std::vector<CostTiming> costTimings_;
    CostTiming* costTiming_ = nullptr;
    struct CostCounts {
        double gpuMs = 0, cpuMs = 0, wallMs = 0;
        uint64_t gpuFrames = 0, frames = 0;
    } costC_;
    uint64_t costCpuMark_ = 0;  // the render thread's user + kernel time (100 ns) at the last frame's end
    int64_t costWallMark_ = 0;  // QueryPerformanceCounter then
    uint64_t costWritten_ = 0;  // stock: the frames written to kStockFile last
    uint32_t costEyeW_ = 0, costEyeH_ = 0;  // the eye's scene target as the game bound it (the eye size drawn)
    // The quiet window ([mod_ac] ac_cost_window): this frame is in it (no compares, read-backs, A/B switch, refusal or
    // probe work), what it counted, the mod's own CPU parts and the live size changes at the frame's start.
    CostWindow costWindow_;
    CostWindowSeen costSeen_;
    bool quiet_ = false, quietSaid_ = false;
    double costOwnMark_[4] = {}, costOwn_[4] = {};
    uint64_t costSizeMark_ = 0, costSizeChanges_ = 0;
public:
    void configure_cost_window(const CostWindow& w) { costWindow_ = w; }
    // 0.9.16: the stall watch (ac_stall_watch, ini only, off by default; mod_stall_logic.h)
    void configure_stall_watch(bool on) { stall_.on = on; }
    StallWatch stall_;

  private:
    GateSweep gateSweep_;
    uint64_t sweepWanted_ = 1;  // [mod_ac] ac_sweep_sizes (8 with the core's [experiment] size_sweep on, else 1)
    std::string sweepWhy_;      // what set it (said in the gate's CHECK)
public:
    void sweep_wanted(uint64_t n, const std::string& why) {
        sweepWanted_ = n ? n : 1;
        sweepWhy_ = why;
    }
private:
    uint64_t w5EyeAloneAfter_ = 0, w5EyeAloneFrame_ = UINT64_MAX;  // the refusal: frames with a draw for the eye alone
    std::atomic<bool> offTestDue_{false};

    // ---- 0.9.6: the jitter-follow probe ----
    void jitter_session_start();
    void jitter_session_end();
    void jitter_frame_begin(ID3D11DeviceContext* context);
    void jitter_draw(ID3D11DeviceContext* context);
    bool jitterOn_ = false, jitterSaid_ = false, jitterDone_ = false;
    std::atomic<bool> jitterActive_{false};
    uint64_t jitterFrom_ = 0;
    std::mutex jitterMutex_;                 // the locate thread's samples against the render thread's
    std::vector<JitterSample> jitterSamples_;
    struct JitterRead {
        ID3D11Buffer* staging = nullptr;
        uint64_t frame = 0;
        int view = 0;
    };
    std::vector<JitterRead> jitterReads_;
    bool jitterTaken_[2] = {};

    // ---- 0.9.5: the frame generation probe ----
    void fg_session_start();
    void fg_session_end();
    void fg_frame_begin(ID3D11DeviceContext* context);
    void fg_draw(ID3D11DeviceContext* context, const SqvfrDrawCall* call);
    void fg_lines(const char* when);
    bool fgOn_ = false, fgWindow_ = false, fgWindowSaid_ = false, fgDoneSaid_ = false;
    std::atomic<unsigned long> fgEndThread_{0}, fgLocateThread_{0};
    struct FgCamRead {
        ID3D11Buffer* staging = nullptr;
        uint64_t frame = 0;
        int eye = 0;
    };
    std::vector<FgCamRead> fgCamReads_;
    FgCamera fgCams_[2][2];  // [frame & 1][eye]
    FgCameraStats fgCam_;
    bool fgCamTaken_[2] = {};
    struct FgBuf {
        uint32_t bytes = 0;
        int write = 0;  // 0 none seen, 1 UpdateSubresource (its world hash kept), 2 Map
        uint64_t world = 0;
    };
    std::unordered_map<const void*, FgBuf> fgBufs_;  // the game's buffers by address (80-byte ones tracked)
    struct FgTex {
        bool tex2d = false, rt = false;
        uint32_t format = 0, samples = 0, w = 0, h = 0;
    };
    std::unordered_map<const void*, FgTex> fgTex_;  // shader resources' textures by address (this frame's)
    FgObjects fgObj_;
    FgKeys fgKeys_;
    struct FgHud {
        uint64_t frames = 0, found = 0;
        uint32_t w = 0, h = 0, format = 0;
        uint64_t index = 0, draws = 0;  // the last found one's place among its eye's scene draws, and their count
    } fgHud_[2];
    bool fgHudNow_[2] = {};
    uint32_t fgHudW_[2] = {}, fgHudH_[2] = {}, fgHudFormat_[2] = {};
    uint64_t fgHudIndex_[2] = {}, fgEyeDraws_[2] = {};
    uint64_t fgWindowFrames_ = 0;  // qvfr_off_test=N's time came (give_up_check acts on it)
    // The HUD draw's blend and depth states as the probe found them (what a UI mask would need), per eye.
    std::string fgHudStates_[2];
    // 0.9.10: the HUD draw over the whole session (outside the window only the pass's last draws are looked at) and
    // the census frames (mod_fg_probe_logic.h, part 5).
    void fg_hud_frame();
    void fg_census_draw(ID3D11DeviceContext* context, const SqvfrDrawCall* call);
    void fg_record(ID3D11DeviceContext* context, uint64_t index, const SqvfrDrawCall* call, FgDrawRecord& r);
    FgTexInfo fg_tex_info(ID3D11View* view, const void** resource = nullptr);
    bool fg_eye_size(uint32_t w, uint32_t h) const;
    std::string fg_mask_text() const;
    FgHudWatch fgWatch_;
    FgCensus fgCensus_;
    bool fgCensusNow_ = false;
    FgCensusPick fgCensusPick_;        // the census armed this frame (which, and why)
    uint64_t fgCensusFrameDraws_ = 0;  // the census frame's draws so far (all of them)
    uint64_t fgEyeDrawsPrev_[2] = {};  // each eye's scene draws in the frame before (where its pass's tail starts)
    uint64_t fgHudPs_[2] = {};
    bool fgHudPsHash_[2] = {};
    uint64_t fgLastFrame_ = 0;  // the frame fg_frame_begin last began

    // ---- 0.9.8: frame generation's inputs ----
    void fgen_log(const std::string& line) const;
    std::string fgen_off_why() const;
    void fgen_session_start();
    void fgen_session_end();
    void fgen_frame_begin(ID3D11DeviceContext* context);
    void fgen_scene_draw(ID3D11DeviceContext* context);  // at an eye's scene draw: its cbCamera copied once a frame
    void fgen_scene_end(ID3D11DeviceContext* context, int eye);
    void fgen_read_cameras(ID3D11DeviceContext* context);
    void fgen_read_checks(ID3D11DeviceContext* context);
    bool fgen_tools();
    bool fgen_texture(ID3D11Texture2D*& tex, ID3D11RenderTargetView*& rtv, ID3D11ShaderResourceView** srv, uint32_t& tw,
                      uint32_t& th, uint32_t w, uint32_t h, DXGI_FORMAT format);
    SqvfrVectorsView fgen_in(int eye, int view, const int32_t (&rect)[4], int32_t purpose) const;
    bool fgen_make(ID3D11DeviceContext* context, const SqvfrVectorsView& in);
    void fgen_gate_lines();
    FgenSettings fgenSettings_;
    bool fgenWanted_ = false, fgenOffered_ = false;
    std::atomic<bool> fgenCaps_{false};  // the launch's answer (framegen_caps)
    bool fgenLive_ = false;              // this session's (the render thread's)
    FgenDraw fgenDraw_;
    bool fgenToolsTried_ = false;
    ID3D11Buffer* fgenCam_[2] = {};  // each tracker eye's cbCamera as at its first scene draw (GPU copies)
    uint64_t fgenCamFrame_[2] = {UINT64_MAX, UINT64_MAX};
    struct FgenCamRead {
        ID3D11Buffer* staging = nullptr;
        uint64_t frame = 0;
        int view = -1;
    };
    std::vector<FgenCamRead> fgenCamReads_;
    uint64_t fgenCamReadAt_ = 0;  // the frame the next read-back may be taken from
    FgenConvention fgenConv_;
    double fgenTerms_[2] = {};
    float fgenNearFar_[2] = {};
    bool fgenSettled_ = false;  // the convention and the depth terms known: the helper may be called
    ID3D11Texture2D* fgenDepth_ = nullptr;  // sample 0 of the eye's depth, the widened target's size
    ID3D11RenderTargetView* fgenDepthRtv_ = nullptr;
    uint32_t fgenDepthW_ = 0, fgenDepthH_ = 0;
    ID3D11Texture2D* fgenLuma_ = nullptr;  // the check's frame before: eye 0's luminance
    ID3D11RenderTargetView* fgenLumaRtv_ = nullptr;
    ID3D11ShaderResourceView* fgenLumaSrv_ = nullptr;
    uint32_t fgenLumaW_ = 0, fgenLumaH_ = 0;
    SqvfrVectorsOut fgenOut_[4] = {};  // the helper's results per view (its textures)
    uint64_t fgenMade_[4] = {UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX};  // the frame each was made in
    SqvfrVectorsOut fgenCheckOut_ = {};
    float fgenRemap_[2][4] = {};  // each view's focus remap of the frame it was drawn in
    uint64_t fgenRemapFrame_[2] = {UINT64_MAX, UINT64_MAX};
    uint32_t fgenFrameMask_ = 0, fgenViewsEver_ = 0;
    bool fgenFrameSeen_ = false;
    FgenGate fgenGate_;
    FgenAsks fgenAsks_;
    uint64_t fgenAskFrame_ = UINT64_MAX, fgenRefusedFrame_ = UINT64_MAX, fgenRefusedCounted_ = UINT64_MAX;
    bool fgenAskFresh0_ = false;
    uint64_t fgenPrimed_ = UINT64_MAX;  // the check's first frame (its luminance kept)
    float fgenPrimedJitter_[2] = {};    // 0.9.12: the jitter eye 0 was drawn with on that frame (pixels)
    uint64_t fgenJitteredChecks_ = 0;   // 0.9.12: checks whose two frames were drawn with different jitters
    double fgenJitterShiftMax_ = 0;     // ... the largest shift taken out (pixels)
    struct FgenFitRead {
        ID3D11Texture2D* staging = nullptr;
        uint64_t frame = 0;
        uint32_t gx = 0, gy = 0, x0 = 0, y0 = 0, sx = 0, sy = 0;
        FgenGeometry geo;
        bool head = false, headRemoved = false, world = false;  // 0.9.10: the misses' alternatives bound
    };
    std::vector<FgenFitRead> fgenFitReads_;
    ID3D11Buffer* fgenCamBefore_ = nullptr;  // 0.9.10: eye 0's cbCamera at the check's first frame (a GPU copy)
    uint64_t fgenCamBeforeFrame_ = UINT64_MAX;
    bool fgenNoCameraSaid_ = false, fgenMadeSaid_ = false, fgenRefusedSaid_ = false, fgenNoDepthSaid_ = false;
    bool fgenReadFailSaid_ = false;

    // ---- 0.9.9: the UI mask (mod_fgen.cpp) ----
    void fgen_ui_session_start();
    void fgen_ui_session_end();
    void fgen_ui_draw(ID3D11DeviceContext* context);  // before a scene draw: is it the HUD's?
    void fgen_ui_redraw(ID3D11DeviceContext* context, const SqvfrDrawCall* call);  // after it: drawn again
    void fgen_ui_scene_end(int eye);
    void fgen_ui_read(ID3D11DeviceContext* context);
    bool fgen_ui_reads_target(ID3D11DeviceContext* context, ID3D11PixelShader* ps, bool learn);
    bool fgen_ui_targets();
    bool uiLive_ = false;
    std::atomic<bool> uiCaps_{false};
    ID3D11PixelShader* uiPs_ = nullptr;  // the HUD's pixel shader, once recognised (held)
    ID3D11Resource* uiTex_ = nullptr;    // the UI target it reads (held)
    uint32_t uiTexW_ = 0, uiTexH_ = 0, uiTexFormat_ = 0;
    const void* uiCandidate_ = nullptr;  // until recognised: the last scene draw's pixel shader (compared only)
    const void* uiLastPs_[2] = {};       // each eye's latest scene draw's pixel shader (compared only)
    uint32_t uiScans_ = 0;               // the candidate's draws looked at this frame
    uint64_t uiScansFrame_ = UINT64_MAX;
    std::unordered_map<const void*, bool> uiTexSeen_;  // while learning: textures by address, a UI target or not
    bool uiHudDraw_ = false, uiGridTaken_ = false;     // this draw is the HUD's; its cross-check's "before" taken
    FgenDraw::UiGrid uiGrid_;
    uint64_t uiDrawnFrame_[2] = {UINT64_MAX, UINT64_MAX}, uiClearedFrame_[2] = {UINT64_MAX, UINT64_MAX};
    ID3D11Texture2D* uiCov_[2] = {};  // each eye's coverage, the room's layout
    ID3D11RenderTargetView* uiCovRtv_[2] = {};
    ID3D11ShaderResourceView* uiCovSrv_[2] = {};
    uint32_t uiCovW_ = 0, uiCovH_ = 0;
    ID3D11Texture2D* uiMask_ = nullptr;  // R8, 1 - coverage, the atlas's layout (qvfr_ui_mask)
    ID3D11RenderTargetView* uiMaskRtv_ = nullptr;
    uint32_t uiMaskW_ = 0, uiMaskH_ = 0;
    W2Atlas uiAtlas_;  // w2_atlas's layout this frame, its views' eyes, and the frame (UINT64_MAX: none fresh)
    int uiAtlasEyeOf_[2] = {0, 1};
    uint64_t uiAtlasAt_ = UINT64_MAX;
    FgenUiGate uiGate_;
    struct FgenUiRead {
        ID3D11Texture2D* staging = nullptr;
        uint64_t frame = 0;
        uint32_t gx = 0, gy = 0;
    };
    std::vector<FgenUiRead> uiReads_;
    uint64_t uiStreak_ = 0;  // frames in a row with both eyes' HUD drawn into the mask
    bool uiOnSaid_ = false, uiLostSaid_ = false, uiStateSaid_ = false, uiFailSaid_ = false, uiReadFailSaid_ = false;
    FgenUiShaders uiShaders_;  // 0.9.11: every HUD shader reading the learned UI target
    uint64_t uiShadersSaid_ = 0;

    // ---- 0.9.11: the upscaler service ----
    // The jitter of the views as drawn and the vectors' postProjection (the eye's jitter taken out of cbCamera; a focus
    // view's unshifted remap after it), for either purpose, from the records of the calls in the frame before.
    void up_vectors_jitter(SqvfrVectorsView& in, int e, bool focus);
    void up_vectors_done(const SqvfrVectorsView& in, int e, bool focus);
    void up_session_start();
    void up_session_end();
    void up_frame_begin(ID3D11DeviceContext* context);
    void up_frame_state(ID3D11DeviceContext* context);        // 0.9.23: up_frame_begin's work, the focus scales from 1
    void up_eye_start(int e);                                 // w2_eye_start: the eye's jitter, its focus's remap
    void up_scene_end(ID3D11DeviceContext* context, int e);   // the vectors (UPSCALER), after the depth copy
    void up_post_draw(ID3D11DeviceContext* context);          // draw_call_after in a post: the eye's resolve
    void up_hw_resolve(ID3D11DeviceContext* context, int e);  // the post's first draw after a ResolveSubresource
    void up_eye_evaluate(ID3D11DeviceContext* context, int e, ID3D11Resource* target, DXGI_FORMAT rtvFormat,
                         const char* where);
    // 0.9.12: the focus view's colour made and upscaled every frame at its eye's resolve, whatever W4 does after it:
    // the game's resolve replayed by W4 over the focus view where W4 saw it this frame, else W2's own box resolve of the
    // room; upscaled into upFocusOut_[e] (FP16, the focus view's size), which W4's replay and W3's transfer both read.
    bool up_focus_wanted(int e) const;
    void up_focus_frame(ID3D11DeviceContext* context, int e);
    bool up_focus_evaluate(ID3D11DeviceContext* context, int e, ID3D11Texture2D* colour, ID3D11ShaderResourceView* src,
                           DXGI_FORMAT format, const std::string& source, W4Img& out);
    bool up_focus_ready(int e, uint64_t frame) const;
    // The transfer's focus colour for eye e's snapshot of `frame`: the upscaled image, or the room's drawn-smaller
    // colour stretched to the focus view's size (recorded on `d`); null: W2's snapshot as it is.
    ID3D11ShaderResourceView* up_focus_picture(ID3D11DeviceContext* d, int e, uint32_t fw, uint32_t fh, uint64_t frame);
    void up_stretch(ID3D11DeviceContext* d, ID3D11ShaderResourceView* src, W4Img& out);
    bool up_tools();
    bool up_grid(ID3D11DeviceContext* context, ID3D11Texture2D* colour, ID3D11ShaderResourceView* motion,
                 ID3D11Texture2D*& staging, bool out);
    void up_read(ID3D11DeviceContext* context);
    void up_gate_lines();
    void up_log(const std::string& line) const { fgen_log(line); }
    std::string up_off_why() const;
    UpscaleSettings upSettings_;
    bool upWanted_ = false, upOffered_ = false, upVectors_ = false;
    bool upLive_ = false, upStarted_ = false, upTried_ = false, upOffSaid_ = false, upProbeSaid_ = false;
    std::string upOff_;
    struct UpLocate {  // the locate thread's (under upMutex_)
        uint64_t frame = UINT64_MAX;
        bool on[2] = {};
        float j[2][2] = {};
        uint32_t w = 0, h = 0;
        bool own[2] = {};  // 0.9.15, ac_jitter_always: jittered by the mod's own sequence (nothing evaluated)
        uint32_t phase[2] = {};  // the service's jitter phase (the measure's flips by phase)
    };
    std::mutex upMutex_;
    UpLocate upLocate_;
    std::atomic<bool> upJitterLive_{false};  // the locate thread may jitter
    struct UpView {
        SqvfrUpscaleState st = {};
        bool stOk = false;
        bool jitterOn = false;
        float j[2] = {};       // as drawn (pixels of the view's render size)
        float handed[2] = {};  // as handed to the service (the selftest's window negates it)
        uint32_t phase = 0;    // 0.9.15: the service's jitter phase as located
        double clip[2] = {};   // the eye's clip shift as drawn (the eyes; a focus view: its eye's)
        uint32_t rw = 0, rh = 0, ow = 0, oh = 0;
        uint64_t frame = UINT64_MAX;     // the frame these were set for
        uint64_t lastEval = UINT64_MAX;  // the last frame evaluated
        uint64_t vectorsFrame = UINT64_MAX;
        SqvfrVectorsOut out = {};
        bool said = false;
        std::string lastState;
        uint64_t zero = 0;  // answers of 0 said
    } upView_[4];
    struct UpCall {  // a view and purpose's last call of the helper: its jitter's clip shift and unshifted remap
        uint64_t frame = UINT64_MAX;
        double clip[2] = {};
        float remap0[4] = {1, 0, 1, 0};
    } upCall_[2][4];
    double upFocusScale_[2] = {1, 1};  // per tracker eye, this frame: its focus view drawn smaller (W2's viewport)
    bool upEyeDone_[2] = {};
    uint64_t upEyeFrame_[2] = {UINT64_MAX, UINT64_MAX};
    void* upHwTarget_[2] = {};
    uint64_t upHwFrame_[2] = {UINT64_MAX, UINT64_MAX};
    DXGI_FORMAT upHwFormat_[2] = {};
    uint64_t upDepthFrame_ = UINT64_MAX;  // the frame the mod's depth copy was made in (by eye: the last)
    int upDepthEye_ = -1;
    bool upInputsSaid_[4] = {};
    std::string upInputsKey_[4];
    // ---- 0.9.15: the variants (ac_upscale_* developer keys, the ac_upscale_ab cycle), the focus mask hole's repair, the
    // foreign-pixel measure (mod_upscale_measure.h) ----
    UpVariant upVar_, upVarLast_;  // this frame's, the frame before's
    bool upVarReset_[4] = {};      // the variant's input changed: each view's next evaluation resets its history
    std::atomic<bool> upVarJitterEyes_{true}, upVarOff_{false};
    std::atomic<float> upVarJitterScale_{1.0f};  // (read at the locate)
    UpMeasureDraw upMeasure_;
    bool upMeasureFailSaid_ = false;
    struct UmPending {
        ID3D11Buffer* staging = nullptr;
        uint64_t frame = 0;
        int phase = 0, slot = 0;
        uint32_t jitterPhase = 0;  // the jitter's phase of the frame before (the frame a flip is counted at)
        int64_t qpc = 0;           // 0.9.16: when it was measured (the episodes' rate a minute)
    };
    int64_t upUmLastQpc_[2] = {};  // 0.9.16: the last measure read per view, and its phase
    int upUmLastPhase_[2] = {-1, -1};
    bool upBypass_ = false;  // 0.9.16, phase N: this frame the mod's upscale path isn't entered (as ac_upscale=0)
    // 0.9.22: the scene seen and its sample count taken (the service starts at the session's first frame, before it)
    bool upSceneOk_ = false;
    bool up_on() const { return upStarted_ && upSceneOk_ && !upBypass_; }
    // ---- 0.9.22: the player's features (mod_player.cpp) ----
    void player_session_start();
    void player_frame_begin(ID3D11DeviceContext* context);  // the scene check, the verdict, the surface gate
    void player_notice(const PlayerNotice& n, bool upscaler);  // 0.9.24: one card for every refusal this session
    bool player_show(const std::wstring& title, const std::wstring& lines, const char* why);  // the notice card
    void player_surface();  // the surface gate line and its control (once a session)
    void up_refuse(ID3D11DeviceContext* context, UpRefusal r, const std::string& why);
    void fg_refuse(FgRefusal r, const std::string& why);
    void player_cars_check();  // the cars' learning stopped once neither feature runs
    UpRefusal upRefusal_ = UpRefusal::None;
    FgRefusal fgRefusal_ = FgRefusal::None;
    UpWatchdog upWd_;
    bool upAllOff_ = false;         // every view off (the player's switch off live): the path not entered
    PlayerNotice noticeUp_, noticeFg_;  // 0.9.23: each feature's refusal notice this session (0.9.24: one card for all)
    std::string resetDid_;              // 0.9.24: [launcher] switches_reset_ac_did of the launch's settings
    bool uncountedNoticed_ = false;     // 0.9.24: the "not counted" notice shown (once a process)
    bool playerSceneSeen_ = false;  // the scene's sample count judged this session
    bool playerVerdict_ = false;    // the verdict taken this session
    bool surfaceSaid_ = false;
    uint64_t fgenMadeFrames_ = 0;  // frames with an eye's frame generation vectors made
    SurfaceGate surface_;
    W4Img upMixed_;  // 0.9.16: the mixed-sample map over the depth copy (the measure's see-through tiles)
    uint64_t upMixedFrame_ = UINT64_MAX;
    bool upMixedSaid_ = false;
    ID3D11Resource* upMarkRes_[2] = {};  // the marker's render target views of the eyes' colour (cached)
    ID3D11RenderTargetView* upMarkRtv_[2] = {};
    DXGI_FORMAT upMarkFmt_[2] = {};
    bool upMarkSaid_ = false;
    void up_marker_eye(ID3D11DeviceContext* context, int e, ID3D11Resource* target, DXGI_FORMAT format);
    UmMarker up_marker_now(int view) const;
    uint32_t upPhaseLast_[2] = {};
    std::vector<UmPending> upUmPending_;
    UmTally upUm_[kUpAbPhases + 1][2];     // by phase (the last: the keys' variant), eye 0 and its focus view
    ID3D11Texture2D* upMeasIn_ = nullptr;  // eye 0's input kept before its evaluation (the measure's)
    ID3D11ShaderResourceView* upMeasInSrv_ = nullptr;
    uint32_t upMeasInW_ = 0, upMeasInH_ = 0;
    DXGI_FORMAT upMeasInFmt_ = DXGI_FORMAT_UNKNOWN;
    ID3D11Resource* upSrvRes_[3] = {};  // shader views of the eyes' colour targets and the mod's eye copy (cached)
    ID3D11ShaderResourceView* upSrv_[3] = {};
    DXGI_FORMAT upSrvFmt_[3] = {};
    ID3D11ShaderResourceView* upEyeColour_[2] = {};  // this frame's eye colour after its evaluation (the hole's fill)
    uint64_t upEyeColourFrame_[2] = {UINT64_MAX, UINT64_MAX};
    W4Img upClamp_[3];    // the clamped colour handed: [0] the eyes', [1 + e] eye e's focus view's
    W4Img upFocusIn_[2];  // the focus view's input with its mask hole filled
    W4Img upHole_[2];     // the focus view's mask hole (R8, 1 inside), made at its eye's scene end
    uint64_t upHoleFrame_[2] = {UINT64_MAX, UINT64_MAX};
    bool upRectsSaid_[4] = {};
    bool upHoleSaid_[2] = {}, upHoleFailed_[2] = {};
    uint64_t upHoleFills_ = 0, upClamps_ = 0, upSkipped_[4] = {}, upMeasured_[2] = {};
    void up_variant_frame();
    ID3D11ShaderResourceView* up_view_of(ID3D11Resource* r, DXGI_FORMAT f, int slot);
    void up_measure_read(ID3D11DeviceContext* context, bool wait);
    void up_measure_lines();
    void up_measure_drop();
    W4Img upFocusOut_[2];                                  // per tracker eye (0.9.12: the transfer reads it too)
    // 0.9.13: the eye's scene as its post read it (upscaled in place) over the fit's rectangle, on W4's check frames: the
    // check replays the post on it (the game's post ran on the upscaled image, not on the resolve W4's twin would make).
    W4Img upEyeChk_[2];
    // ---- 0.9.13: the look probe (mod_look.cpp) ----
    LookSettings lookSettings_;
    bool look_tools();
    void look_session_start();
    void look_session_end();  // (its summary and gate lines; may run off the render thread: no D3D11 call but releases)
    void look_frame_begin(ID3D11DeviceContext* context);
    void look_targets(BindKind kind, DXGI_FORMAT rtvFormat);
    void look_draw(ID3D11DeviceContext* context);        // a draw about to go on (its reads; cbCamera for stillness)
    void look_draw_after(ID3D11DeviceContext* context);  // ... gone on (a small target or the brightness pass written)
    void look_scene_end(ID3D11DeviceContext* context, int e);
    void look_eye_end(ID3D11DeviceContext* context, int e);
    // One grid read queued: `kind` LookKind's; `rect` x, y, w, h of `res` (its view `srv`, multisampled or not).
    bool look_grid(ID3D11DeviceContext* context, ID3D11Resource* res, DXGI_FORMAT viewFormat, const uint32_t (&rect)[4],
                   uint32_t gw, uint32_t gh, int kind, int eye, const std::string& what);
    void look_collect(ID3D11DeviceContext* context, bool all);
    struct LookSlot {
        ID3D11Texture2D* out = nullptr;
        ID3D11UnorderedAccessView* uav = nullptr;
        ID3D11Texture2D* staging = nullptr;
        uint32_t gw = 0, gh = 0;
    };
    struct LookRead {
        LookSlot slot;
        int kind = 0, eye = -1;
        uint64_t frame = 0, sceneFrame = 0;
        uint32_t texW = 0, texH = 0, rect[4] = {}, eyeRect[4] = {};
        std::string what;
    };
    struct LookSample {  // one eye's numbers at one sample frame, filled as its reads come back
        uint64_t sceneFrame = 0;
        int eye = -1;
        bool final = false, scene = false, whole = false, wantWhole = false;
        LookPicture all, top, bottom;
        LookScene sc, wholeEye, wholeRest;
        uint32_t finalW = 0, finalH = 0, sceneW = 0, sceneH = 0, eyeW = 0, eyeH = 0;
        std::string exposure;  // the exposure measures' means (eye 0)
    };
    std::vector<LookSlot> lookFree_;
    std::vector<LookRead> lookReads_;
    std::vector<LookSample> lookSamples_;
    ID3D11ComputeShader* lookCsFlat_ = nullptr;
    ID3D11ComputeShader* lookCsMs_ = nullptr;
    ID3D11Buffer* lookCb_ = nullptr;
    ID3D11DeviceContext* lookDeferred_ = nullptr;
    bool lookTried_ = false, lookToolsOk_ = false;
    ID3D11Texture2D* lookCopy_ = nullptr;  // a final without a shader-resource bind, copied whole first
    D3D11_TEXTURE2D_DESC lookCopyDesc_ = {};
    void* lookFinal_[2] = {};
    DXGI_FORMAT lookFinalFormat_[2] = {};
    uint32_t lookFinalW_[2] = {}, lookFinalH_[2] = {};
    bool lookSampleFrame_ = false, lookFlickerFrame_ = false;
    uint64_t lookSceneFrame_ = 0;  // this frame's scene frame (counts_.sceneFrames + 1 at its start)
    uint32_t lookSmallThisFrame_ = 0;
    bool lookSmallPending_ = false, lookBrightPending_ = false;
    // the flicker window: eye 0's final and scene means a frame (NaN: not back)
    uint64_t lookWindowStart_ = 0;
    std::vector<double> lookWinFinal_, lookWinScene_;
    uint64_t lookWindows_ = 0, lookWindowsIncomplete_ = 0;
    LookSpread lookWinFinalSd_, lookWinSceneSd_, lookWinFinalAlt_, lookWinSceneAlt_, lookWinFinalStep_,
        lookWinSceneStep_;
    // the session's spreads
    LookSpread lookS_[2][16];
    LookTally lookT_;
    // stillness and the saves
    ID3D11Buffer* lookCamCopy_[2] = {};  // two staging copies of cbCamera, frame by frame in turn
    uint64_t lookCamFrame_[2] = {UINT64_MAX, UINT64_MAX};
    float lookCamPrev_[52] = {};
    uint64_t lookCamPrevFrame_ = UINT64_MAX;
    bool lookCamTaken_ = false;
    uint64_t lookSaveAt_ = 0;   // the scene frame the next save is due at the first still moment from (0: none)
    bool lookSaveNow_ = false;  // a still moment seen (or given up waiting): save at eye 0's end
    bool lookSaveStill_ = false;
    int lookSaves_ = 0;
    uint64_t lookFocusSaveFrame_ = UINT64_MAX;  // the focus picture saved at the next frame's start
    // the widened texture's readers (B.2): per frame, textures read from a widened one; the counters
    std::unordered_map<void*, bool> lookWidenedCache_;
    std::vector<void*> lookDerived_;
    uint64_t lookDispatches_ = 0, lookDispatchesWidened_ = 0, lookSmallWidened_ = 0;
    std::vector<std::string> lookReaders_;  // the first 8 distinct (fingerprint, target, source), with their counts
    std::vector<uint64_t> lookReaderCounts_;
    void look_reader(const std::string& key);
    bool look_widened(void* resource);

    uint64_t upEyeChkFrame_[2] = {UINT64_MAX, UINT64_MAX};
    bool w4CheckUpEye_[2] = {};
    bool w4CheckResolve_ = false;
    bool w4SideWhole_ = false;
    uint64_t upFocusFrame_[2] = {UINT64_MAX, UINT64_MAX};  // the frame upFocusOut_[e] was made in
    uint64_t upFocusStretched_ =
        0;                          // transfer frames whose drawn-smaller focus view was only stretched (not evaluated)
    std::string upFocusSource_[2];  // the last source said, per eye
    bool w4TypedResolve_ = false;           // w4_replay makes the resolve's image in its typed (RTV) format
    ID3D11Texture2D* upEyeCopy_ = nullptr;  // a typeless eye target's typed copy (evaluated in place, copied back)
    uint32_t upEyeCopyW_ = 0, upEyeCopyH_ = 0;
    DXGI_FORMAT upEyeCopyFormat_ = DXGI_FORMAT_UNKNOWN;
    bool upToolsTried_ = false, upToolsOk_ = false;
    ID3D11PixelShader* upGridPs_ = nullptr;
    ID3D11PixelShader* upStretchPs_ = nullptr;
    ID3D11SamplerState* upSampler_ = nullptr;
    ID3D11Buffer* upCb_ = nullptr;
    ID3D11Texture2D* upGridTex_ = nullptr;
    ID3D11RenderTargetView* upGridRtv_ = nullptr;
    // The gates.
    UpEvalTally upT_[4];
    UpFocusModes upModes_;
    UpSwitch upSw_[4];
    UpSwitchTally upSwT_;
    UpInputsGate upIn_;
    UpSteadyTally upSteady_, upSteadyCtl_;
    // 0.9.20: the focus views' motion against their vectors (mod_upscale_logic.h up_motion_sample): one point a frame
    // per focus view, its eye's vector and its own copied into a staging texture, read back frames later.
    void up_motion_take(ID3D11DeviceContext* context, int e);
    void up_motion_read(ID3D11DeviceContext* context);
    void up_motion_end();
    struct UpMotionPrev {
        uint64_t frame = UINT64_MAX;
        float f[4] = {};
    } upMotionPrev_[2];  // per tracker eye: the box of its last scene
    struct UpMotionRead {
        ID3D11Texture2D* staging = nullptr;
        uint64_t frame = 0;
        int view = 0;  // 2 or 3
        float now[4] = {}, before[4] = {};
        float rw = 0, rh = 0;
    };
    std::vector<UpMotionRead> upMotionReads_;
    std::vector<ID3D11Texture2D*> upMotionFree_;
    UpMotionWindow upMotionWin_[2], upMotionAll_;  // per focus view's line; the session's, both views
    bool upMotionSaid_ = false;
    // 0.9.21: the watch (ac_upscale_watch; mod_upscale_watch.cpp, mod_upscale_watch_logic.h): eye 0's and its focus
    // view's inputs a frame, copied into staging resources at the scene's end and the focus view's evaluation, read
    // back frames later and judged in frame order.
    struct UpWatchTake {
        uint64_t frame = UINT64_MAX;
        ID3D11Buffer* cam = nullptr;        // eye 0's cbCamera copy (320 bytes)
        ID3D11Texture2D* vec = nullptr;     // 10 x 1 R16G16_FLOAT: the eye's vectors at the points, then the focus's
        ID3D11Texture2D* depth = nullptr;   // 10 x 1 R32_FLOAT: the depth there (eye, then focus)
        ID3D11Texture2D* colour = nullptr;  // (5 + 64) x 1: the focus colour at the points, then an 8 x 8 grid
        DXGI_FORMAT colourFormat = DXGI_FORMAT_UNKNOWN;
        bool camTaken = false, pointsTaken = false, colourTaken = false;
        UwSample s;
    };
    void up_watch_mark(const char* token, int e);
    void up_watch_take(ID3D11DeviceContext* context, int e);  // at the scene's end, after the vectors
    void up_watch_eye(int e, bool reset, bool ok, bool hw);
    void up_watch_focus(ID3D11DeviceContext* context, int e, ID3D11Texture2D* colour, DXGI_FORMAT format, bool reset,
                        bool ok);
    void up_watch_frame();  // at the frame's start: the frame before's take queued
    void up_watch_read(ID3D11DeviceContext* context, bool wait);
    void up_watch_end(ID3D11DeviceContext* context);
    void up_watch_drop(UpWatchTake& t);
    UpWatchTake upWatchNow_;
    std::vector<UpWatchTake> upWatchReads_;
    std::vector<UpWatchTake> upWatchFree_;  // resources kept for reuse
    UwWatch upWatch_;
    bool upWatchSaid_ = false;
    uint64_t upWatchQuiet_ = 0, upWatchLost_ = 0;
    std::string upWatchOrder_;
    uint64_t upWatchOrderFrame_ = UINT64_MAX;
    uint64_t upWatchPrevCall_ = UINT64_MAX;  // eye 0's focus view's UPSCALER call before this frame's
    // 0.9.21: the tone-map trial (ac_upscale_tonemap): each view's colour mapped into upTmIn_ (FP16, the render size),
    // the service's output into upTmOut_ (FP16), mapped back into the view's own output. [0] eyes, [1 + e] eye e's
    // focus view.
    bool up_tm_forward(ID3D11DeviceContext* context, ID3D11ShaderResourceView* src, uint32_t w, uint32_t h, W4Img& in);
    bool up_tm_inverse(ID3D11DeviceContext* context, W4Img& out, ID3D11RenderTargetView* target, uint32_t w,
                       uint32_t h);
    void up_tm_read(ID3D11DeviceContext* context, bool wait);
    W4Img upTmIn_[3], upTmOut_[3];
    uint64_t upTmLevelFrame_ = UINT64_MAX;  // the frame the trial's level was last measured in
    uint64_t upTmSame_ = 0, upTmOther_ = 0, upTmInverses_ = 0, upTmFailed_ = 0, upTmFrames_ = 0;
    bool upTmFailSaid_ = false;
    ID3D11Resource* upTmRes_[2] = {};  // render target views of the eyes' colour (cached)
    ID3D11RenderTargetView* upTmRtv_[2] = {};
    DXGI_FORMAT upTmFmt_[2] = {};
    struct UpTmRead {
        ID3D11Buffer* staging = nullptr;
        uint64_t frame = 0;
    };
    std::vector<UpTmRead> upTmReads_;
    struct UpFollowRead {
        ID3D11Buffer* staging = nullptr;
        uint64_t frame = 0;
        UpFollowSample s;
    };
    std::vector<UpFollowRead> upFollowReads_;
    struct UpGridRead {
        ID3D11Texture2D* in = nullptr;
        ID3D11Texture2D* out = nullptr;
        uint64_t frame = 0;
        uint64_t sessionFrame = 0;  // 0.9.12: the session's frame it was taken in (the selftest window's trigger)
        bool selftest = false;
    };
    std::vector<UpGridRead> upGridReads_;
    UpSelftestWindow upSelftest_;  // 0.9.12: the steady control's window, started at the session's first still moment
    std::vector<std::vector<float>> upGridPrev_;  // the frame before's grid (in, out, v) when its pair is pending
    uint64_t upGridPrevFrame_ = UINT64_MAX;
    bool upGridPrevSelftest_ = false;
    uint64_t upGridPrevSession_ = 0;
    // 0.9.12: whether any of the next `frames` scene frames falls in the cost's quiet window.
    bool cost_window_within(uint64_t frames) const {
        for (uint64_t k = 1; k <= frames; ++k)
            if (costWindow_.contains(counts_.sceneFrames + k)) return true;
        return false;
    }
    struct UpTiming {
        ID3D11Query* disjoint = nullptr;
        ID3D11Query* ts[2] = {};
        uint64_t frame = 0;
        bool busy = false;
    };
    std::vector<UpTiming> upTimings_;
    UpTiming* upTiming_ = nullptr;
    double upMs_ = 0;
    uint64_t upMsFrames_ = 0;
    uint64_t upSessionFrames_ = 0;
    bool upMipSaid_ = false;

    // ---- 0.9.11: the cars census (mod_cars.cpp, mod_cars_logic.h; with ac_fg_probe=1, log only) ----
    void cars_session_start();
    void cars_session_end();
    void cars_frame_begin(ID3D11DeviceContext* context);
    void cars_draw(ID3D11DeviceContext* context, const SqvfrDrawCall* call);  // draw_call_after, a scene draw
    void cars_map(void* resource);                                            // the game's Map/Unmap of a buffer
    void cars_read(ID3D11DeviceContext* context);
    CarsCensus cars_;
    bool carsFrame_ = false;              // this frame is a census frame
    bool carsDoubled_ = false;            // the draw in flight was doubled into the focus view (W1)
    int carsFrameNo_ = -1;                // which (kCarsAt's index), its pair's second frame +100
    std::vector<CarsDraw> carsDraws_[2];  // this census frame's scene draws, eye 0 and eye 1
    std::vector<CarsDraw> carsFirst_;     // the pair's first frame's eye 0 draws
    int64_t carsQpc_[2] = {};             // the pair's frames' starts
    uint64_t carsSceneFrame_ = 0;
    void cars_lines(int frameNo, bool second);
    std::unordered_map<const void*, uint32_t> carsMaps_;  // per buffer: Maps this frame (census frames only)
    // 0.9.12: each census frame's copy (cbCamera at 0, every eye 0 scene draw's cbPerObject after it), read back
    // without waiting; the pair classed once both came back (mod_cars_logic.h cars_pair).
    struct CarsFrameCopy {
        ID3D11Buffer* staging = nullptr;
        uint64_t frame = 0;
        uint32_t n = 0;       // draws copied
        bool cam = false;     // cbCamera copied
        bool capHit = false;  // more draws with a per-object buffer than kCarsWorldMax
        bool done = false;    // read back (or given up)
        bool ok = false;      // read back
        std::vector<CarsWorld> worlds;
        float camPos[3] = {};
        float camUp[3] = {};  // 0.9.15: cbCamera's view row 1 (the live learning's world-up check)
    } carsCopy_[2];
    CarsPairIn carsPair_;  // the pair waiting for its copies
    bool carsPairWaiting_ = false;
    int carsPairNo_ = -1;                // its census number (0-3 fixed, 4 + the extra)
    uint32_t carsPairsTaken_ = 0;        // pairs started this session
    uint64_t carsExtraAt_ = UINT64_MAX;  // the extra pair's first scene frame
    CarsMotionTally carsMotion_;
    void cars_pair_lines(int no, const CarsPairIn& in, const CarsPairOut& o);
    void cars_copy_drop();
    // 0.9.13: the meshes' bounds (mod_cars_logic.h "the meshes' bounds"): the pair's second frame's distinct meshes (the
    // game's buffers held only during that frame), the car-like ones copied at its end, read back without waiting.
    struct CarsMesh {
        uint64_t key = 0;
        ID3D11Buffer* vb = nullptr;  // the game's (references held during the census frame only)
        ID3D11Buffer* ib = nullptr;
        ID3D11Buffer* vbCopy = nullptr;  // staging
        ID3D11Buffer* ibCopy = nullptr;
        uint32_t stride = 0, vbOffset = 0, ibOffset = 0, start = 0, count = 0, vbBytes = 0, ibBytes = 0;
        uint32_t usage = 0, bind = 0;
        int32_t baseVertex = 0;
        bool indexed = false, index32 = false, car = false, done = false;
        uint8_t cls = 0;  // 0.9.14: its motion class (carsMotionMeshes_)
        uint64_t indices = 0, frame = 0;
        CarsBounds bounds;
    };
    std::vector<CarsMesh> carsMeshes_;
    std::unordered_map<uint64_t, size_t> carsMeshAt_;
    std::unordered_map<uint64_t, CarsBounds> carsMeshBounds_;
    struct CarsMeshTally {
        uint64_t distinct = 0, car = 0, own = 0, copied = 0, capSkipped = 0, byteSkipped = 0, refused = 0,
                 notFloat3 = 0, bytes = 0, largest = 0, read = 0, notBack = 0;
        double cpuMs = 0;
        std::string usages, strides;
    } carsMeshT_;
    bool carsBoundsPair_ = false;  // a pair classed, waiting for its meshes' bounds
    int carsBoundsNo_ = 0;
    CarsPairIn carsBoundsIn_;
    CarsPairOut carsBoundsOut_;
    void cars_mesh_note(ID3D11DeviceContext* context, const CarsDraw& d, const SqvfrDrawCall* call);
    void cars_mesh_copies(ID3D11DeviceContext* context, int no);
    void cars_mesh_read(ID3D11DeviceContext* context);
    void cars_mesh_drop(bool all);
    void cars_bounds_lines();
    // 0.9.14: a draw's constant buffers recorded (and, with a copy, cbCamera and its cbPerObject copied); the meshes'
    // motion classes the bounds census chooses by (1 the player's car, 2 another moving object).
    void cars_cbs(ID3D11DeviceContext* context, CarsDraw& d, CarsFrameCopy* copy);
    void cars_motion_mesh(uint64_t key, CarsClass c);
    std::unordered_map<uint64_t, uint8_t> carsMotionMeshes_;

    // ---- 0.9.14: other cars' own motion (mod_cars_live.cpp, mod_cars_live_logic.h; ac_cars) ----
  public:
    void configure_cars(const CarsLiveSettings& s) { carsSettings_ = s; }
    // The hooks take draw_call_after for it (the launch's settings).
    bool cars_wanted() const { return carsSettings_.on && (fgenCaps_.load() || upWanted_); }
    // draw_call_after (any draw): eye 0's scene draws looked up; a representative draw's world matrix copied.
    void on_cars_draw(void* context, const SqvfrDrawCall* call);

  private:
    void cars_live_session_start();
    void cars_live_session_end();
    void cars_live_frame_begin(ID3D11DeviceContext* context);
    void cars_live_scene_end();  // eye 0's scene is complete: this frame's volumes made
    void cars_live_read(ID3D11DeviceContext* context);
    void cars_live_learned(const CarsLearnOut& o, double analysisMs);
    void cars_live_in(SqvfrVectorsView& in) const;  // the frame's volumes into a helper call (none: as before)
    void cars_live_out(const SqvfrVectorsView& in, const SqvfrVectorsOut& out);  // the helper's counts tallied
    void cars_live_summary();
    void cars_gate_lines();
    CarsLiveSettings carsSettings_;
    bool carsLive_ = false;
    CarsKnowledge carsK_;
    CarsTrigger carsTrig_;
    CarsTally carsT_;
    ID3D11Buffer* carsMatrices_ = nullptr;  // the representative draws' world matrices, 64 bytes each (never read back)
    uint32_t carsSlots_ = 0;                // used this frame
    std::vector<CarsRec> carsRecs_;
    std::vector<SqvfrVectorsVolume> carsVols_;
    CarsVolStats carsVs_;
    uint64_t carsPassFrame_ = UINT64_MAX, carsVolsFrame_ = UINT64_MAX;
    uint32_t carsDrawNo_ = 0, carsUncovered_ = 0, carsUncoveredLast_ = 0;
    double carsPassMs_ = 0;
    std::unordered_map<uint64_t, bool> carsCandidate_;  // an unknown mesh: does its bound-buffer set mark it moving
    int carsLearn_ = 0;  // 0 idle, 1 recording the pair's first frame, 2 its second, 3 waiting for the read-backs
    CarsFrameCopy carsLCopy_[2];
    std::vector<CarsDraw> carsLDraws_[2];
    int64_t carsLQpc_[2] = {};
    uint64_t carsLScene_[2] = {};
    double carsLRecMs_ = 0;
    std::string carsLWhy_;
    int carsContiguousSaid_ = -2;
    CarsWheelMode carsModeSaid_ = CarsWheelMode::Unknown;
    bool carsCopyFailSaid_ = false;
    // 0.9.15: the bounds reader (mod_cars_live_logic.h "the bounds reader's budget").
    struct CarsBoundsCandRec {
        CarsBoundsCand c;
        ID3D11Buffer* vb = nullptr;  // the game's (referenced until the pass's end)
        ID3D11Buffer* ib = nullptr;
        uint32_t stride = 0, vbOffset = 0, ibOffset = 0, start = 0, count = 0;
        int32_t baseVertex = 0;
        bool indexed = false, index32 = false;
        uint32_t model = 0;
    };
    struct CarsBoundsJob {
        uint64_t mesh = 0;
        size_t vbCopy = 0;
        ID3D11Buffer* ibCopy = nullptr;
        uint32_t vbBytes = 0, ibBytes = 0, vbOffset = 0, stride = 0, start = 0, count = 0;
        int32_t baseVertex = 0;
        bool indexed = false, index32 = false;
        double maxM = kCarsPartMaxM;
    };
    struct CarsBoundsBatch {
        uint64_t frame = 0;
        std::vector<ID3D11Buffer*> vbCopies;
        std::vector<CarsBoundsJob> jobs;
    };
    std::vector<CarsBoundsCandRec> carsBCands_;
    std::vector<CarsBoundsBatch> carsBBatches_;
    uint32_t carsNoVol_ = 0, carsBodies_ = 0;  // this frame's body draws of models without / with a volume
    uint32_t carsModeSkips_ = 0;  // 0.9.16: this frame's wheel draws not copied (the wheel mode not measured yet)
    void cars_bounds_scene_end(ID3D11DeviceContext* context);
    void cars_bounds_read(ID3D11DeviceContext* context);
    void cars_bounds_drop();
    void cars_models_said();  // a line per model whose volumes changed source

    // ---- 0.9.17: the fence measure and plain QVFR's cycle (mod_fence.cpp, mod_fence_logic.h, mod_fence_draw.h) ----
    void fence_session_start();
    void fence_session_end();
    void fence_frame_begin(ID3D11DeviceContext* context);
    void fence_draw_before(ID3D11DeviceContext* context);    // an eye's scene draw: the census, the guard (phase i)
    void fence_draw_after_w1(ID3D11DeviceContext* context);  // right before the draw: the census's path, the guard
    void fence_draw_after(ID3D11DeviceContext* context);
    void fence_scene_end(ID3D11DeviceContext* context, int e);   // the eye's and its focus view's scene measured
    void fence_resolve_seen(int e, void* dst, uint32_t format);  // the game's ResolveSubresource of the scene colour
    void fence_post_start(ID3D11DeviceContext* context, int e);  // the marker after a ResolveSubresource
    void fence_post_draw_after(ID3D11DeviceContext* context);    // the marker after a resolve draw
    void fence_focus_marker(ID3D11DeviceContext* d, int v, int e, uint32_t fw, uint32_t fh);  // in W2's atlas list
    void fence_focus_final(ID3D11DeviceContext* context, int v, uint64_t frame);  // eye 0's focus picture measured
    void fence_read(ID3D11DeviceContext* context, bool wait);
    void fence_phase_apply(int phase);
    void fence_lines(int phase, bool final);
    void fence_census_line(bool final);
    void fence_event_line(int view, uint64_t frame, const FenceStep& s, uint32_t tw);
    void fence_capture_take(ID3D11DeviceContext* context, uint64_t frame, const FenceStep& s, uint32_t tw);
    void fence_capture_read(ID3D11DeviceContext* context, bool wait);
    UmMarker fence_marker_now(int view) const;
    bool fence_marker_into(ID3D11DeviceContext* context, int e, ID3D11Resource* target, DXGI_FORMAT format);
    ID3D11ShaderResourceView* fence_scene_view();
    FenceSettings fenceSettings_;
    bool fenceOn_ = false;            // the measure runs this session (ac_qvfr_ab, not set aside)
    bool fenceCycle_ = false;         // ... and the phases switch (a QVFR session)
    FenceVariant fenceVar_;           // this frame's switches (all off outside the cycle)
    int fencePhase_ = -1;             // this frame's phase (kFenceStock in the off test)
    uint64_t fenceFrames_ = 0;        // the session's frames the cycle counted
    bool fenceA2c_ = false;           // the draw about to go on is an eye scene draw with alpha-to-coverage
    bool fenceGuardRestore_ = false;  // phase i changed this draw's sample mask: put back after it
    ID3D11BlendState* fenceGuardBlend_ = nullptr;
    float fenceGuardFactor_[4] = {};
    UINT fenceGuardMask_ = 0xffffffffu;
    bool fenceSavedFollow_ = true, fenceSavedW4_ = true;  // phases b, g: the values put back
    FenceDraw fenceDraw_;
    struct FencePending {
        ID3D11Buffer* staging = nullptr;
        uint64_t frame = 0;
        int view = 0;  // 0 the eye, 1 its focus view's scene, 2 its focus picture
        int phase = 0;
        uint32_t tw = 0, th = 0;
        int64_t qpc = 0;
    };
    std::vector<FencePending> fencePending_;
    uint64_t fenceDropped_ = 0, fenceWaited_ = 0;
    FenceTracker fenceTrack_[3];
    FenceTally fenceTally_[kFencePhases + 1][3];
    int64_t fenceLastQpc_[3] = {};
    int fenceLastPhase_[3] = {-1, -1, -1};
    std::vector<FenceTile> fenceFocusMixed_;  // the focus view's scene tiles' mixed shares (its picture's)
    uint64_t fenceFocusMixedFrame_ = UINT64_MAX;
    // A frame's record for the event lines (indexed by frame % kFenceRec).
    static constexpr int kFenceRec = 64;
    struct FenceRec {
        uint64_t frame = UINT64_MAX;
        double intervalMs = 0, boxDeg = 0;
        int phase = -1;
        uint32_t a2c = 0;        // eye 0's alpha-to-coverage scene draws
        uint32_t masks[4] = {};  // sample masks seen on them (the first 4 distinct)
        uint32_t nMasks = 0;
        const void* blends[4] = {};  // blend state objects seen on them
        uint32_t nBlends = 0;
        std::string work;      // the mod's periodic work that frame
        uint32_t resolve = 0;  // eye 0's scene resolved by: 1 ResolveSubresource, 2 a draw (both: 3)
    };
    FenceRec fenceRec_[kFenceRec];
    int64_t fenceFrameQpc_ = 0;
    float fenceBoxLast_[2] = {};
    bool fenceBoxKnown_ = false;
    uint32_t fenceEventsSaid_ = 0;
    uint64_t fenceSizeMark_ = 0;
    // The census: per alpha-to-coverage pixel shader of eye 0's scene (the first kFenceCensusMax).
    static constexpr size_t kFenceCensusMax = 24;
    struct FenceCensus {
        const void* ps = nullptr;
        uint64_t hash = 0;
        bool identified = false;
        uint32_t facts = 0;
        bool posTwin = false, scaleTwin = false, msDims = false, seen = false;
        uint64_t vsHash = 0;
        bool vsIdentified = false, vsNvTwin = false, vsInstTwin = false;
        uint64_t draws = 0, doubled = 0, redrawn = 0, alone = 0;
        uint32_t masks = 0;  // OR of the sample masks seen
        std::string asmText;
    };
    std::vector<FenceCensus> fenceCensus_;
    int fenceCensusAt_ = -1;  // this draw's census entry
    // The scene colour's view, the resolve targets the marker goes into, their views.
    ID3D11ShaderResourceView* fenceSceneSrv_ = nullptr;
    const void* fenceSceneSrvOf_ = nullptr;
    void* fenceResolve_[2] = {};
    DXGI_FORMAT fenceResolveFmt_[2] = {};
    uint64_t fenceResolveFrame_[2] = {UINT64_MAX, UINT64_MAX};
    uint64_t fenceMarked_[2] = {UINT64_MAX, UINT64_MAX};
    ID3D11RenderTargetView* fenceMarkRtv_[2] = {};
    const void* fenceMarkRes_[2] = {};
    DXGI_FORMAT fenceMarkFmt_[2] = {};
    bool fenceMarkSaid_ = false, fenceFocusMarkSaid_ = false, fenceMeasureSaid_ = false;
    int32_t fenceFocusMarkRect_[2][4] = {};  // the marker in each focus picture (w 0: none), left out of its measure
    uint64_t fenceFocusUnmatched_ = 0;       // focus pictures measured without their scene's mixed shares
    uint64_t fenceResolves_[4] = {};         // eye 0's frames by how its scene was resolved (none, RS, a draw, both)
    uint64_t fenceOffThread_ = 0;            // focus pictures composed off the render thread (not measured)
    // ac_fence_capture: a ring of eye 0's tone-mapped pixels and mixed flags, crops of the first large events.
    static constexpr int kFenceRing = 6, kFenceCaptures = 3, kFenceCropMax = 512;
    struct FenceRingSlot {
        ID3D11Texture2D* colour = nullptr;
        ID3D11Texture2D* mixed = nullptr;
        ID3D11UnorderedAccessView* colourUav = nullptr;
        ID3D11UnorderedAccessView* mixedUav = nullptr;
        uint64_t frame = UINT64_MAX;
        uint32_t w = 0, h = 0;
    };
    FenceRingSlot fenceRing_[kFenceRing];
    struct FenceCaptureRead {
        ID3D11Texture2D* colour = nullptr;
        ID3D11Texture2D* mixed = nullptr;
        uint64_t frame = 0, eventFrame = 0;
        int32_t rect[4] = {};
        int index = 0;
    };
    std::vector<FenceCaptureRead> fenceCaptureReads_;
    int fenceCaptures_ = 0;
    std::wstring fenceCaptureDir_;

    // ---- 0.9.18: the resolve watch, its diff measure and capture, its trial (mod_resolve_watch.cpp,
    // mod_resolve_draw.h) ----
    static constexpr int kResolveRec = 8;
    struct ResolveFrame {
        uint64_t frame = UINT64_MAX;
        double intervalMs = 0;
        int64_t qpc = 0;
        int phase = -1;
        uint32_t work = 0;
        ResolveEyeRec eye[2];
    };
    struct ResolveSeed {  // phase j: the eye's ResolveSubresource done by the game's resolve draw this frame
        uint64_t frame = UINT64_MAX;
        void* dst = nullptr;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN, texFormat = DXGI_FORMAT_UNKNOWN;
    };
    struct ResolveLuma {
        ID3D11Texture2D* tex = nullptr;
        ID3D11RenderTargetView* rtv = nullptr;
        ID3D11ShaderResourceView* srv = nullptr;
        uint64_t frame = UINT64_MAX;
        uint32_t w = 0, h = 0;
    };
    struct ResolvePending {
        ID3D11Buffer* staging = nullptr;
        uint64_t frame = 0;
        int eye = 0;
        uint32_t n = 0, total = 0;
    };
    struct ResolveMeasured {
        uint64_t frame = 0;
        ResolveDiff d;
    };
    struct ResolveWaiting {
        uint64_t frame = 0;
        int eye = 0;
        uint32_t by = 0;
    };
    struct ResolveCapture {
        int index = 0, eye = -1;
        uint64_t frame = UINT64_MAX, tilesFrame = 0;
        ID3D11Texture2D* before = nullptr;  // the eye's copy of the frame before
        ID3D11Texture2D* now = nullptr;     // ... of the frame
        ID3D11Buffer* tiles = nullptr;      // the tile differences, read back for the crops
        uint32_t tw = 0, th = 0, w = 0, h = 0;
        bool beforeSaved = false, nowSaved = false, afterDone = false, afterSaved = false, tilesBack = false;
        bool cropBefore = false, cropNow = false;  // the crops queued
        std::vector<uint32_t> tileSums;
        std::string tag;
    };
    void resolve_session_start();
    void resolve_session_end();
    void resolve_frame_begin(ID3D11DeviceContext* context);
    ResolveEyeRec* resolve_eye(int e);  // this frame's record of eye `e` (null: off, or no eye)
    void resolve_bind(BindKind kind);
    void resolve_post_start(int e);
    void resolve_draw(ID3D11DeviceContext* context);        // a draw about to go on: scene draws, the window's draws
    void resolve_draw_after(ID3D11DeviceContext* context);  // the resolve draw found and recorded; phase k
    void resolve_rs(void* dst, void* src);                  // the watch's note of the game's ResolveSubresource
    void resolve_call(ResolveCallKind kind, void* resource, uint32_t type);
    void resolve_describe(void* resource, ResolveCall& c) const;
    bool resolve_w4_seed(int e);  // in w4_chain_reset: phase j's resolve as W4's resolve pass
    void resolve_eye_end(ID3D11DeviceContext* context, int e);
    uint32_t resolve_work(int e) const;
    std::string resolve_w4_text(int e) const;
    void resolve_watch_line(int e, const ResolveEyeRec& r, const ResolveFrame& f, int64_t qpc);
    void resolve_measure(ID3D11DeviceContext* context, int e, bool watched);
    void resolve_capture_step(ID3D11DeviceContext* context, int e, bool watched, void* fin,
                              const D3D11_TEXTURE2D_DESC& fd, const ResolveLuma& before);
    void resolve_capture_crops(ID3D11DeviceContext* context, const std::vector<uint32_t>& tiles);
    void resolve_cap_drop();
    uint64_t resolve_cap_bytes() const;
    void resolve_read(ID3D11DeviceContext* context, bool wait);
    void resolve_diff_lines(bool final);

    // ---- 0.9.19: the resolve fix (mod_resolve_fix.cpp; ac_resolve_fix, ini only, default 1) ----
    void resolve_fix_session_start();
    void resolve_fix_session_end();
    void resolve_fix_frame_begin();
    bool resolve_fix_now() const;  // this frame's: the setting, phase j forcing it on, phases k and l off
    // After the eye's resolve draw (found by resolve_draw_after): recorded for the fix and phase j.
    void resolve_fix_record(ID3D11DeviceContext* context, int e);
    // The game's ResolveSubresource of eye `e`'s scene that W0 would replace by its plain average (w x h its part):
    // true when it was resolved the game's way instead.
    bool resolve_fix_rs(ID3D11DeviceContext* context, int e, void* dst, void* src, uint32_t format, uint32_t w,
                        uint32_t h);
    void resolve_fix_eye_end(int e);          // the eye's counts (the focus picture followed or not)
    bool resolve_fix_pass(int e, W4Pass& p);  // the upscaler's focus input: the recording as W4's resolve pass
    void resolve_fix_why_line(int e, ResolveFixWhy why, const ResolveFixCall& call);
    bool resolveRecord_ = false;    // the game's resolve draw recorded this session (the fix or phase j)
    bool resolveFixLines_ = false;  // a session where W0 replaces the eye's ResolveSubresource: the fix's lines
    ResolveFix resolveFix_;
    ResolveFixCounts resolveFixC_;
    uint64_t resolveDrawFrame_[2] = {UINT64_MAX, UINT64_MAX};   // the eye's resolve draw found this frame
    uint64_t resolveFixFrame_[2] = {UINT64_MAX, UINT64_MAX};    // the eye resolved the game's way this frame
    uint64_t resolveFixRsFrame_[2] = {UINT64_MAX, UINT64_MAX};  // a ResolveSubresource of the eye's scene this frame
    uint64_t resolveFixPost_[2] = {UINT64_MAX, UINT64_MAX};     // the eye's post started this frame
    bool resolveFixSaid_[static_cast<int>(ResolveFixWhy::Count)] = {};
    bool resolveFixNoneSaid_ = false, resolveFixFocusSaid_ = false;
    uint32_t resolveFixRecordLines_ = 0;
    ResolveFixKey resolveFixKey_;  // what the last recording was made for (a change said)
    ResolveSettings resolveSettings_;
    bool resolveOn_ = false;                              // the record runs this session (the watch or a trial phase)
    bool resolveTrialJ_ = false, resolveTrialK_ = false, resolveTrialL_ = false;  // the cycle names phase j / k / l
    ResolveDraw resolveDraw_;
    ResolveFrame resolveRec_[kResolveRec];
    ResolveSession resolveSession_;
    uint64_t resolveLast_[2] = {UINT64_MAX, UINT64_MAX};
    int64_t resolveLastQpc_[2] = {};
    bool resolvePostStarted_[2] = {};
    void* resolveFinal_[2] = {};       // each eye's final (compared and described only)
    uint64_t resolveGameVs_ = 0;       // the recorded resolve draw's vertex shader (W4's pass record)
    ResolveSeed resolveSeed_[2];
    ResolveTrialCounts resolveTrial_[3];  // [0] phase j, [1] phase k, [2] phase l
    ResolveLuma resolveLuma_[2][3];
    ID3D11ShaderResourceView* resolveFinalSrv_[2] = {};
    const void* resolveFinalSrvOf_[2] = {};
    ID3D11Texture2D* resolveFinalCopy_[2] = {};
    std::vector<ResolvePending> resolvePending_;
    std::vector<ResolveMeasured> resolveDiffs_[2];
    std::vector<ResolveWaiting> resolveWaiting_;
    size_t resolveMeasured_ = 0, resolveApart_ = 0, resolveControlJudged_ = 0, resolveControlApart_ = 0;
    ResolveCapture resolveCap_;
    ID3D11Texture2D* resolvePrev_[2] = {};  // the capture's copy of each eye's final, the frame before's
    uint64_t resolvePrevFrame_[2] = {UINT64_MAX, UINT64_MAX};
    int resolveCaptures_ = 0;
    bool resolveCapStopped_ = false, resolveLumaSaid_ = false;
    std::string resolveCapStamp_;
    int64_t resolveFrameQpc_ = 0, resolveSessionQpc_ = 0;
    int resolvePhase_ = -1;
    uint64_t resolvePhaseSwitch_ = UINT64_MAX, resolveCapWork_ = UINT64_MAX, resolveSizeMark_ = 0;
};

}  // namespace acmod
