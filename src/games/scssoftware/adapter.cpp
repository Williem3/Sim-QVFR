#include "adapter.h"

#include <windows.h>

#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cwctype>
#include <vector>

#include "../../dev_build.h"
#include "../../engine/dlss_math.h"
#include "../../engine/dlss_settings.h"
#include "../../log.h"
#include "../../probe/aftermath.h"
#include "../../quad/color_grade.h"
#include "../identity_adapter.h"
#include "../../engine/multi_view_shaders.h"
#include "corner.h"
#include "dlss_probe.h"
#include "fingerprint.h"
#include "launch_sizes.h"
#include "fixation.h"
#include "ats/game.h"
#include "ets2/game.h"
#include "pass_probe.h"

namespace scs {
namespace {

// QVFR at the D3D11 level (corner.h), on unless mode is off or [experiment] scs_qvfr=0. Its parts:
//   - scs_shader_probe: every vertex shader given its twins (NVIDIA's two views and the instanced one) at creation.
//     LMU's probe for now (its log lines say "lmu mvr probe"); it moves to src/engine with the rest of LMU's multi-view;
//   - the corner and the focus view (scs_corner / scs_focus, percent);
//   - scs_pass_probe: log-only, the eye passes found from the render-target binds (pass_probe.h); dev builds only, off
//     while the corner runs (one set of context hooks).
class ScsAdapter final : public simqvfr::games::IdentityAdapter {
public:
    explicit ScsAdapter(const simqvfr::games::GameInfo* game) : IdentityAdapter(game) {}

    void instance_created(const wchar_t* ini, const wchar_t* mode) override {
        IdentityAdapter::instance_created(ini, mode);
        // The pass probe only logs: a diagnostic, in development builds alone (dev_build.h).
        passProbe_ = simqvfr::kDevBuild && analysis() && ini &&
                     GetPrivateProfileIntW(L"experiment", L"scs_pass_probe", 1, ini) != 0;
        shaderProbe_ = analysis() && ini && GetPrivateProfileIntW(L"experiment", L"scs_shader_probe", 1, ini) != 0;
        // QVFR at the D3D11 level: on by default, with the launcher's QVFR switch ([experiment] mode other than off) and
        // [experiment] scs_qvfr (default 1). The focus view's scene draws by NVIDIA's multi-view rendering where the
        // device has it, by Sim-QVFR's own (instancing) on every other GPU: the corner picks at xrCreateSession.
        // The launch's sizes: the launcher's (periphery_scale, focus_percent, focus_height_percent, focus_density), fitted
        // as the headset menu fits them (launch_sizes.h); [experiment] scs_corner / scs_focus, when set, as before.
        // NVIDIA Aftermath (dev builds with the SDK; [experiment] aftermath=1): crash dumps on before the game's device.
        if (simqvfr::kDevBuild && ini && GetPrivateProfileIntW(L"experiment", L"aftermath", 0, ini) != 0) {
            if (!simqvfr::aftermath::built())
                simqvfr::log_line("aftermath: asked for (aftermath=1) but this build has no Aftermath SDK");
            else
                simqvfr::aftermath::enable_dumps();
        }
        wchar_t iniMode[32] = L"";
        launch_ = launch_sizes_of(ini, iniMode);
        cornerPercent_ = launch_.corner;
        focusPercent_ = cornerPercent_ ? launch_.focusX : 0;
        if (focusPercent_ > 0)
            shaderProbe_ = true;  // the scene draws need the shaders' twins
        // The focus replays' full-screen shaders that turn their vertex into screen pixels (the light list's tiles) get
        // a twin placing the vertex at the box: [experiment] scs_focus_position=0 for the replays as before (A/B).
        if (simqvfr::kDevBuild && GetPrivateProfileIntW(L"experiment", L"scs_mirror_diag", 0, ini) != 0)
            corner_mirror_diag(true);
        // Materials that read a constant row as a colour (a white tint before the viewport size, which our copies took for
        // a pair: the violet flash): their draws rewritten per draw with that row left alone. [experiment] scs_tint_rows=0:
        // as before (an A/B).
        if (GetPrivateProfileIntW(L"experiment", L"scs_tint_rows", 1, ini) != 0) {
            simqvfr::mvs::mvr_probe_tint_rows(true);
            corner_tint_rows(true);
            simqvfr::log_line("scs corner: shaders that read a constant row as a colour keep it out of the pair rule");
        }
        // The violet flash's anomaly log (dev builds): every pair the copies rewrite against the draws that read it.
        if (simqvfr::kDevBuild && GetPrivateProfileIntW(L"experiment", L"scs_violet_log", 0, ini) != 0)
            corner_violet_log(true);  // which shaders read the pairs the mirrors rewrite (dev builds)
        // The scene draws whose pixel shader reads the targets at its own pixel through the eye's projected position (the
        // signs' forward pass): their focus view reads its own region, not the eye's corner. [experiment]
        // scs_own_pixel_loads=0: as before (an A/B).
        if (focusPercent_ > 0 && GetPrivateProfileIntW(L"experiment", L"scs_own_pixel_loads", 1, ini) != 0) {
            simqvfr::mvs::mvr_probe_own_pixel_loads(true);
            corner_own_pixel_loads(true);
            simqvfr::log_line("scs focus: scene pixel shaders that load at a projected screen position read their own pixel");
        }
        if (focusPercent_ > 0 && GetPrivateProfileIntW(L"experiment", L"scs_focus_position", 1, ini) != 0) {
            simqvfr::mvs::mvr_probe_position_twins(true);
            simqvfr::log_line("scs focus: full-screen passes that use screen pixels are replayed at the box's place on the eye's screen");
        }
        // The DLSS probe (dlss_probe.h; dev builds, log only): the shaders' reflection through the shader probe, the
        // D3D11 calls through the corner's hooks, or the pass probe's when the corner is off.
        const bool dlssProbe = simqvfr::kDevBuild && analysis() && ini &&
                               GetPrivateProfileIntW(L"experiment", L"scs_dlss_probe", 0, ini) != 0;
        dlss_probe_wanted(dlssProbe, dlssProbe && GetPrivateProfileIntW(L"experiment", L"scs_dlss_probe_nudge", 0, ini) != 0);
        if (dlssProbe) {
            shaderProbe_ = true;
            simqvfr::mvs::mvr_probe_shader_observer(&dlss_probe_shader);
            if (!cornerPercent_)
                passProbe_ = true;
        }
        if (shaderProbe_)  // with the focus view on, each shader keeps its twin (the scene draws bind it)
            shaderProbe_ = simqvfr::mvs::mvr_probe_install(ini, focusPercent_ > 0);
        if (cornerPercent_)
            passProbe_ = false;
        // An untested build runs while its fingerprints pass (fingerprint.h): the exe hashed, the corner's first frames
        // judged.
        if (cornerPercent_) fingerprint_start(info(), ini);
        if (focusPercent_ > 0)
            read_diag(ini);
        // scs_fixation=0: no depth read for the focus boxes' convergence (fixation.h); scs_fixation_converge=0: read,
        // the boxes left parallel.
        fixation_wanted(focusPercent_ > 0 && GetPrivateProfileIntW(L"experiment", L"scs_fixation", 1, ini) != 0,
                        GetPrivateProfileIntW(L"experiment", L"scs_fixation_converge", 1, ini) != 0);
        // Sharpening (CAS on the focus view as it is composed over its box) and colour correction (the whole headset
        // image), from the ini at launch; the headset menu's changes come through live_view.
        if (cornerPercent_ && ini) {
            float grade[3];
            simqvfr::color_grade_constants(simqvfr::read_color_grade(ini), grade);
            finish(simqvfr::ini_int(ini, simqvfr::kSharpenPercent) / 100.0, grade, "at launch");
        }
        // Sim-QVFR's own DLSS (corner.h CornerDlss): with the corner, [dlss] (live), unless [experiment] scs_dlss=0.
        if (cornerPercent_ && shaderProbe_ && GetPrivateProfileIntW(L"experiment", L"scs_dlss", 1, ini) != 0)
            configure_dlss(ini);
        simqvfr::logf("scs: QVFR at the D3D11 level %s (mode=%ls, scs_qvfr): corner %d%% (from %s%s), focus box %d%% x %d%% "
                      "at %d%% density (from %s); probes: pass %s, shader %s",
                      cornerPercent_ ? "on" : "off", iniMode, cornerPercent_, launch_.cornerFrom,
                      launch_.raised ? ", raised to this path's least" : "", focusPercent_,
                      focusPercent_ ? launch_.focusY : 0, launch_.density, launch_.focusFrom, passProbe_ ? "on" : "off",
                      shaderProbe_ ? "on" : "off");
    }
    // The layer's own reports and CPU settings: QVFR runs here whenever the corner will (read from the ini at load).
    bool own_qvfr(const wchar_t* ini) const override {
        wchar_t iniMode[32] = L"";
        return launch_sizes_of(ini, iniMode).corner > 0;
    }
    bool observes_d3d11() const override { return passProbe_ || shaderProbe_ || cornerPercent_; }
    // The focus box follows the gaze: where it points on each eye's screen (x right, y down, 0..1), from the eye's
    // field of view. Untracked: straight ahead (not the screen's middle: the eyes' fields of view are lopsided).
    bool wants_gaze() const override { return cornerPercent_ > 0 && focusPercent_ > 0; }
    // The overlay and the headset menu, and the menu's sizes live ([experiment] periphery_scale and focus_percent: the menu
    // shows what runs, so they apply from the first read on; [experiment] scs_corner / scs_focus size the launch and
    // switch the path on).
    bool shows_overlay() const override { return cornerPercent_ > 0; }
    // The overlay's badge: MVR (NVIDIA's multi-view rendering) or SMVR (Sim-QVFR's own, instancing), as drawn this frame.
    simqvfr::games::QvfrMultiView qvfr_multi_view() const override {
        using simqvfr::games::QvfrMultiView;
        switch (corner_way()) {
            case 1: return QvfrMultiView::nvidia;
            case 2: return QvfrMultiView::software;
            case 3: return QvfrMultiView::eyesOnly;
            default: return QvfrMultiView::none;
        }
    }
    void qvfr_set_look(double feather, double cornerRadius, bool border, const float (&color)[4]) override {
        corner_set_look(static_cast<float>(feather), static_cast<float>(cornerRadius), border, color);
        simqvfr::logf("scs: the focus box's look at launch: feather %.0f%%, corners %.0f%%, outline %d", feather * 100,
                      cornerRadius * 100, border ? 1 : 0);
    }
    void live_view(const LiveView& v) override {
        const int corner = static_cast<int>(std::lround(v.periphery * 100)), fx = static_cast<int>(std::lround(v.focusX * 100)),
                  fy = static_cast<int>(std::lround(v.focusY * 100)), density = static_cast<int>(std::lround(v.density * 100));
        gaze_ = v.gaze;
        if (!liveSeen_ || corner != liveCorner_ || fx != liveFocus_ || fy != liveFocusY_ || density != liveDensity_) {
            simqvfr::logf("scs: the menu's sizes: periphery %d%%, focus box %d%% x %d%% at %d%% density", corner, fx, fy, density);
            corner_set_live(corner, fx, fy, density);
        }
        corner_set_look(static_cast<float>(v.feather), static_cast<float>(v.cornerRadius), v.border, v.borderColor);
        finish(v.sharpness, v.grade, "live");
        liveSeen_ = true;
        liveCorner_ = corner;
        liveFocus_ = fx;
        liveFocusY_ = fy;
        liveDensity_ = density;
    }
    void qvfr_note_views(const XrView* views, uint32_t count) override {
        for (uint32_t e = 0; e < count && e < 2; ++e) {
            fov_[e][0] = std::tan(views[e].fov.angleLeft);
            fov_[e][1] = std::tan(views[e].fov.angleRight);
            fov_[e][2] = std::tan(views[e].fov.angleDown);
            fov_[e][3] = std::tan(views[e].fov.angleUp);
        }
        if (count >= 2)
            fixation_note_fov(fov_);
    }
    // How far the eyes look (fixation.h): the layer converges both eyes' focus boxes there.
    double qvfr_fixation_m() const override { return focusPercent_ > 0 ? fixation_m() : 0.0; }
    void qvfr_set_fixation_aim(const float (&tan)[2], bool valid) override {
        const float ahead[2] = {0, 0};  // eye tracking off in the menu: straight ahead, as the boxes
        fixation_set_aim(gaze_ ? tan : ahead, valid);
    }
    void qvfr_set_gaze(const float (&tan)[2][2], const bool (&valid)[2], bool) override {
        float screen[2][2];
        for (int e = 0; e < 2; ++e) {
            const bool tracked = valid[e] && gaze_;  // eye tracking off in the menu: straight ahead
            const float x = tracked ? tan[e][0] : 0, y = tracked ? tan[e][1] : 0;
            const float w = fov_[e][1] - fov_[e][0], h = fov_[e][3] - fov_[e][2];
            screen[e][0] = w > 0 ? (x - fov_[e][0]) / w : 0.5f;
            screen[e][1] = h > 0 ? (fov_[e][3] - y) / h : 0.5f;
        }
        corner_set_gaze(screen);
    }
    void d3d11_session(ID3D11Device* device) override {
        if (shaderProbe_)
            simqvfr::mvs::mvr_probe_device(device);
        if (cornerPercent_ && corner_install(device, cornerPercent_, shaderProbe_ ? focusPercent_ : 0) && launch_.fitted &&
            shaderProbe_ && focusPercent_)  // the box's height and density as the menu has them, from the first frame on
            corner_set_live(launch_.corner, launch_.focusX, launch_.focusY, launch_.density);
        if (passProbe_)
            pass_probe_install(device);
    }
    void session_destroyed() override {
        pass_probe_session_end();
        corner_session_end();
    }
    void swapchain_acquired(XrSwapchain chain, uint32_t index, PFN_xrEnumerateSwapchainImages enumerate) override {
        corner_acquired(chain, index, enumerate);
    }
    void swapchain_releasing(XrSwapchain chain) override { corner_releasing(chain); }
    void swapchain_destroyed(XrSwapchain chain) override { corner_swapchain_destroyed(chain); }
    const XrFrameEndInfo* adjust_frame_end(const XrFrameEndInfo* info, PFN_xrEnumerateSwapchainImages enumerate) override {
        dlss_probe_submitted(info);  // the game's own submission, before the corner's cut (log only)
        if (info)
            corner_dlss_submitted(info->displayTime);
        return corner_frame_end(info, enumerate);
    }
    void views_located(const XrViewLocateInfo* info, XrView* views, uint32_t count) override {
        corner_dlss_located(info, views, count);  // first: the views as located (then ours jitter, then the probe's nudge)
        dlss_probe_located(info, views, count, 0);
    }
    // The player's [dlss] (the launcher's card, the headset menu), live.
    void qvfr_set_dlss(const simqvfr::DlssSettings& s) override {
        if (!dlssConfigured_ || s == dlssSettings_)
            return;
        dlssSettings_ = s;
        corner_dlss_live(s.on, s.eyePreset, s.focusPreset, s.upscaler, s.focusScale,
                         fsrForced3_ || s.fsrVersion == 3 ? 3 : 0);
        if (s.upscaler == 1)  // AMD FSR: no presets; its native AA for DLAA
            simqvfr::logf("scs dlss: the player's settings: %s, AMD FSR, focus view %s (%d%%)%s", s.on ? "ON" : "off",
                          s.focusScale >= 100 ? "native AA" : simqvfr::dlss::focus_mode_name(s.focusScale), s.focusScale,
                          s.textureSharpening || s.lightGlow ? " (texture sharpening and the lights' glow stay off here)"
                                                             : "");
        else
            simqvfr::logf("scs dlss: the player's settings: %s, focus view %s (%d%%), presets: eyes %s, focus view %s, "
                          "NVIDIA DLSS%s",
                          s.on ? "ON" : "off", simqvfr::dlss::focus_mode_name(s.focusScale), s.focusScale,
                          simqvfr::dlss::preset_name(s.eyePreset), simqvfr::dlss::preset_name(s.focusPreset),
                          s.textureSharpening || s.lightGlow ? " (texture sharpening and the lights' glow stay off here: "
                                                               "the SCS games' DLSS has neither)"
                                                             : "");
    }
    const wchar_t* qvfr_dlss_waiting() const override { return dlssConfigured_ ? corner_dlss_waiting() : nullptr; }
    void reference_space_created(XrSpace space, XrReferenceSpaceType type) override {
        dlss_probe_space(space, static_cast<int>(type));
    }
    void frame_end() override {
        dlss_probe_frame_end();
        if (passProbe_)
            pass_probe_frame_end();
        if (shaderProbe_)
            simqvfr::mvs::mvr_probe_frame_end();
    }

private:
    // The launch's sizes (launch_sizes.h), corner 0 when QVFR is off: the launcher's QVFR switch ([experiment] mode
    // other than off) and [experiment] scs_qvfr (default 1). `iniMode`: the ini's mode, for the log.
    LaunchSizes launch_sizes_of(const wchar_t* ini, wchar_t (&iniMode)[32]) const {
        if (ini)
            GetPrivateProfileStringW(L"experiment", L"mode", L"off", iniMode, 32, ini);
        if (!analysis() || !ini || _wcsicmp(iniMode, L"off") == 0 ||
            GetPrivateProfileIntW(L"experiment", L"scs_qvfr", 1, ini) == 0)
            return {};
        const simqvfr::games::GameInfo::Defaults& sizes = info()->defaults;
        return launch_sizes(ini, {sizes.periphery, sizes.focusWidth, sizes.density});
    }

    // The GPU-hang bisection keys (corner_set_diag), read at launch: scs_focus_draws=0, scs_focus_replays=0,
    // scs_replay_skip=<the frame's replays to skip, 1-based, comma-separated, e.g. 3,7,12>, and scs_gpu_times.
    static void read_diag(const wchar_t* ini) {
        const bool noDraws = GetPrivateProfileIntW(L"experiment", L"scs_focus_draws", 1, ini) == 0;
        const bool noReplays = GetPrivateProfileIntW(L"experiment", L"scs_focus_replays", 1, ini) == 0;
        wchar_t list[256] = L"";
        GetPrivateProfileStringW(L"experiment", L"scs_replay_skip", L"", list, 256, ini);
        uint64_t skip = 0;
        for (const wchar_t* p = list; *p;) {
            wchar_t* end = nullptr;
            const unsigned long n = wcstoul(p, &end, 10);
            if (end == p) {
                ++p;
                continue;
            }
            if (n >= 1 && n <= 64)
                skip |= 1ull << (n - 1);
            p = end;
        }
        // The GPU's times for the replays: on by default in dev builds (a few timestamp queries a frame).
        const bool gpuTimes = GetPrivateProfileIntW(L"experiment", L"scs_gpu_times", simqvfr::kDevBuild ? 1 : 0, ini) != 0;
        const bool skipLarge = GetPrivateProfileIntW(L"experiment", L"scs_replay_skip_large", 0, ini) != 0;
        const bool dumpLarge = GetPrivateProfileIntW(L"experiment", L"scs_dump_large", 0, ini) != 0;
        const bool ring = GetPrivateProfileIntW(L"experiment", L"scs_rewrite_ring", 1, ini) != 0;
        // scs_replay_skip_ps=<pixel shader ids, hex, comma-separated: the shader dump's PS_<id> names>
        wchar_t psList[512] = L"";
        GetPrivateProfileStringW(L"experiment", L"scs_replay_skip_ps", L"", psList, 512, ini);
        std::vector<uint64_t> skipPs;
        for (const wchar_t* p = psList; *p;) {
            if (!iswxdigit(*p)) {
                ++p;
                continue;
            }
            wchar_t* end = nullptr;
            skipPs.push_back(_wcstoui64(p, &end, 16));
            p = end;
        }
        if (!skipPs.empty())
            simqvfr::logf("scs focus: bisection: the replays of %zu pixel shaders are SKIPPED (scs_replay_skip_ps=%ls)",
                          skipPs.size(), psList);
        wchar_t dumpList[512] = L"";
        GetPrivateProfileStringW(L"experiment", L"scs_dump_ps", L"", dumpList, 512, ini);
        std::vector<uint64_t> dumpPs;
        for (const wchar_t* p = dumpList; *p;) {
            if (!iswxdigit(*p)) {
                ++p;
                continue;
            }
            wchar_t* end = nullptr;
            dumpPs.push_back(_wcstoui64(p, &end, 16));
            p = end;
        }
        if (!dumpPs.empty())
            simqvfr::logf("scs focus: the constant ranges of %zu pixel shaders are saved (scs_dump_ps=%ls)", dumpPs.size(), dumpList);
        corner_set_diag(noDraws, noReplays, skip, gpuTimes, skipLarge, dumpLarge, ring, skipPs, dumpPs);
        // Dev builds: the UI panels' focus redraw for every UI draw, twin or not (its test; normally only twinless ones).
        const bool forceUi = simqvfr::kDevBuild && GetPrivateProfileIntW(L"experiment", L"scs_force_ui_redraw", 0, ini) != 0;
        corner_set_force_ui_redraw(forceUi);
        if (forceUi)
            simqvfr::log_line("scs focus: test: every UI draw onto the headset's image is drawn again for the focus view (scs_force_ui_redraw=1)");
        if (skipLarge)
            simqvfr::log_line("scs focus: bisection: the replays with a pixel range over 128 vectors are SKIPPED (scs_replay_skip_large=1)");
        if (gpuTimes)
            simqvfr::log_line("scs gpu: timing the focus view's replays and the eye passes on the GPU (scs_gpu_times)");
        if (noDraws || noReplays || skip)
            simqvfr::logf("scs focus: bisection: the focus view's scene draws %s, its replayed passes %s%s%ls",
                          noDraws ? "OFF (scs_focus_draws=0)" : "on", noReplays ? "OFF (scs_focus_replays=0)" : "on",
                          skip ? ", skipping the frame's replays " : "", skip ? list : L"");
    }

    // [dlss] and the launch's [experiment] scs_dlss_* keys into the corner's DLSS (corner.h CornerDlss).
    void configure_dlss(const wchar_t* ini) {
        const auto key = [ini](const wchar_t* name, int fallback) {
            return static_cast<int>(GetPrivateProfileIntW(L"experiment", name, fallback, ini));
        };
        dlssSettings_ = simqvfr::read_dlss_settings(ini);
        const simqvfr::DlssSettings& s = dlssSettings_;
        CornerDlss c;
        c.run.tag = "scs dlss";
        c.run.views = s.on ? 2 : 0;
        c.run.dllFolder = s.folder;
        c.run.preset = s.focusPreset;
        c.run.eyePreset = s.eyePreset;
        // [dlss] upscaler: NVIDIA DLSS or AMD FSR, the player's (the launcher's card, the headset menu; live). Without an
        // NVIDIA RTX card FSR runs whatever it says (corner_dlss_configure: fsrWhereNoDlss). scs_fsr_provider=3: the
        // newest FSR 3.x even where FSR 4 is offered; scs_fsr_folder: AMD's two DLLs' folder (else beside the layer).
        c.run.upscaler = s.upscaler;
        fsrForced3_ = key(L"scs_fsr_provider", 0) == 3;  // the older test key; else the player's [dlss] fsr_version (live)
        c.run.fsrProvider = fsrForced3_ || s.fsrVersion == 3 ? 3 : 0;
        wchar_t fsrFolder[MAX_PATH] = {};
        GetPrivateProfileStringW(L"experiment", L"scs_fsr_folder", L"", fsrFolder, MAX_PATH, ini);
        c.run.fsrFolder = fsrFolder;
        // scs_fsr_reactive=0: FSR without a reactive mask (by default it gets DLSS's bias mask as one: where the game's
        // TAA drops its history).
        c.run.fsrReactive = key(L"scs_fsr_reactive", 1) != 0;
        c.run.lightGlow = 0;  // (the image DLSS takes is the TAA's 0..1: no exposure scale)
        c.run.focusScale = s.focusScale;  // DLAA, or super resolution on the focus view (live)
        c.run.gate = key(L"scs_dlss_gate", 0) != 0;
        c.jitter = std::clamp(key(L"scs_dlss_jitter", 0), 0, 2);
        c.ourJitter = key(L"scs_dlss_our_jitter", 0) != 0;
        c.vectors = std::clamp(key(L"scs_dlss_vectors", 0), 0, 5);
        c.flip = std::clamp(key(L"scs_dlss_flip", 0), 0, 3);
        c.cab = key(L"scs_dlss_cab", 1) != 0;
        wchar_t box[128] = L"";  // left,right,down,up,front,back in metres
        GetPrivateProfileStringW(L"experiment", L"scs_dlss_cab_box", L"", box, 128, ini);
        double v[6];
        if (swscanf_s(box, L"%lf,%lf,%lf,%lf,%lf,%lf", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6)
            for (int i = 0; i < 6; ++i)
                c.cabBox[i] = std::clamp(v[i], 0.0, 10.0);
        corner_dlss_configure(c);
        dlssConfigured_ = true;
    }

    // The focus view's sharpening and the image's colour correction into the corner (corner_set_finish), logged when
    // they change: "scs: sharpening 40%, colour correction on (exposure x1.41, brightness ^0.84, contrast/saturation
    // 1100/1000) live".
    void finish(double sharpness, const float (&grade)[3], const char* when) {
        const double s = std::clamp(sharpness, 0.0, 1.0);
        if (finishSeen_ && s == sharpness_ && std::equal(grade, grade + 3, grade_))
            return;
        finishSeen_ = true;
        sharpness_ = s;
        std::copy(grade, grade + 3, grade_);
        corner_set_finish(static_cast<float>(s), grade);
        const int packed = static_cast<int>(grade[2]);
        if (grade[0] > 0)
            simqvfr::logf("scs: sharpening %.0f%%, colour correction on (exposure x%.2f, brightness ^%.2f, "
                          "contrast/saturation %d/%d) %s",
                          s * 100, grade[0], grade[1], packed % simqvfr::kColorPackShift,
                          packed / simqvfr::kColorPackShift, when);
        else
            simqvfr::logf("scs: sharpening %.0f%%%s, colour correction off %s", s * 100, s > 0 ? " (CAS)" : " (off)",
                          when);
    }

    bool finishSeen_ = false;
    double sharpness_ = 0;
    float grade_[3] = {};
    bool dlssConfigured_ = false;
    bool fsrForced3_ = false;  // [experiment] scs_fsr_provider=3 (a test): FSR 3.1 whatever [dlss] fsr_version says
    simqvfr::DlssSettings dlssSettings_;
    bool passProbe_ = false, shaderProbe_ = false;
    LaunchSizes launch_;
    int cornerPercent_ = 0, focusPercent_ = 0;
    bool liveSeen_ = false;
    std::atomic<bool> gaze_{true};
    int liveCorner_ = 0, liveFocus_ = 0, liveFocusY_ = 0, liveDensity_ = 0;
    float fov_[2][4] = {};  // each eye's tangents: left, right, down, up
};

}  // namespace

simqvfr::games::GameAdapter& adapter(const simqvfr::games::GameInfo* game) {
    static ScsAdapter ats(&::ats::kGame), ets2(&::ets2::kGame);
    return game == &::ets2::kGame ? ets2 : ats;
}

}  // namespace scs
