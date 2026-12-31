// sim-qvfr-ac.dll: Sim-QVFR's own mod for Assetto Corsa (acs.exe, D3D11, VR through OpenVR -> OpenComposite -> OpenXR),
// built with the mod SDK alone (mod_api.h, mod.hpp) like any community mod: it reaches the core only through the host
// table. Stage W0 of its QVFR, "widened MSAA buffers only" (mod_w0.h): the layer offers the game the periphery's eye
// size (qvfr_focus_own_targets) and the game renders each eye exactly as it natively would at that size; only its
// eye-size multisampled textures are created wider (the room a focus view will take); the headset shows the eyes as the
// game drew them (no atlas: nothing composed). The multi-view shader service is installed with device creation kept
// hooked, its twins at slots 8 and 9 (counted, not bound), the MS-dims twins swapped in for the game's readers of a
// widened texture's size, asked-size copies for the game's shaders the service never saw made (its seen marks), and the
// game's copies and resolves between a widened texture and one of the asked size done on the eye's part (D3D11 drops
// them). The log-only probe (mod_probe.h) stays as a diagnostic: its first frames off by default
// (ac_probe), two driving frames described by default (ac_probe_at, an ini-only key: "600,1500" unless set; "none" for
// none). [mod_ac] keys: settings.json.
//
// Stage W1 (0.4.0, ac_w1, default 0; mod_w1_logic.h): every scene draw into the widened targets also draws a second view
// into the room beside the eye (NVIDIA's multi-view rendering through the twins at vertex slot 8, or instancing), with
// the eye's own camera, checked against the eye's part; the eye's part, and the headset, stay as W0's (stock).
//
// Stage W3 (0.6.0, ac_w3 with ac_w2, default 0; mod_w3_logic.h): the box follows the core's every frame (gaze and
// convergence), the focus view's size follows the headset menu live (qvfr_live_resolution 1) inside a room sized once,
// and W3's compares judge what the player sees.
//
// Stage W4 (0.7.0, ac_w4 with ac_w2, default 0; mod_w4_logic.h): the focus picture by the game's own post-processing
// replayed on the focus view (each eye's post passes recognised, their pixel shaders run again at the focus view's size
// with the eye's glare, exposure and dither), W3's transfer only where the chain isn't the known one.
//
// 0.8.0: W4's passes recognised by their structure where the shaders aren't the known ones (proven by a replay check
// before they're shown), the game's ResolveSubresource taken as the resolve, every fall-back reason counted; W3's focus
// compare tells detail from look. Stage W5 (ac_w5, default 0; mod_w5_logic.h): instancing ready for the headset: what it
// can't double redrawn for the second view, every scene draw counted by kind and way, the ones left to the eye alone
// named, the backend A/B (ac_w5_ab_frames) and the same-session fallback test (ac_w5_refuse_after).
//
// 0.8.1: input layouts the game made before the layer loaded measured (mod_layout_probe.h, the core's input echoes:
// ac_w5_layout_probe, on with ac_w5): a per-vertex one doubles by instancing instead of being redrawn; the redrawn draws
// counted by reason; the refusal test's frame with the A/B said; W3's focus compare's mean told detail from look (with
// the interior's signed offset beside it); the box's latency logged (ac_w3_box_at_eye, default 0: take the box again at
// the first eye's scene start when a newer locate came).
//
// 0.9.0, release preparation: the shipped behaviour by default with a clean [mod_ac] (W2..W5 on: the focus view drawn
// with the eye by multi-view, NVIDIA's or instancing, the box following, live sizes, the game's post replayed, the
// instancing fallback ready; ac_w3_box_at_eye 1); every stage switch an ini-only developer override; the player's page
// (settings.json) only "Focus box follows"; the self-checks, summaries, verdicts, A/B frames, GPU timings, the probe's
// described frames and the saves off unless ac_checks=1 (or their own keys), a health line instead; the setups it can't
// run on refused before QVFR starts (no CSP, CSP's single-pass stereo, no multi-view service) and a session given up when
// its targets weren't widened or nothing composed (mod_release_logic.h), each with "Sim-QVFR is off" and one log line;
// W3's judge in linear light, the look's offset and the seam beyond detail (mod_w3_logic.h).
//
// Stage W2 (0.5.0, ac_w2, default 0; mod_w2_logic.h): that second view is the FOCUS VIEW (the eye's camera, its projection
// narrowed to the focus box, into a viewport of the focus view's size in the room); its final picture a colour transfer
// of the eye's own post; the four views handed to the core's compositor through the SDK (qvfr_views_atlas_rects, the
// record by qvfr_take_frame): the headset shows the eyes at the periphery's size with the focus picture composed in.
//
// 0.9.4 (development's, the published number): Custom Shaders Patch's single-pass stereo read where newer CSP
// keeps it ([SINGLE_PASS_STEREO_REAL] ENABLED), a leftover switch CSP no longer uses not read, CSP's version and files
// in the setup line (csp_setup.h). The unreleased work after 0.9.3 on this line (the focus mask, the probes, frame
// generation's inputs) carries the numbers 0.9.5 to 0.9.9 and ships as 0.9.9.
//
// 0.9.8: frame generation's inputs (ac_framegen, ini only, off by default; mod_fgen_logic.h): motion vectors and depth
// for the four views made by the core's vector helper from cbCamera on the GPU and the mod's sample-0 depth copies,
// handed over by framegen_view; drawn only while the core's frame generation wants vectors.
//
// 0.9.9: the jitter probe's judge settles the sign per eye and axis over its window; the fg-vectors check judges only
// texels where zero vectors can't fit as well; the UI mask (ac_fg_ui_mask): the HUD's draw drawn again into a coverage
// of the mod's and handed over as 1 - coverage laid out as the atlas (mod_fgen.cpp).
//
// 0.9.10, diagnostics only (nothing drawn or changed for the picture): the fg-vectors check's misses mapped on the eye,
// by distance and vector length, with the head-only and the world's vectors tried on them (ac_checks with ac_framegen,
// lines after the gate's); the frame generation probe (ac_fg_probe) watches the HUD draw over the whole session and
// takes census frames of what else could be the HUD.
//
// 0.9.11: the four views through the core's upscaler service (ac_upscale, ini only, off by default; mod_upscale_logic.h):
// DLAA on the eyes' resolved scene, DLAA or super resolution on the focus views inside W4's replay, the jitter through
// the located FOV and the focus remap, the vectors by the helper; its gates with ac_checks. The UI mask follows every HUD
// shader reading the learned UI target; frame generation's head box default 1.45 m to either side; the cars census
// (with ac_fg_probe, log only: mod_cars_logic.h).
//
// 0.9.12: W4 replays up to three extra per-pixel passes before the tone pass, W3's transfer fits a low quantile
// (ac_w2_fit; issue 126). The focus views are upscaled at their eye's resolve every frame whether or not W4 replays
// (W4's replay and W3's transfer read the same upscaled colour; a focus view drawn smaller works on both paths); the
// fg-vectors check takes the jitter of both its frames out; the dlss-steady control's window starts at the session's
// first still moment; the cars census copies every scene draw's world matrix on its pairs and classes what moves.
//
// 0.9.14: other cars' own motion (ac_cars, ini only; on with ac_framegen or ac_upscale; mod_cars_live_logic.h): what a car
// is learned from late read-backs of learning pairs, each representative body or wheel draw's world matrix copied on the
// GPU, handed to the helper as moving volumes (a box per body, a cylinder per wheel) for every view and purpose.
//
// 0.9.22: DLSS / FSR and frame generation are the player's features (mod_player_logic.h): the launch's [dlss] on and
// the core's frame generation switch drive them, ac_upscale and ac_framegen are developer overrides (unset: the
// player's; 0 never; 1 the developer path), the other cars' motion on with either; a setup either can't run on is
// refused with the headset's notice and one line; the surface gate proves a run on shipped defaults from its log.
//
// 0.9.26: the atlas reads each eye from the game's own final (through OpenComposite's copy of it), not the swapchain
// image the core hands over already released (Varjo's runtime reads those back black); a copy held at OpenComposite's
// copy once the final is seen written after it; ac_w2_eye_source (ini only) forces either read for an A/B.
#include <atomic>
#include <cmath>
#include <cstring>

#include <windows.h>
#include <d3d11.h>
#include <shlobj.h>

#include "mod.hpp"
#include "mod_hooks.h"
#include "mod_probe.h"
#include "mod_release_logic.h"
#include "mod_w0.h"

namespace {

constexpr const char* kGameId = "ac";
constexpr const char* kVersion = "0.9.26";
// 0.9.22: the player's own settings (settings.json), counted by the surface gate.
constexpr const char* kPlayerKeys[] = {"ac_w3_follow"};
// The multi-view twins' remap slots: the game binds a 1344-byte buffer at VS slot 13 (the default) in its eye passes;
// slots 8 (vertex) and 9 (pixel) are free there (the probe's census of the stock game). The pixel slot's buffer holds
// both pixel twins' constants (mod_multi_view.hpp MultiViewPixelConstants).
constexpr uint32_t kVertexRemapSlot = 8, kPixelRemapSlot = 9;
// 0.9.0: the ini-only developer keys of [mod_ac] (settings.json shows only ac_w3_follow): named in the start line when
// the ini sets them, so a support log says the launch wasn't the shipped one.
constexpr const char* kDeveloperKeys[] = {"ac_checks",
                                          "ac_widen",
                                          "ac_room_percent",
                                          "ac_widen_report_asked",
                                          "ac_unseen_copy",
                                          "ac_widen_any_bind",
                                          "ac_copy_fix",
                                          "ac_depth_copy_fix",
                                          "ac_stretch_measure",
                                          "ac_sample_scale",
                                          "ac_sample_scale_fail",
                                          "ac_dump_shaders",
                                          "ac_save",
                                          "ac_probe",
                                          "ac_probe_frames",
                                          "ac_probe_every",
                                          "ac_probe_at",
                                          "ac_w1",
                                          "ac_w1_instancing",
                                          "ac_w1_ab",
                                          "ac_w1_views_per_draw",
                                          "ac_w1_pixel_twins",
                                          "ac_w2",
                                          "ac_w2_follow",
                                          "ac_w2_residual",
                                          "ac_w2_ab",
                                          "ac_w2_fit",
                                          "ac_w2_monotone",
                                          "ac_w2_eye_source",
                                          "ac_w3",
                                          "ac_w3_room_mb",
                                          "ac_w3_box_at_eye",
                                          "ac_w4",
                                          "ac_w4_shaders",
                                          "ac_w4_structure",
                                          "ac_w5",
                                          "ac_w5_redraw",
                                          "ac_w5_ab_frames",
                                          "ac_w5_refuse_after",
                                          "ac_w5_layout_probe",
                                          "ac_without_csp",
                                          "ac_fg_probe",
                                          "ac_sweep_sizes",
                                          "ac_cost_window",
                                          "ac_jitter_probe",
                                          "ac_stock_plain",
                                          "ac_framegen",
                                          "ac_fg_box",
                                          "ac_fg_ui_mask",
                                          "ac_upscale",
                                          "ac_upscale_selftest",
                                          "ac_upscale_jitter",
                                          "ac_jitter_always",
                                          "ac_upscale_clamp",
                                          "ac_upscale_depth",
                                          "ac_upscale_eyes",
                                          "ac_upscale_focus",
                                          "ac_upscale_ab",
                                          "ac_upscale_mask_inputs",
                                          "ac_upscale_measure",
                                          "ac_upscale_ab_phases",
                                          "ac_upscale_ab_frames",
                                          "ac_upscale_ab_marker",
                                          "ac_upscale_ab_marker_x",
                                          "ac_upscale_ab_marker_y",
                                          "ac_upscale_watch",
                                          "ac_upscale_tonemap",
                                          "ac_stall_watch",
                                          "ac_w4_check_resolve",
                                          "ac_w4_side_whole",
                                          "ac_look_probe",
                                          "ac_cars",
                                          "ac_qvfr_ab",
                                          "ac_qvfr_ab_phases",
                                          "ac_qvfr_ab_frames",
                                          "ac_qvfr_ab_marker",
                                          "ac_fence_capture",
                                          "ac_resolve_watch",
                                          "ac_resolve_capture",
                                          "ac_resolve_fix"};

// Each entry the core calls is wrapped: nothing thrown crosses the ABI.
template <class F> void safely(const SqvfrHost* host, const char* where, F&& f) {
    try {
        f();
    } catch (...) {
        if (host && host->log) {
            const std::string line = std::string("ac: an exception in ") + where + ": ignored";
            host->log(SQVFR_LOG_INFO, line.c_str());
        }
    }
}

// ---- 0.9.0: the setup checks before QVFR starts (mod_release_logic.h) ----

// The process is the game (acs.exe): the checks read the game's folder (a test program isn't the game).
bool is_game_process(std::wstring* folder) {
    wchar_t path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (!n || n >= MAX_PATH)
        return false;
    std::wstring p(path, n);
    const size_t slash = p.find_last_of(L"\\/");
    if (folder)
        *folder = slash == std::wstring::npos ? std::wstring() : p.substr(0, slash);
    const std::wstring name = slash == std::wstring::npos ? p : p.substr(slash + 1);
    return _wcsicmp(name.c_str(), L"acs.exe") == 0;
}

// CSP's setup (csp_setup.h, shared with the launcher's card).
acmod::CspSetup read_csp(const std::wstring& game, std::wstring& userFile) { return acmod::read_csp_setup(game, userFile); }

// A path for the log (UTF-8), the user's profile folder as %USERPROFILE%: reports are posted publicly and the
// profile folder carries the player's name.
std::string log_path(const std::wstring& path) {
    std::wstring p = path;
    wchar_t profile[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH);
    if (n && n < MAX_PATH && p.size() >= n && _wcsnicmp(p.c_str(), profile, n) == 0)
        p = L"%USERPROFILE%" + p.substr(n);
    const int len = WideCharToMultiByte(CP_UTF8, 0, p.c_str(), static_cast<int>(p.size()), nullptr, 0, nullptr, nullptr);
    std::string s(len > 0 ? len : 0, '\0');
    if (len > 0)
        WideCharToMultiByte(CP_UTF8, 0, p.c_str(), static_cast<int>(p.size()), s.data(), len, nullptr, nullptr);
    return s;
}

// The core has what W0 needs: texture widening (and the MS-dims twins with it) and the D3D11 hooks.
bool core_has_w0(const SqvfrHost* h) {
    return h && h->size >= offsetof(SqvfrHost, texture_widened) + sizeof(h->texture_widened) && h->texture_widen &&
           h->texture_widened && h->d3d11_hooks_install && h->d3d11_hooks_uninstall && h->d3d11_hooks_rescan;
}

class AssettoCorsa final : public sqvfr::Mod {
public:
    explicit AssettoCorsa(const SqvfrHost* host) : host_(host), probe_(host), w0_(host) {}

    // QVFR (W0): on with a core that has the entries it needs, else the game as stock.
    int32_t has_qvfr() override { return core_has_w0(host_) ? 1 : 0; }
    // Composed by the D3D11 compositor, as separate views (one image per eye, submitted full-rect by OpenComposite), the
    // focus views the mod's own images: the layer offers the periphery's size alone. W0/W1 hand no atlas (null each
    // frame): the headset shows the two eyes as the game drew them. W2 (ac_w2) hands the four views and their record.
    int32_t qvfr_composable() override { return 0; }
    int32_t qvfr_compose_d3d11() override { return 1; }
    int32_t qvfr_separate_views() override { return 1; }
    int32_t qvfr_focus_own_targets() override { return 1; }
    void* qvfr_views_atlas_rects(void* const (&eyes)[2], const int32_t (&rects)[2][4], float (&uv)[4][4]) override {
        void* atlas = nullptr;
        safely(host_, "qvfr_views_atlas_rects", [&] {
            if (w0Attached_ && w0_.w2_settings().on)
                atlas = w0_.w2_atlas(eyes, rects, uv);
        });
        return atlas;
    }
    // The atlas's cell (0.9.1): W2's atlas is two cells wide and high, each view's region inside one, held at the
    // largest focus view the room takes. The core's focus layer (a test's [experiment] focus_layer=1 only for this game
    // in 2.0.3) reads it to know a scene atlas and to size the focus views' own swapchain once; the run report names it
    // (output 0: no VRAM census).
    void qvfr_target_sizes(int32_t (&render)[2], int32_t (&output)[2]) override {
        render[0] = render[1] = output[0] = output[1] = 0;
        safely(host_, "qvfr_target_sizes", [&] {
            if (w0Attached_ && w0_.w2_settings().on)
                w0_.w2_atlas_cell(render);
        });
    }
    bool qvfr_take_frame(SqvfrViews4Frame& frame) override {
        bool ok = false;
        safely(host_, "qvfr_take_frame", [&] { ok = w0Attached_ && w0_.w2_settings().on && w0_.w2_take_frame(frame, true); });
        return ok;
    }
    bool qvfr_latest_frame(SqvfrViews4Frame& frame) override {
        bool ok = false;
        safely(host_, "qvfr_latest_frame",
               [&] { ok = w0Attached_ && w0_.w2_settings().on && w0_.w2_take_frame(frame, false); });
        return ok;
    }
    void qvfr_note_views(const SqvfrView* views, uint32_t count) override {
        safely(host_, "qvfr_note_views", [&] {
            w0_.fg_thread(1);
            w0_.w2_note_views(views, count);
        });
    }
    // 0.9.6, the jitter-follow probe (ac_jitter_probe): inside its window the located FOV moved by a known offset.
    void qvfr_jitter_views(SqvfrView* views, uint32_t count) override {
        safely(host_, "qvfr_jitter_views", [&] { w0_.jitter_views(views, count); });
    }
    void qvfr_set_gaze(const float (&tan)[2][2], const int32_t (&valid)[2], bool sample) override {
        safely(host_, "qvfr_set_gaze", [&] { w0_.w2_set_gaze(tan, valid, sample); });
    }
    void qvfr_set_fixation_aim(const float (&tan)[2], bool valid) override {
        safely(host_, "qvfr_set_fixation_aim", [&] { w0_.w2_set_aim(tan, valid); });
    }
    double qvfr_fixation_m() override {
        double m = 0;
        safely(host_, "qvfr_fixation_m", [&] { m = w0_.w2_fixation_m(); });
        return m;
    }
    int32_t qvfr_multi_view() override { return w0_.w2_multi_view(); }
    // 0.9.8: frame generation's inputs (ac_framegen; mod_fgen_logic.h): vectors and depth for the eyes and their focus
    // views, made by the core's helper. 0.9.9: the UI mask once the HUD's draw is being drawn into it (ac_fg_ui_mask).
    SqvfrFramegenCaps framegen_caps() override {
        SqvfrFramegenCaps c = sqvfr::sized<SqvfrFramegenCaps>();
        if (w0_.fgen_caps())
            c.vectors = c.depth = c.focusVectors = 1;
        if (w0_.fgen_caps() && w0_.fgen_ui_caps())
            c.uiMask = 1;
        return c;
    }
    // 0.9.9: the HUD's coverage for the atlas qvfr_views_atlas_rects just gave (R8, 1 - coverage), or null.
    void* qvfr_ui_mask() override {
        void* mask = nullptr;
        safely(host_, "qvfr_ui_mask", [&] {
            if (w0Attached_ && w0_.w2_settings().on)
                mask = w0_.fgen_ui_mask();
        });
        return mask;
    }
    bool framegen_view(int32_t view, SqvfrFramegenView& out) override {
        bool ok = false;
        safely(host_, "framegen_view", [&] { ok = w0Attached_ && w0_.fgen_view(view, out); });
        return ok;
    }
    // 0.9.5: the focus mask (mod_mask_logic.h): the shape the compositor composes and the margin, at launch and live.
    void qvfr_set_focus_mask(bool on, const SqvfrFocusArea& area, int32_t marginTexels) override {
        safely(host_, "qvfr_set_focus_mask", [&] { w0_.mask_set(on, area, marginTexels); });
    }
    // ... and the part of the box the headset shows (all of it unless the runtime composes the views): in the mask.
    void qvfr_set_focus_visible(const float (&visible)[4]) override {
        safely(host_, "qvfr_set_focus_visible", [&] { w0_.mask_set_visible(visible); });
    }
    // W3 (ac_w3 with ac_w2): the focus view's sizes live (qvfr_set_live_layout's focus scales, inside the room sized once);
    // the periphery stays at the size the game made its eye targets at (the next race start). Otherwise: the launch's.
    int32_t qvfr_live_resolution() override { return liveSizes_.load() ? 1 : 0; }
    // ... and the periphery (its resolution, the eye scale) at the next race start: the game makes its eye targets once,
    // at its start (the headset menu's note on its resolution rows; a core before 2026-12-08 shows none).
    int32_t qvfr_periphery_next_start() override { return liveSizes_.load() ? 1 : 0; }
    void qvfr_set_live_layout(const SqvfrLayout& live) override {
        safely(host_, "qvfr_set_live_layout", [&] {
            if (!liveSizes_.load())
                return;
            w0_.w3_set_focus_scales(live.focus, live.focusHeight);
            if (!liveLayoutSaid_) {
                liveLayoutSaid_ = true;
                log(acmod::printf_string("ac mvr: W3 live sizes: the focus view's scales %.3f x %.3f of the native eye taken "
                                         "from the headset menu from the next frame (the periphery and the eye scale stay "
                                         "at the launch's: Assetto Corsa makes its eye targets once, at the race's start; "
                                         "a change there applies at the next race start)",
                                         live.focus, live.focusHeight));
            }
        });
    }
    void qvfr_set_live(double focusFraction, double focusFractionY, double, bool) override {
        safely(host_, "qvfr_set_live", [&] {
            if (!liveSizes_.load())
                return;
            w0_.w3_set_box(focusFraction, focusFractionY);
            // The mod's live switches (its page in the headset menu writes them; the core calls here after each change).
            w0_.w3_set_live_switches(toggle("ac_w3_follow"), sqvfr::setting_int(host_, "ac_w2_residual", -1));
            w0_.w4_set_live(toggle("ac_w4"));
        });
    }
    // OpenComposite games destroy swapchains off the frame thread in some runtimes (ACC); AC's measured runs did it on
    // the frame thread, where this changes nothing (the core defers only a destroy on another thread).
    int32_t defer_swapchain_destroy() override { return 1; }
    int32_t observes_d3d11() override { return 1; }

    void instance_created(const wchar_t* ini, const wchar_t* mode) override {
        safely(host_, "instance_created", [&] {
            configure();
            // 0.9.5, the off test ([experiment] qvfr_off_test=1): the core skips the mod's qvfr_start then (xr_layer.cpp:
            // "QVFR's start skipped"), so the stock measure is entered here, at xrCreateInstance, as in qvfr_start.
            if (core_has_w0(host_) && sqvfr::qvfr_off_test(host_, SQVFR_QVFR_OFF_TEST_START))
                enter_stock("at xrCreateInstance");
            install_multi_view(ini);
            std::string at;
            for (uint64_t n : probe_.at_pending())
                at += acmod::printf_string("%s%llu", at.empty() ? "" : ",", static_cast<unsigned long long>(n));
            log(acmod::printf_string("ac: mod %s (SDK, ABI %u): W0, the eye-size multisampled textures widened (%s); W1 %s; "
                                     "W2 %s; "
                                     "the core's mode %ls; probe %s, scene frames described (ac_probe_at) %s",
                                     kVersion, SQVFR_ABI_VERSION,
                                     core_has_w0(host_) ? "the game renders each eye at the periphery's size, as stock"
                                                        : "off: this core lacks entries it needs",
                                     w0_.w1_settings().on ? "on (a second view into the room)" : "off (ac_w1 0)",
                                     w0_.w2_settings().on ? "on (ac_w2 1: the second view is the focus view, its picture "
                                                            "a colour transfer of the eye's post, composed by the core)"
                                                          : "off (ac_w2 0: the headset shows the eyes as stock)",
                                     mode && *mode ? mode : L"?", probe_.settings().on ? "on" : "off",
                                     at.empty() ? "none" : at.c_str()));
        });
    }
    bool qvfr_start(const SqvfrQvfrStart& start) override {
        bool ok = false;
        safely(host_, "qvfr_start", [&] {
            configure();
            ok = core_has_w0(host_);
            if (!ok) {
                sqvfr::qvfr_off(host_, SQVFR_QVFR_OFF_RENDERING, "ac: this core has no texture widening (W0)");
                return;
            }
            // 0.9.5, the off test ([experiment] qvfr_off_test=1, development cores only): refused as on a build the mod
            // doesn't know; the game draws as stock, and W0 only times it (the cost's stock numbers, mod_gate_logic.h).
            if (sqvfr::qvfr_off_test(host_, SQVFR_QVFR_OFF_TEST_START)) {
                ok = false;
                enter_stock("at qvfr_start");
                return;
            }
            // 0.9.0: the setups this mod can't run on refuse QVFR here, before the layer offers a size: the game then
            // renders as without Sim-QVFR (mod_release_logic.h).
            std::wstring game, userFile;
            const bool isGame = is_game_process(&game);
            const acmod::CspSetup csp = isGame ? read_csp(game, userFile) : acmod::CspSetup{};
            const bool multiView = mvsInstalled_ || !w0_.w1_settings().on;
            if (isGame) {
                log(acmod::printf_string(
                    "ac: setup: Custom Shaders Patch %s; its VR tweaks %s, single-pass stereo %s (CSP's "
                    "defaults: VR tweaks %d, single-pass %d; the player's vr_tweaks.ini: %d, %d; -1 "
                    "unset); [SINGLE_PASS_STEREO_REAL] ENABLED: CSP's defaults %d, the player's %d; "
                    "decided by %s",
                    csp.installed ? "installed" : "NOT installed",
                    acmod::csp_effective(csp.basicUser, csp.basicDefaults, true) ? "on" : "off",
                    acmod::csp_single_pass(csp)    ? "ON"
                    : acmod::csp_sps_readable(csp) ? "off"
                                                   : "not read",
                    csp.basicDefaults, csp.spsDefaults, csp.basicUser, csp.spsUser, csp.spsRealDefaults,
                    csp.spsRealUser,
                    !acmod::csp_sps_readable(csp) ? "neither key (CSP's defaults declare none)"
                    : acmod::csp_sps_real(csp)
                        ? "[SINGLE_PASS_STEREO_REAL] ENABLED ([BASIC] ENABLED does nothing in this CSP)"
                        : "[BASIC] ENABLED and [SINGLE_PASS_STEREO] ENABLED"));
                // Which files and which CSP: the line above alone couldn't tell a stale file from CSP's (issue 133).
                log(acmod::printf_string(
                    "ac: setup: CSP version %s; CSP's defaults %s\\extension\\config\\vr_tweaks.ini; the player's %s%s",
                    csp.version.empty() ? "unknown" : csp.version.c_str(), log_path(game).c_str(),
                    userFile.empty() ? "(no Documents folder)" : log_path(userFile).c_str(),
                    acmod::csp_sps_readable(csp) || !csp.installed
                        ? ""
                        : "; CSP's defaults don't declare [SINGLE_PASS_STEREO] ENABLED or [SINGLE_PASS_STEREO_REAL] "
                          "ENABLED: this CSP keeps that switch elsewhere, the player's file's value isn't used"));
            }
            const std::string refusal = acmod::ac_refusal(isGame, csp, toggle("ac_without_csp") == 1, multiView);
            if (!refusal.empty()) {
                ok = false;
                log("ac: QVFR not started: " + refusal + "; the game renders as without Sim-QVFR");
                sqvfr::qvfr_off(host_, SQVFR_QVFR_OFF_RENDERING, ("ac: " + refusal).c_str());
                return;
            }
            acmod::LayoutScales l;
            if (start.layout) {
                const SqvfrLayout lay = sqvfr::read_sized(start.layout);
                l = {lay.outer, lay.focus, lay.focusHeight, lay.cropWidth > 0 ? lay.cropWidth : 1.0,
                     lay.cropHeight > 0 ? lay.cropHeight : 1.0};
            }
            w0_.started(l);
            w0_.w2_start(start.focusFraction, start.focusFractionY);
            // The sizes the sweep's gate wants: ac_sweep_sizes, else 8 when the core's scripted sweep runs (its key in the
            // launch's ini, and a development core: a release ignores the key), else 1.
            {
                const int sweep =
                    start.ini && *start.ini ? GetPrivateProfileIntW(L"experiment", L"size_sweep", 0, start.ini) : 0;
                const bool dev = (host_->flags & SQVFR_HOST_DEV_BUILD) != 0;
                const bool runs = sweep > 0 && dev;
                std::string given;
                const bool set = sqvfr::setting(host_, "ac_sweep_sizes", given);
                const long long n = sqvfr::setting_int(host_, "ac_sweep_sizes", runs ? 8 : 1);
                w0_.sweep_wanted(static_cast<uint64_t>(n > 0 ? n : 1),
                                 set ? "ac_sweep_sizes=" + given
                                 : runs ? acmod::printf_string("the core's scripted sweep ([experiment] size_sweep=%d, a "
                                                               "development core)",
                                                               sweep)
                                 : sweep > 0 ? std::string("default: [experiment] size_sweep is set but this core is a "
                                                           "release, which ignores it")
                                             : std::string("default: no scripted sweep"));
            }
            // 0.9.0: what this launch runs, and any developer key the ini sets in [mod_ac] (a clean ini: none).
            std::string overrides;
            for (const char* key : kDeveloperKeys) {
                std::string v;
                if (sqvfr::setting(host_, key, v))
                    overrides += (overrides.empty() ? "" : ", ") + std::string(key) + "=" + v;
            }
            log(acmod::printf_string(
                "ac: QVFR started (mod %s): %s; self-checks and verdicts %s; developer keys set: %s", kVersion,
                w0_.w2_settings().on
                    ? "the focus view drawn with each eye by multi-view (NVIDIA's on an RTX 20 or newer, else instancing; "
                      "[experiment] multi_view_software=1 asks for instancing), composed by Sim-QVFR, its look by the "
                      "game's own post-processing replayed (the colour transfer where that chain isn't recognised), the "
                      "box following the core's, the focus size live"
                    : "the focus view OFF (ac_w2 0): the eyes as the game drew them",
                w0_.settings().checks ? "ON (ac_checks 1: compares, GPU timings, summaries)" : "off (a health line instead)",
                overrides.empty() ? "none" : overrides.c_str()));
            const acmod::W0Settings& s = w0_.settings();
            log(acmod::printf_string("ac: QVFR started: W0 (periphery %.2f, focus %.2f x %.2f of the native eye, crop %.2f x "
                                     "%.2f); ac_widen %d, ac_room_percent %u, ac_widen_report_asked %d, ac_save %d, "
                                     "ac_unseen_copy %d, ac_widen_any_bind %d, ac_copy_fix %d, ac_depth_copy_fix %d, "
                                     "ac_stretch_measure %d, ac_dump_shaders %d, ac_sample_scale %d%s",
                                     l.outer, l.focus, l.focusHeight, l.cropWidth, l.cropHeight, s.widen ? 1 : 0,
                                     s.roomPercent, s.reportAsked ? 1 : 0, s.save ? 1 : 0, s.unseenCopy ? 1 : 0,
                                     s.anyBind ? 1 : 0, s.copyFix ? 1 : 0, s.depthCopyFix ? 1 : 0,
                                     s.stretchMeasure ? 1 : 0, s.dumpShaders ? 1 : 0, s.sampleScale ? 1 : 0,
                                     s.sampleScaleFail ? " (ac_sample_scale_fail 1: the twin bound with scale 1, a test)"
                                                       : ""));
            const acmod::W1Settings& w1 = w0_.w1_settings();
            log(acmod::printf_string("ac: W1: ac_w1 %d, ac_w1_instancing %d, ac_w1_ab %d, ac_w1_views_per_draw %d, "
                                     "ac_w1_pixel_twins %d",
                                     w1.on ? 1 : 0, w1.instancing ? 1 : 0, w1.ab ? 1 : 0, w1.viewsPerDraw ? 1 : 0,
                                     w1.pixelTwins ? 1 : 0));
            const acmod::W2Settings& w2 = w0_.w2_settings();
            log(acmod::printf_string(
                "ac: W2: ac_w2 %d, ac_w2_follow %d, ac_w2_residual %u, ac_w2_ab %d (the box %.3f x %.3f "
                "of each eye's tangents)%s, ac_w2_fit %d, ac_w2_monotone %d, ac_w2_eye_source %u",
                w2.on ? 1 : 0, w2.follow ? 1 : 0, w2.residualPercent, w2.ab ? 1 : 0, start.focusFraction,
                start.focusFractionY, w2.on ? " (W1's doubling on with it: the second view is the focus view)" : "",
                w2.lowQuantile ? 1 : 0, w2.monotone ? 1 : 0, w2.eyeSource));
            const acmod::W3Settings& w3 = w0_.w3_settings();
            log(acmod::printf_string("ac: W3: ac_w3 %d, ac_w3_follow %d, ac_w3_room_mb %u%s, ac_w3_box_at_eye %d%s",
                                     w3.on ? 1 : 0, w3.follow ? 1 : 0, w3.roomCapMiB,
                                     w3.roomCapMiB ? "" : " (automatic)", w3.boxAtEye ? 1 : 0,
                                     w3.on && !w2.on ? " (ac_w2 is 0: W3 needs it, so W3 is off)" : ""));
            const acmod::W4Settings& w4 = w0_.w4_settings();
            log(acmod::printf_string("ac: W4: ac_w4 %d, ac_w4_structure %d%s%s", w4.on ? 1 : 0, w4.structure ? 1 : 0,
                                     w4.shaders.empty() ? "" : (", ac_w4_shaders " + w4.shaders).c_str(),
                                     w4.on && !w2.on ? " (ac_w2 is 0: W4 needs it, so W4 is off)" : ""));
            const acmod::W5Settings& w5 = w0_.w5_settings();
            log(acmod::printf_string("ac: W5: ac_w5 %d, ac_w5_redraw %d, ac_w5_ab_frames %u, ac_w5_refuse_after %llu, "
                                     "ac_w5_layout_probe %d (input echoes given so far %llu)%s",
                                     w5.on ? 1 : 0, w5.redraw ? 1 : 0, w5.abFrames,
                                     static_cast<unsigned long long>(w5.refuseAfter), w5.layoutProbe ? 1 : 0,
                                     static_cast<unsigned long long>(
                                         host_->size >= offsetof(SqvfrHost, multi_view_shaders_count) + sizeof(void*) &&
                                                 host_->multi_view_shaders_count
                                             ? host_->multi_view_shaders_count(SQVFR_MVS_COUNT_INPUT_ECHOES)
                                             : 0),
                                     w5.on && !w1.on ? " (ac_w1 is 0: W5 needs it, so W5 is off)" : ""));
        });
        return ok;
    }
    void views_offered(uint32_t width, uint32_t height) override {
        safely(host_, "views_offered", [&] {
            probe_.offered(width, height);
            log(acmod::printf_string("ac mvr: the layer offered %ux%u per eye (the periphery's size; the game draws each "
                                     "eye over all of it)",
                                     width, height));
            if (core_has_w0(host_) && w0_.active())
                log("ac mvr: " + w0_.offered(width, height));  // (the off test's too: nothing widened then)
        });
    }
    void d3d11_session(void* device) override {
        safely(host_, "d3d11_session", [&] {
            configure();  // again: each session reads the settings
            if (w0_.stock())
                w0_.measure_stock();  // (the off test: the stages off again after configure)
            auto* d = static_cast<ID3D11Device*>(device);
            if (!d)
                return;
            if (mvsInstalled_ && host_->multi_view_shaders_device)
                host_->multi_view_shaders_device(device);
            if (acmod::hooks_installed() || context_)  // a session that never ended: start clean
                end_session();
            d->GetImmediateContext(&context_);
            if (!context_)
                return;
            bool w0On = w0_.active();
            // ac_stock_plain (ini only, the off test): nothing of the mod's in the game (no hooks, no timing, no
            // stock file), for a profiler's stock capture.
            if (w0_.stock()) {
                const bool plain = toggle("ac_stock_plain") == 1;
                log(plain ? "ac: the off test, plain (ac_stock_plain 1): nothing installed this session (no hooks, no "
                            "timing, no stock file): the game exactly as without the mod's observers"
                          : "ac: the off test, timed (ac_stock_plain 0): the mod observes the game to time it (its "
                            "observers' own work in the stock numbers) and writes the stock file");
                if (plain) {
                    w0On = false;
                    probe_.configure(acmod::probe_settings(0, -1, -1));
                }
            }
            if (w0On)
                w0_.attach(d, context_);
            w0Attached_ = w0On;
            probe_.set_cut(w0On ? &w0_ : nullptr);
            probeAttached_ = probe_.attach(d, context_);
            if (!w0Attached_ && !probeAttached_) {
                end_session();
                return;
            }
            if (!acmod::hooks_install(host_, context_, w0Attached_ ? &w0_ : nullptr, probeAttached_ ? &probe_ : nullptr)) {
                log("ac: the core refused the D3D11 hooks (its log says why): W0 doesn't observe this session");
                end_session();
                return;
            }
            log(acmod::printf_string("ac: session %u: observing the game's immediate context (%s%s%s)", ++sessions_,
                                     w0Attached_ ? "W0" : "", w0Attached_ && probeAttached_ ? ", " : "",
                                     probeAttached_ ? "the probe" : ""));
        });
    }
    void session_destroyed() override {
        safely(host_, "session_destroyed", [&] { end_session(); });
    }
    void frame_end() override {
        safely(host_, "frame_end", [&] {
            // 0.9.5: [experiment] qvfr_off_test=N asked once a frame: from N s on, QVFR passes through for the session.
            if (w0Attached_ && !w0_.stock() && sqvfr::qvfr_off_test(host_, SQVFR_QVFR_OFF_TEST_RUNNING))
                w0_.off_test_running();
            w0_.fg_thread(0);
            probe_.frame_end();
            w0_.frame_end();
            if (mvsInstalled_ && host_->multi_view_shaders_frame_end)
                host_->multi_view_shaders_frame_end();
            if (!acmod::hooks_installed())
                return;
            if (probeAttached_ && probe_.finished() && !w0Attached_) {
                end_session();
                log("ac probe: finished: hooks removed for the rest of the session");
                return;
            }
            host_->d3d11_hooks_rescan();
        });
    }

private:
    // The settings: at xrCreateInstance and again at each session's start, from the launch's ini (the run's settings
    // copy doesn't change while the game runs: a change in the launcher reaches the next launch).
    void configure() {
        acmod::ProbeSettings p = acmod::probe_settings(toggle("ac_probe"), sqvfr::setting_int(host_, "ac_probe_frames", -1),
                                                       sqvfr::setting_int(host_, "ac_probe_every", -1));
        std::string at;
        if (sqvfr::setting(host_, "ac_probe_at", at))
            p.at = acmod::probe_at(at);
        probe_.configure(p);
        w0_.configure(acmod::w0_settings(toggle("ac_widen"), sqvfr::setting_int(host_, "ac_room_percent", -1),
                                         toggle("ac_widen_report_asked"), toggle("ac_save"), toggle("ac_unseen_copy"),
                                         toggle("ac_widen_any_bind"), toggle("ac_copy_fix"),
                                         toggle("ac_depth_copy_fix"), toggle("ac_stretch_measure"),
                                         toggle("ac_dump_shaders"), toggle("ac_sample_scale"),
                                         toggle("ac_sample_scale_fail"), toggle("ac_checks")));
        w0_.save_at(p.at);
        w0_.configure_w2(acmod::w2_settings(toggle("ac_w2"), toggle("ac_w2_follow"),
                                            sqvfr::setting_int(host_, "ac_w2_residual", -1), toggle("ac_w2_ab"),
                                            toggle("ac_w2_fit"), toggle("ac_w2_monotone"),
                                            static_cast<int>(sqvfr::setting_int(host_, "ac_w2_eye_source", -1))));
        w0_.configure_w3(acmod::w3_settings(toggle("ac_w3"), toggle("ac_w3_follow"),
                                            sqvfr::setting_int(host_, "ac_w3_room_mb", -1), toggle("ac_w3_box_at_eye")));
        w0_.w3_set_live_switches(w0_.w3_settings().follow ? 1 : 0, w0_.w2_settings().residualPercent);
        std::string w4Shaders;
        sqvfr::setting(host_, "ac_w4_shaders", w4Shaders);
        w0_.configure_w4(acmod::w4_settings(toggle("ac_w4"), w4Shaders, toggle("ac_w4_structure")));
        w0_.configure_w5(acmod::w5_settings(toggle("ac_w5"), toggle("ac_w5_redraw"),
                                            sqvfr::setting_int(host_, "ac_w5_ab_frames", -1),
                                            sqvfr::setting_int(host_, "ac_w5_refuse_after", -1),
                                            toggle("ac_w5_layout_probe")));
        w0_.w4_set_live(w0_.w4_settings().on ? 1 : 0);
        w0_.configure_fg(toggle("ac_fg_probe") == 1);  // (0.9.5: the frame generation probe, ini only, off by default)
        w0_.configure_jitter(toggle("ac_jitter_probe") == 1);  // (0.9.6: the jitter-follow probe, ini only, off)
        // 0.9.22: the player's switches (mod_player_logic.h): frame generation when the core wants vectors (its
        // [experiment] framegen at the launch), DLSS / FSR when the launch's [dlss] on is 1; ac_framegen and ac_upscale
        // override them (unset: the player's, 0 never, 1 on).
        // 0.9.23: the player's switches count once the launcher has reset them in this game's settings
        // ([launcher] switches_reset_ac=1 in the launch's copy): an older copy may hold another game's choice.
        const int fgKey = toggle("ac_framegen"), upKey = toggle("ac_upscale");
        const bool fgWanted = sqvfr::framegen_wanted(host_), reset = switches_reset();
        const bool fgPlayer = acmod::player_switch_counted(fgWanted, reset),
                   upPlayer = acmod::player_switch_counted(dlss_on(), reset);
        const bool fgOn = acmod::player_feature_on(fgKey, fgPlayer), upOn = acmod::player_feature_on(upKey, upPlayer);
        {  // 0.9.8: frame generation's inputs, after W2's settings
            std::string box;
            const bool boxSet = sqvfr::setting(host_, "ac_fg_box", box);
            bool boxOk = true;
            acmod::FgenSettings fs = acmod::fgen_settings(fgOn ? 1 : 0, boxSet ? &box : nullptr, &boxOk);
            fs.key = fgKey;
            fs.uncounted = fgKey < 0 && fgWanted && !reset;
            fs.uiMask = toggle("ac_fg_ui_mask") != 0;  // (0.9.9: default 1; 0 turns only the UI mask off)
            w0_.configure_fgen(fs, fgWanted, sqvfr::vectors_offered(host_));
            if (!boxOk)
                log("ac framegen: ac_fg_box=" + box + " isn't six metres 0..10 (left,right,down,up,front,back): the "
                    "default box taken");
        }
        // 0.9.11: the upscaler service (ini only, off by default), after W2's and W4's settings.
        // 0.9.15: the developer keys to tell a flicker's causes apart (ini only; the defaults as before, but the focus
        // mask's hole repaired in the focus views' inputs: ac_upscale_mask_inputs 0 hands it as drawn).
        acmod::UpscaleSettings us = acmod::upscale_settings(
            upOn ? 1 : 0, toggle("ac_upscale_selftest"), toggle("ac_upscale_jitter"), toggle("ac_jitter_always"),
            static_cast<int>(sqvfr::setting_int(host_, "ac_upscale_clamp", -1)),
            static_cast<int>(sqvfr::setting_int(host_, "ac_upscale_depth", -1)),
            acmod::upscale_eyes_switch(launch_string(L"dlss", L"periphery"), toggle("ac_upscale_eyes")),
            toggle("ac_upscale_focus"), toggle("ac_upscale_ab"), toggle("ac_upscale_mask_inputs"),
            toggle("ac_upscale_measure"));
        {  // 0.9.16: the cycle's phases, frames and marker (ini only)
            std::string phases;
            const bool phasesSet = sqvfr::setting(host_, "ac_upscale_ab_phases", phases);
            acmod::upscale_ab_keys(us, phasesSet ? &phases : nullptr,
                                   static_cast<int64_t>(sqvfr::setting_int(host_, "ac_upscale_ab_frames", -1)),
                                   toggle("ac_upscale_ab_marker"),
                                   static_cast<int64_t>(sqvfr::setting_int(host_, "ac_upscale_ab_marker_x", -1)),
                                   static_cast<int64_t>(sqvfr::setting_int(host_, "ac_upscale_ab_marker_y", -1)));
        }
        us.key = upKey;  // (0.9.22)
        us.player = upPlayer;
        us.uncounted = upKey < 0 && dlss_on() && !reset;
        us.watch = toggle("ac_upscale_watch") == 1;  // (0.9.21, ini only, default 0; 0.9.22: the motion measure too)
        us.tonemap = toggle("ac_upscale_tonemap") == 1;  // (0.9.21, ini only, default 0)
        w0_.configure_upscale(us, sqvfr::upscale_offered(host_), sqvfr::vectors_offered(host_));
        {  // 0.9.17: the fence measure and plain QVFR's cycle (ini only, off by default; the marker's place keys shared)
            std::string phases;
            const bool phasesSet = sqvfr::setting(host_, "ac_qvfr_ab_phases", phases);
            w0_.configure_fence(acmod::fence_settings(
                toggle("ac_qvfr_ab"), phasesSet ? &phases : nullptr,
                static_cast<int64_t>(sqvfr::setting_int(host_, "ac_qvfr_ab_frames", -1)), toggle("ac_qvfr_ab_marker"),
                static_cast<int64_t>(sqvfr::setting_int(host_, "ac_upscale_ab_marker_x", -1)),
                static_cast<int64_t>(sqvfr::setting_int(host_, "ac_upscale_ab_marker_y", -1)),
                toggle("ac_fence_capture")));
        }
        // 0.9.18: the resolve watch and its capture (ini only, off by default); 0.9.19: the resolve fix (ini only, on
        // by default; 0 leaves those frames the plain average, for comparison)
        w0_.configure_resolve(acmod::resolve_settings(toggle("ac_resolve_watch"), toggle("ac_resolve_capture"),
                                                      toggle("ac_resolve_fix")));
        w0_.configure_stall_watch(toggle("ac_stall_watch") == 1);  // (0.9.16, ini only, off by default)
        // 0.9.13 (ini only, off by default): the W4 check's control (the game's resolve replayed whatever the upscaler
        // did) and the look probe.
        // 0.9.14: other cars' volumes (ini only): unset follows frame generation / the upscaler (0.9.22: as the player's
        // switches or their developer keys decide), 0 turns only this off.
        w0_.configure_cars(acmod::cars_live_settings(toggle("ac_cars"), fgOn, upOn));
        {  // 0.9.22: the surface gate's developer keys and the player's own settings set in [mod_ac]
            std::vector<std::string> dev;
            for (const char* key : kDeveloperKeys) {
                std::string v;
                if (sqvfr::setting(host_, key, v)) dev.push_back(std::string(key) + "=" + v);
            }
            int own = 0;
            for (const char* key : kPlayerKeys) {
                std::string v;
                own += sqvfr::setting(host_, key, v) ? 1 : 0;
            }
            w0_.configure_surface(dev, own);
            w0_.configure_reset_did(launch_string(L"launcher", L"switches_reset_ac_did"));
        }
        w0_.configure_w4_check_resolve(toggle("ac_w4_check_resolve") == 1);
        w0_.configure_w4_side_whole(toggle("ac_w4_side_whole") == 1);
        w0_.configure_look(acmod::look_settings(toggle("ac_look_probe")));
        {  // The cost's quiet window (ac_cost_window, ini only): 1200:1800 by default with ac_checks or in the off test.
            std::string text;
            sqvfr::setting(host_, "ac_cost_window", text);
            const bool def = toggle("ac_checks") == 1 || w0_.stock();
            bool ok = true;
            const acmod::CostWindow w = acmod::cost_window(
                text, def ? acmod::CostWindow{acmod::kCostWindowFirst, acmod::kCostWindowFrames} : acmod::CostWindow{},
                &ok);
            // 0.9.16: the upscaler's cycle measures every phase in full: no quiet window pauses it
            const bool cycle = us.on && us.ab;
            w0_.configure_cost_window(cycle ? acmod::CostWindow{} : w);
            if (!ok)
                log("ac: ac_cost_window=" + text + " isn't <first scene frame>:<frames>: the default taken");
            if (cycle)
                log(std::string("ac upscale ab: no quiet window this launch (") +
                    (w.set()
                         ? "ac_cost_window " + std::to_string(w.first) + ":" + std::to_string(w.frames) + " set aside"
                         : std::string("none was set")) +
                    "): ac_upscale_ab 1 measures every phase in full, the cost line has no window of its own");
        }
        liveSizes_.store(w0_.w2_settings().on && w0_.w3_settings().on);
        // W2 rides on W1's doubling: ac_w2 1 turns it on whatever ac_w1 says.
        const int w1On = w0_.w2_settings().on ? 1 : toggle("ac_w1");
        w0_.configure_w1(acmod::w1_settings(w1On, toggle("ac_w1_instancing"), toggle("ac_w1_ab"),
                                            toggle("ac_w1_views_per_draw"), toggle("ac_w1_pixel_twins")));
    }
    // The off test's stock measure (W0 only observing the game as stock), once a launch, wherever it is first seen.
    void enter_stock(const char* where) {
        if (w0_.stock())
            return;
        w0_.measure_stock();
        log(std::string("ac: QVFR not started: the off test ([experiment] qvfr_off_test=1), seen ") + where +
            ": the game renders as without Sim-QVFR; its eyes' scene parts and render thread timed for the cost's stock "
            "numbers");
        sqvfr::qvfr_off(host_, SQVFR_QVFR_OFF_GAME_BUILD, "ac: forced by [experiment] qvfr_off_test=1");
    }
    int toggle(const char* key) const {
        std::string v;
        if (sqvfr::setting(host_, key, v) && (v == "1" || v == "0"))
            return v == "1";
        return -1;
    }
    // 0.9.22: the player's DLSS switch, the launch's [dlss] on (the launcher's DLSS / FSR card, the headset menu's DLSS
    // page; per game), read from the launch's ini as the core's upscaler service reads it.
    bool dlss_on() const {
        if (!host_ || host_->size < offsetof(SqvfrHost, ini_path) + sizeof(host_->ini_path) || !host_->ini_path)
            return false;
        const wchar_t* ini = host_->ini_path();
        return ini && *ini && GetPrivateProfileIntW(L"dlss", L"on", 0, ini) != 0;
    }
    // 0.9.23: the launcher has reset Assetto Corsa's DLSS and frame generation switches in these settings once
    // ([launcher] switches_reset_ac=1: settings_per_game.cpp reset_new_switches; every launch's copy carries the ini's
    // [launcher] section, and a new install's ini has it).
    // A [section] key of the launch's ini as ASCII ("": absent).
    std::string launch_string(const wchar_t* section, const wchar_t* key) const {
        if (!host_ || host_->size < offsetof(SqvfrHost, ini_path) + sizeof(host_->ini_path) || !host_->ini_path)
            return std::string();
        const wchar_t* ini = host_->ini_path();
        wchar_t v[256] = {};
        if (ini && *ini) GetPrivateProfileStringW(section, key, L"", v, 256, ini);
        std::string out;
        for (const wchar_t* c = v; *c; ++c) out += *c > 0 && *c < 0x80 ? static_cast<char>(*c) : '?';
        return out;
    }
    bool switches_reset() const {
        if (!host_ || host_->size < offsetof(SqvfrHost, ini_path) + sizeof(host_->ini_path) || !host_->ini_path)
            return false;
        const wchar_t* ini = host_->ini_path();
        return ini && *ini && GetPrivateProfileIntW(L"launcher", L"switches_reset_ac", 0, ini) == 1;
    }
    // The multi-view shader service, once per process, before the game uses its device again: the game's device was
    // made before the layer loaded (its device and swap chain first, then OpenVR -> OpenComposite -> OpenXR), so it is
    // adopted at the first call its own code makes on it (SQVFR_MVS_ADOPT_EXISTING_DEVICE); device creation kept hooked
    // past the first session for any device it makes later; the twins at slots 8 and 9, pixel-position twins and
    // MS-dims twins on, and every shader it sees made marked (SQVFR_MVS_MARK_SEEN: an unmarked one was made before the
    // adoption, W0's asked-size copies serve it). W0 binds none of the scene twins.
    void install_multi_view(const wchar_t* ini) {
        if (mvsInstalled_ || mvsTried_ || !core_has_w0(host_) || !host_->multi_view_shaders_install || w0_.stock())
            return;  // (0.9.5: none in the off test: the game as stock)
        mvsTried_ = true;
        const bool slots = sqvfr::multi_view_shaders_slots(host_, kVertexRemapSlot, kPixelRemapSlot);
        if (host_->multi_view_shaders_option) {
            host_->multi_view_shaders_option(SQVFR_MVS_KEEP_DEVICE_HOOKS, 1);
            host_->multi_view_shaders_option(SQVFR_MVS_ADOPT_EXISTING_DEVICE, 1);
            host_->multi_view_shaders_option(SQVFR_MVS_PIXEL_POSITION_TWINS, 1);
            host_->multi_view_shaders_option(SQVFR_MVS_MS_DIMS_TWINS, 1);
            host_->multi_view_shaders_option(SQVFR_MVS_MARK_SEEN, 1);
            // ac_sample_scale (0.3.7): the sample-scale twins and the shaders' declared registers (an older core ignores
            // both: the stretch alone, as 0.3.6).
            if (w0_.settings().sampleScale) {
                host_->multi_view_shaders_option(SQVFR_MVS_SAMPLE_SCALE_TWINS, 1);
                host_->multi_view_shaders_option(SQVFR_MVS_SHADER_RESOURCES, 1);
            }
            // ac_dump_shaders (ini only, a developer's): every shader the service sees made written to the captures
            // folder's shaders folder (an older core ignores the option).
            if (w0_.settings().dumpShaders)
                host_->multi_view_shaders_option(SQVFR_MVS_DUMP_SHADERS, 1);
            // ac_w5 with ac_w5_layout_probe (0.8.1): each vertex shader's input echo, to measure the input layouts the
            // game made before the layer loaded (an older core ignores the option: those layouts redrawn, as 0.8.0).
            if (w0_.w5_settings().on && w0_.w5_settings().layoutProbe)
                host_->multi_view_shaders_option(SQVFR_MVS_INPUT_ECHO, 1);
        }
        mvsInstalled_ = host_->multi_view_shaders_install(ini, 1, 0) != 0;
        log(acmod::printf_string("ac mvr: multi-view shader service %s (twins at vertex slot %u, pixel slot %u%s; the "
                                 "game's existing device adopted at its first call; device creation kept hooked past the "
                                 "first session; pixel-position and MS-dims twins on%s, shaders seen made marked%s); the "
                                 "scene twins bound only by W1 (ac_w1)",
                                 mvsInstalled_ ? "installed" : "not installed (the core's log says why)", kVertexRemapSlot,
                                 kPixelRemapSlot, slots ? "" : ": the slots were refused, the core's defaults stay",
                                 w0_.settings().sampleScale ? ", sample-scale twins and resource records on (ac_sample_scale)"
                                                            : "",
                                 w0_.settings().dumpShaders
                                     ? "; ac_dump_shaders 1: every shader seen made written to the captures folder's "
                                       "shaders folder as vs-/ps-<hash>.dxbc"
                                     : ""));
    }
    void end_session() {
        acmod::hooks_uninstall(host_);  // the observers waited out: the parts are let go after it
        if (probeAttached_)
            probe_.detach();
        if (w0Attached_)
            w0_.detach();
        probeAttached_ = w0Attached_ = false;
        probe_.set_cut(nullptr);
        if (context_) {
            context_->Release();
            context_ = nullptr;
        }
    }
    void log(const std::string& line) const {
        if (host_ && host_->log)
            host_->log(SQVFR_LOG_INFO, line.c_str());
    }

    const SqvfrHost* host_;
    acmod::Probe probe_;
    acmod::W0 w0_;
    ID3D11DeviceContext* context_ = nullptr;
    bool probeAttached_ = false, w0Attached_ = false, mvsInstalled_ = false, mvsTried_ = false;
    std::atomic<bool> liveSizes_{false};  // W3's live sizes this launch (qvfr_live_resolution)
    bool liveLayoutSaid_ = false;
    uint32_t sessions_ = 0;
};

}  // namespace

extern "C" __declspec(dllexport) const SqvfrMod* sqvfr_mod_entry(const SqvfrHost* host) {
    if (!host || host->abi != SQVFR_ABI_VERSION || host->size < sizeof(uint32_t) * 3 || !host->gameId ||
        std::strcmp(host->gameId, kGameId) != 0)
        return nullptr;
    try {
        static AssettoCorsa mod(host);
        static const SqvfrMod table = sqvfr::mod_table(mod, kGameId);
        return &table;
    } catch (...) {
        return nullptr;
    }
}
