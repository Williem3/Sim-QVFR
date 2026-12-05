#include "adapter.h"

#include <windows.h>

#include <shlobj.h>

#include <bcrypt.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

#include "../../log.h"
#include "../game_notice.h"
#include "../qvfr_off.h"
#include "api_focus.h"
#include "game.h"
#include "notices.h"
#include "periphery_dlaa.h"
#include "room_plan.h"
#include "fixation.h"
#include "gates.h"
#include "mesh_passes.h"
#include "view_share.h"
#include "views.h"
#include "../../engine/d3d11_debug.h"

namespace acc {
namespace {

using simqvfr::Views4Frame;
using simqvfr::Views4Layout;

// ACC's own video setting, read only (Documents\Assetto Corsa Competizione\Config\menuSettings.json, "dLSSEnable"):
// whether its DLSS will run this launch. -1: unknown.
// A scalar of menuSettings.json (its first occurrence: graphicOptions'), as text; "" when not read.
std::string acc_menu_value(const char* key) {
    PWSTR docs = nullptr;
    std::wstring path;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs)) && docs)
        path = std::wstring(docs) + L"\\Assetto Corsa Competizione\\Config\\menuSettings.json";
    if (docs)
        CoTaskMemFree(docs);
    if (path.empty())
        return "";
    std::ifstream f(path, std::ios::binary);
    if (!f)
        return "";
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string t = ss.str();
    const size_t k = t.find("\"" + std::string(key) + "\"");
    if (k == std::string::npos)
        return "";
    const size_t colon = t.find(':', k);
    if (colon == std::string::npos)
        return "";
    const size_t v = t.find_first_not_of(" \t\r\n", colon + 1);
    if (v == std::string::npos)
        return "";
    const size_t end = t.find_first_of(",}\r\n", v);
    std::string out = t.substr(v, end == std::string::npos ? std::string::npos : end - v);
    while (!out.empty() && (out.back() == ' ' || out.back() == '\t'))
        out.pop_back();
    return out;
}
int acc_dlss_setting() {
    const std::string v = acc_menu_value("dLSSEnable");
    return v == "true" ? 1 : v == "false" ? 0 : -1;
}
// ACC's FSR at launch (aMDFSREnable), and the share of the offered size it renders at by aMDFSRQuality (UE's FSR 1 modes:
// 0 ultra quality 77%, 1 quality 67%, 2 balanced 59%, 3 performance 50%; accset2 saw 67% and 59%); unknown: the lowest.
double acc_fsr_render_share(bool& on, int& quality) {
    on = acc_menu_value("aMDFSREnable") == "true";
    const std::string q = acc_menu_value("aMDFSRQuality");
    quality = q.empty() ? -1 : std::atoi(q.c_str());
    static const double kShare[4] = {0.77, 0.67, 0.59, 0.5};
    return quality >= 0 && quality < 4 ? kShare[quality] : 0.5;
}

// R2's room factor for a layout: room beside the eye pair for the focus pair (both focus views and a few pixels of
// gap, 5% more for the box or density raised live) and the focus view's height. 0: none (above 200%).
// The room's largest size, as a multiple of ACC's eyes: with ACC's DLSS its render size at most twice its output (UE's
// upscalers stop at 2x); without it the size the layer offers, at most four times the periphery (the targets' memory).
// Past either the focus views are drawn smaller to fit and Sim-QVFR's DLSS on them brings them to their size
// (api_focus.cpp, room_plan.h): every setting keeps the room and multi-view rendering.
// (Without ACC's DLSS, phase 5: up to eight times the periphery, so any periphery x focus setting keeps its room; the
// layer clamps the offer to the runtime's largest image and the views_offered check logs whether the pair still fits.)
constexpr double kRoomMaxWithDlss = 2.0, kRoomMaxOffered = 8.0;
double room_factor(const Views4Layout& l, int setting, double maxFactor) {
    if (!(l.outer_width() > 0) || !(l.outer_height() > 0))
        return 0;
    if (setting > 100)
        return std::min(setting / 100.0, maxFactor);
    return plan_room_factor(l.outer_width(), l.outer_height(), l.focus, l.focusHeight, maxFactor).factor;
}

// The four views, ACC's one rendering method (Willie, 2026-12-04): ACC's own engine draws all four views, its stereo
// device and code patched at fixed addresses (abi.h), so only the ACC build those addresses were read from: ACC 1.10.4,
// Steam build 21257365. Any other exe, or a patch refused at the start (views.cpp): Sim-QVFR off for the launch (ACC's
// own stereo), the headset's "Sim-QVFR is off" notice and the log saying why. The API route stays in the tree for
// measurement only: [experiment] acc_rendering_method=api.
constexpr const char* kFourViewsBuild = "2b2679c269ad710f61ac5c0fe84439799f770c79535378bc98983268c1f937e0";
// The running exe's SHA-256 (lower-case hex), "" when it can't be read
std::string exe_sha256() {
    wchar_t path[MAX_PATH] = {};
    if (!GetModuleFileNameW(nullptr, path, MAX_PATH))
        return {};
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return {};
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::string out;
    if (BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0)) &&
        BCRYPT_SUCCESS(BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0))) {
        std::string buffer(1 << 20, '\0');
        DWORD got = 0;
        bool ok = true;
        while (ok && ReadFile(f, buffer.data(), static_cast<DWORD>(buffer.size()), &got, nullptr) && got)
            ok = BCRYPT_SUCCESS(BCryptHashData(hash, reinterpret_cast<PUCHAR>(buffer.data()), got, 0));
        unsigned char digest[32] = {};
        if (ok && BCRYPT_SUCCESS(BCryptFinishHash(hash, digest, sizeof(digest), 0)))
            for (unsigned char c : digest) {
                char hex[3];
                std::snprintf(hex, sizeof(hex), "%02x", c);
                out += hex;
            }
    }
    if (hash)
        BCryptDestroyHash(hash);
    if (alg)
        BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(f);
    return out;
}

class AccAdapter final : public simqvfr::games::GameAdapter {
public:
    const simqvfr::games::GameInfo* info() const override { return &kGame; }
    // The hang watch: 60 s with no frame (ACC's first OpenXR session lives about 30 s without a frame before ACC
    // destroys it and makes another: at the default 30 s the watch fired on it, a false hang dump, accset4 11:31:23)
    unsigned hang_watch_s() const override { return 60; }
    bool qvfr_composable() const override { return false; }    // not by the D3D12 compositor:
    bool qvfr_compose_d3d11() const override { return true; }  // ACC is D3D11
    // ACC's QVFR, the four views (views.cpp, kFourViewsBuild above): ACC's own engine draws all four views in instanced
    // stereo pairs, the layer composes them. The API path (api_focus.h: ACC's own two eyes, our focus views drawn again at
    // the D3D11 level) only with [experiment] acc_rendering_method=api, for measurement. [experiment] acc_api_focus=0 or
    // baseline=1: ACC as is.
    void configure(const wchar_t* ini) override {
        // [experiment] acc_d3d11_debug=1 (development diagnostics): ACC's device made with Direct3D's debug layer, its
        // messages in the log (engine/d3d11_debug.h). Costs frame time.
#ifndef SIM_QVFR_MOD_BUILD  // (MinHook lives in the core: development builds of the built-in adapter only)
        if (GetPrivateProfileIntW(L"experiment", L"acc_d3d11_debug", 0, ini) != 0)
            simqvfr::d3d11_debug::install("acc d3d11 debug");
#endif
        wchar_t mode[32] = {};
        GetPrivateProfileStringW(L"experiment", L"mode", L"off", mode, 32, ini);
        const bool baseline = GetPrivateProfileIntW(L"experiment", L"baseline", 0, ini) != 0;
        const ApiFocusConfig focus = api_focus_config(ini);
        const bool qvfrOn = focus.on && !baseline && _wcsicmp(mode, L"views4") == 0;
        // [experiment] acc_baseline_draws (default 1, with baseline=1 only): the game's draws counted a frame ("acc
        // baseline draws:"), to match the baseline's traffic with the QVFR run's (acccpu3)
        baselineDraws_ = baseline && GetPrivateProfileIntW(L"experiment", L"acc_baseline_draws", 1, ini) != 0;
        if (baselineDraws_)
            api_focus_baseline_config(ini);  // (acccpu3c: the drawn eyes against the QVFR run's)
        // [experiment] acc_native_probe (default 0, with the baseline's draw hooks only): ACC's own scene targets against
        // its eyes' viewports, one frame in 300 ("acc native room probe:", acccpu3)
        if (baselineDraws_ && GetPrivateProfileIntW(L"experiment", L"acc_native_probe", 0, ini) != 0)
            api_focus_baseline_probe(ini);
        // The rendering method: the four views always; [experiment] acc_rendering_method=api (measurement only, not offered
        // to players): the API route. qvfr_off_test=1 (development builds): neither (the layer reports it and passes through).
        wchar_t method[16] = {};
        GetPrivateProfileStringW(L"experiment", L"acc_rendering_method", L"four_views", method, 16, ini);
        if (!qvfrOn) {
        } else if (simqvfr::games::qvfr_off_test_start()) {
            simqvfr::log_line("acc: rendering method: none, [experiment] qvfr_off_test=1 (ACC as is)");
        } else if (_wcsicmp(method, L"api") == 0) {
            apiPath_ = true;
            simqvfr::log_line("acc: rendering method: the API route ([experiment] acc_rendering_method=api, for measurement; "
                              "not offered to players): no game code");
            simqvfr::log_line("report: ACC rendering method: the API route (developer key acc_rendering_method=api)");
        } else {
            if (_wcsicmp(method, L"four_views") != 0)
                simqvfr::logf("acc: [experiment] acc_rendering_method=%ls isn't a method (four_views, api): the four views",
                              method);
            const std::string sha = exe_sha256();
            if (sha == kFourViewsBuild) {
                fourViews_ = true;
                simqvfr::log_line("acc: rendering method: four views: ACC's own engine draws the four views, its game code "
                                  "patched (ACC 1.10.4, Steam build 21257365, the exe's SHA-256 matches)");
                simqvfr::log_line("report: ACC rendering method: four views (ACC 1.10.4)");
                four_views_dlss_config(ini);
            } else {
                simqvfr::logf("acc: rendering method: none: this ACC isn't the build the four views' addresses were read from "
                              "(the exe's SHA-256 %s, expected %s): Sim-QVFR off this launch (ACC's own stereo, no foveated "
                              "rendering); a Sim-QVFR update is needed",
                              sha.empty() ? "unreadable" : sha.substr(0, 16).c_str(), std::string(kFourViewsBuild).substr(0, 16).c_str());
                simqvfr::games::qvfr_off(simqvfr::games::QvfrOffReason::GameBuild,
                                         "ACC's exe isn't the build the four views were made for (1.10.4, build 21257365)");
                simqvfr::log_line("report: ACC rendering method: none: another ACC build, Sim-QVFR off (an update is needed)");
            }
        }
        if (apiPath_) {
            apiFocusConfig_ = focus;
            apiFocusConfig_.composed = true;
            api_focus_early_hook();  // (acc_mvr_late_twins: before ACC makes its device and first shaders)
            const int dlaaMode = static_cast<int>(GetPrivateProfileIntW(L"experiment", L"acc_periphery_dlaa", 1, ini));
            peripheryDlaa_ = dlaaMode != 0;
            periphery_dlaa_mode(dlaaMode);
            // R2's room (acc_room: 1 worked out from the layout at the session's start, 0 off, > 100 that percent)
            // (multi-view rendering is always on, so the room is: [experiment] acc_room=0 turns it off, development)
            roomSetting_ = static_cast<int>(GetPrivateProfileIntW(L"experiment", L"acc_room", 1, ini));
            // Without ACC's DLSS the room comes from the layer: ACC offered more than the periphery's size
            // (qvfr_offer_scale), its eyes cut to the periphery's size in their corner to its final image.
            const int dlssSetting = acc_dlss_setting();
            int fsrQuality = -1;
            fsrShare_ = acc_fsr_render_share(fsrOn_, fsrQuality);
            if (fsrOn_)
                simqvfr::logf("acc: ACC's FSR on at launch (aMDFSRQuality %d): the room planned for its render at %.0f%% of the offer",
                              fsrQuality, fsrShare_ * 100);
            // [experiment] acc_room_no_dlss (default 1): the room offered by the layer without ACC's DLSS, MVR in it.
            // 2026-12-02 (accset2): the room was never set (qvfr_start ran set_room before the offer was known), so ACC
            // drew its eyes whole at the offered 298% (6192x2484 targets, GPU 95%) with MVR idle; it is set now once the
            // offer is known (views_offered). 0: offered nothing extra, MVR not available without ACC's DLSS.
            const bool roomNoDlssKey = GetPrivateProfileIntW(L"experiment", L"acc_room_no_dlss", 1, ini) != 0;
            noDlssRoom_ = roomSetting_ != 0 && dlssSetting == 0 && roomNoDlssKey;
            dlssOffAtLaunch_ = dlssSetting == 0;
            simqvfr::logf("acc: ACC's DLSS %s in its settings%s", dlssSetting == 1 ? "on" : dlssSetting == 0 ? "off" : "unknown",
                          noDlssRoom_ ? ": the room offered by the layer (ACC's targets larger than its eyes)"
                          : dlssSetting == 0 ? ": MVR is not available in this mode (no room without ACC's DLSS; "
                                               "[experiment] acc_room_no_dlss=1 tries the layer's room)"
                                             : "");
            periphery_dlaa_watch(peripheryDlaa_);
            const simqvfr::DlssSettings dlss = simqvfr::read_dlss_settings(ini);
            api_focus_set_dlss(dlss.focusScale, dlss.focusPreset);
            simqvfr::log_line("acc: QVFR through the API path (ACC's own two eyes at the periphery's size, the focus views "
                              "drawn again at the D3D11 level, the four composed by the layer); no game memory written");
        }
    }
    // The four views: the layer composes ACC's instanced stereo pairs, each eye a column of its outer view over its focus
    // view (views.cpp); the API route: our own focus views in an atlas.
    bool qvfr_eye_columns() const override { return fourViews_; }
    // The four views' gates (acc_focus / acc_copies): ACC's own image of the four views at xrEndFrame (gates.h)
    bool qvfr_copies_layout(const wchar_t* ini) const override { return fourViews_ && gate_run(ini).copies; }
    bool qvfr_wants_game_image() const override { return fourViews_ && gates_on(); }
    void qvfr_game_image(ID3D11Texture2D* image, const int (&rects)[4][4]) override {
        if (fourViews_)
            gates_image(image, rects);
    }
    void instance_created(const wchar_t* ini, const wchar_t*) override {
        if (!fourViews_)
            return;
        fixes_ = views_fixes(ini);
        view_share_set_observed(GetPrivateProfileIntW(L"experiment", L"acc_view_share_observed", 1, ini) != 0);
        view_share_set_bloom_rule(GetPrivateProfileIntW(L"experiment", L"acc_bloom_rule", 1, ini) != 0);
        passProbe_ = pass_probe_config(ini);  // acc_pass_probe, the measurement keys (mesh_passes.h)
        view_pass_probe_set(GetPrivateProfileIntW(L"experiment", L"acc_view_pass_probe", 0, ini) != 0);
        gates_ = gate_run(ini);               // acc_focus: the focus gate (gates.h), run 2's picture check
        if (gates_.on())
            gates_start(gates_);
        view_share_configure(GetPrivateProfileIntW(L"experiment", L"acc_ssr_share", 1, ini) != 0,
                             GetPrivateProfileIntW(L"experiment", L"acc_ao_share", 1, ini) != 0,
                             GetPrivateProfileIntW(L"experiment", L"acc_bloom_share", 1, ini) != 0);
    }
    void session_running(bool running) override {
        if (fourViews_)
            views_session_running(running);
    }
    // ACC destroys swapchains on its game thread (the menu's stereo layer at every track load, others at the menu and the
    // session's end) while its render thread acquires and submits: the runtime's destroy then used ACC's immediate context
    // unprotected (a4497571: the driver crashed at track loads on the API route; run 2b, 2026-12-05: four views deadlocked
    // in the Pimax runtime, the game thread in xrDestroySwapchain, the render thread in xrAcquireSwapchainImage). Both
    // methods defer them to the next xrEndFrame on the frame thread (the session's end flushes any left).
    bool defer_swapchain_destroy() const override {
        if (fourViews_ && !deferLogged_.exchange(true))
            simqvfr::log_line("acc: four views: ACC's off-thread swapchain destroys go to the runtime at the next xrEndFrame, "
                              "on the frame thread (as on the API route: the track-load deadlock of run 2b)");
        return apiPath_ || fourViews_;
    }
    // ACC's DLSS on the eyes (at DLAA: periphery_dlaa.h), ours on the focus views with the player's mode and preset.
    bool qvfr_focus_dlss() const override { return apiPath_ || (fourViews_ && ourDlss_); }
    void qvfr_set_dlss(const simqvfr::DlssSettings& s) override {
        // The headset menu's focus mode and preset, live: applied once the menu settles (kLiveSettleMs), so a run of steps
        // remakes ACC's focus features once (stepping back to the applied values applies nothing)
        if (fourViews_ && ourDlss_ && (s.focusScale != (dlssPending_ ? pendingScale_ : dlssScale_) ||
                                       s.focusPreset != (dlssPending_ ? pendingPreset_ : dlssPreset_) ||
                                       s.eyePreset != (dlssPending_ ? pendingEyePreset_ : eyePreset_))) {
            dlssChangedAt_ = GetTickCount64();
            pendingScale_ = s.focusScale;
            pendingPreset_ = s.focusPreset;
            pendingEyePreset_ = s.eyePreset;
            dlssPending_ = true;
        }
        if (apiPath_)
            api_focus_set_dlss(s.focusScale, s.focusPreset);
    }
    // The overlay's badge: MVR, SMVR, or Fallback, as the last frame drew the focus views.
    simqvfr::games::QvfrMultiView qvfr_multi_view() const override {
        using simqvfr::games::QvfrMultiView;
        if (!apiPath_)
            return QvfrMultiView::none;
        switch (api_focus_multi_view_way()) {
            case 1: return QvfrMultiView::nvidia;
            case 2: return QvfrMultiView::software;
            case 3: return QvfrMultiView::fallback;
            default: return QvfrMultiView::none;
        }
    }
    void qvfr_set_leaf_edges(int trees, int fences) override {
        if (apiPath_)
            api_focus_set_leaf_edges(trees, fences);
    }
    bool qvfr_separate_views() const override { return apiPath_; }
    bool qvfr_focus_own_targets() const override { return apiPath_; }
    double qvfr_offer_scale(const Views4Layout& l) const override {
        if (!apiPath_ || !noDlssRoom_)
            return 1.0;
        // With FSR on, ACC renders at its share of the offer: the room (in its render-size targets) planned at that share,
        // the periphery's share of the native eye times it. A pixel margin (0.07 of the eyes' width) over the formula's,
        // for room_x's 16-pixel steps and plan_focus_size's 16 at small peripheries (the rig: room-fxaa-150x80).
        Views4Layout r = l;
        double f = 0;
        if (fsrOn_ && fsrShare_ > 0.1) {
            const RoomFactor plan = plan_room_factor(l.outer_width() * fsrShare_, l.outer_height() * fsrShare_, l.focus,
                                                     l.focusHeight, kRoomMaxOffered);
            f = std::min(kRoomMaxOffered, plan.factor + 0.07);
        } else {
            f = roomSetting_ > 100 ? room_factor(r, roomSetting_, kRoomMaxOffered)
                                   : std::min(kRoomMaxOffered, room_factor(r, roomSetting_, kRoomMaxOffered) + 0.07);
        }
        offerScale_ = f > 1.0 ? f : 1.0;
        return offerScale_;
    }
    void views_offered(uint32_t width, uint32_t height) override {
        offered_[0] = width;
        offered_[1] = height;
        // The room without ACC's DLSS, now the offer is known (qvfr_start's set_room ran before it, with none)
        if (noDlssRoom_ && offerScale_ > 1.0 && roomSetFor_ != offerScale_) {
            roomSetFor_ = offerScale_;
            set_room(layout_);
        }
        send_focus_size();
        if (noDlssRoom_ && offerScale_ > 1.0 && layout_.outer_width() > 0 && box_[0] > 0) {
            // The room checked in pixels (room_plan.h room_x, api_focus.cpp pair_width): the eyes cut to the periphery in
            // the offered targets' corner, the focus pair beside them
            const double nativeW = width / (layout_.outer_width() * offerScale_),
                         nativeH = height / (layout_.outer_height() * offerScale_);
            const double share = fsrOn_ ? fsrShare_ : 1.0;  // (FSR: its render-size targets hold the room)
            const int eyeW = static_cast<int>(std::lround(width * share / offerScale_)),
                      eyeH = static_cast<int>(std::lround(height * share / offerScale_));
            const int fw = static_cast<int>(std::lround(layout_.focus * nativeW)), fh = static_cast<int>(std::lround(layout_.focusHeight * nativeH));
            const int need = room_x(eyeW, 2 + 16) + 2 * fw + 2, have = 2 * static_cast<int>(std::lround(width * share)) + 2;
            roomFits_ = need <= have && fh <= static_cast<int>(std::lround(height * share));
            simqvfr::logf("acc: the room without ACC's DLSS %s: ACC offered %ux%u per eye (%.0f%% of the periphery)%s, its eyes "
                          "cut to %dx%d, the focus pair %dx%d from x %d needs %d of %d wide, %d of %ld high",
                          roomFits_ ? "fits" : "does NOT fit (the focus views made smaller within it)", width, height,
                          offerScale_ * 100, fsrOn_ ? " rendered at FSR's share" : "", eyeW, eyeH, 2 * fw + 2, fh,
                          room_x(eyeW, 2 + 16), need, have, fh, std::lround(height * share));
        }
    }

    bool qvfr_start(const simqvfr::games::QvfrStart& s) override {
        if (fourViews_) {  // the four views: ACC's stereo device patched to draw them (views.cpp; refused, logged, if not)
            const bool started = views_start(s.layout, s.focusFraction, s.focusFractionY, fixes_);
            if (started && ourDlss_)
                views_set_focus_render(dlssScale_ / 100.0);  // the focus views at the focus mode (DLAA: 1)
            if (started && passProbe_.on())
                pass_probe_start(passProbe_);  // diagnostic: the engine probe, the measurement keys (mesh_passes.h)
            return started;
        }
        if (!apiPath_)
            return false;
        // The focus views' sizes, from the layout the layer offered ACC
        layout_ = s.layout;
        launchOuter_ = s.layout.outer_width();
        set_room(s.layout);
        box_[0] = s.focusFraction;
        box_[1] = s.focusFractionY > 0 ? s.focusFractionY : s.focusFraction;
        send_focus_size();
        return true;
    }
    void qvfr_set_gaze(const float (&tan)[2][2], const bool (&valid)[2], bool tracked) override {
        if (apiPath_)
            api_focus_set_gaze(tan, valid, tracked);
        else if (fourViews_)
            views_set_gaze(tan, valid);
    }
    bool wants_gaze() const override { return apiPath_ && apiFocusConfig_.gaze; }
    // The focus boxes converge where the eyes look (api_focus_fixation_m), as on the old QVFR route
    double qvfr_fixation_m() const override { return apiPath_ ? api_focus_fixation_m() : fourViews_ ? fixation_m() : 0.0; }
    void qvfr_set_fixation_aim(const float (&tan)[2], bool valid) override {
        if (apiPath_)
            api_focus_set_fixation_aim(tan, valid);
    }
    // The focus views' sizes live (the periphery stays at ACC's launch size).
    bool qvfr_live_resolution() const override { return apiPath_ || (fourViews_ && GameAdapter::qvfr_live_resolution()); }
    // Live sizes and the box wait until the menu settles (kLiveSettleMs, 1 s, without a change: menu steps come ~0.4 s apart): a run of steps (300% down to
    // 150%, a box 40% down to 20%) makes the focus views and the cut once, at the size chosen, not at every step on the
    // way (2026-11-28: each step remade the twins and our DLSS's features). The layer composes with the box each
    // recorded frame carries (Views4Frame focusTan), so the picture keeps the old box whole until the new one comes.
    static constexpr ULONGLONG kLiveSettleMs = 1000;
    void qvfr_set_live_layout(const Views4Layout& live) override {
        if (fourViews_) {  // the views laid out again in the launch target (views.cpp)
            views_set_live_layout(live);
            return;
        }
        if (!apiPath_)
            return;
        pendingLayout_ = live;
        livePending_ = true;
        liveChangedAt_ = GetTickCount64();
    }
    void apply_live_layout() {
        if (boxPending_) {
            boxPending_ = false;
            box_[0] = pendingBox_[0];
            box_[1] = pendingBox_[1];
            if (!livePending_)
                send_focus_size();
        }
        if (!livePending_)
            return;
        livePending_ = false;
        const Views4Layout& live = pendingLayout_;
        layout_.focus = live.focus;
        layout_.focusHeight = live.focusHeight;
        send_focus_size();
        // R2's cut: the periphery live, down from the size ACC was launched with (that size is the ceiling)
        // (separate views: views4_live_one_size keeps the launch `outer` and puts the live share in width[0], half
        // of the periphery over the layer's width)
        const double liveOuter = live.live ? 2 * live.width[0] * live.layer_width() : live.outer_width();
        if (launchOuter_ > 0 && liveOuter > 0)
            api_focus_set_cut(std::min(1.0, liveOuter / launchOuter_));
    }
    void qvfr_set_live(double focus, double focusY, double, bool) override {
        if (fourViews_) {
            views_set_focus(focus, focusY);
            return;
        }
        if (!apiPath_)
            return;
        const double y = focusY > 0 ? focusY : focus;
        if (pendingBox_[0] == focus && pendingBox_[1] == y)
            return;  // (called at every live change: the box itself unchanged)
        pendingBox_[0] = focus;
        pendingBox_[1] = y;
        if (!(box_[0] > 0) || !boxSet_) {  // the first one (the launch box): at once
            boxSet_ = true;
            box_[0] = focus;
            box_[1] = y;
            send_focus_size();
            return;
        }
        boxPending_ = true;
        liveChangedAt_ = GetTickCount64();
    }
    bool qvfr_dlss_held() override { return false; }
    void qvfr_target_sizes(int (&render)[2], int (&output)[2]) override {
        if (fourViews_)
            views_target(render);
        else
            api_focus_cell(render);  // the atlas's cell (each of the four views inside one)
        output[0] = render[0];
        output[1] = render[1];
    }
    bool qvfr_take_frame(Views4Frame& frame) override {
        return fourViews_ ? views_take_frame(frame) : apiPath_ && api_focus_record(frame);
    }
    bool qvfr_latest_frame(Views4Frame& frame) override {
        return fourViews_ ? views_latest_frame(frame) : apiPath_ && api_focus_record(frame);
    }
    ID3D11Texture2D* qvfr_views_atlas_rects(ID3D11Texture2D* const (&eyes)[2], const XrRect2Di (&rects)[2],
                                            float (&uv)[4][4]) override {
        return apiPath_ ? api_focus_atlas(eyes, rects, uv) : nullptr;
    }
    void qvfr_note_views(const XrView*, uint32_t) override {}
    void qvfr_frame_end() override {  // (the API route's api_focus_frame_end runs at frame_end)
        if (!fourViews_)
            return;
        if (ourDlss_) {
            if (dlssPending_ && GetTickCount64() - dlssChangedAt_ >= kLiveSettleMs)
                apply_four_views_dlss();
            check_eyes_dlaa();
            if (peripheryDlaaTry_ && ++peripheryDlaaFrames_ % 90 == 0 && periphery_dlaa_install(true)) {
                peripheryDlaaTry_ = false;  // _nvngx.dll loaded later than the session (ACC's DLSS switched on)
                simqvfr::log_line("acc four views dlss: NGX found while ACC runs: its next features made as Sim-QVFR's");
            }
        }
        views_frame_end();
        pass_probe_frame_end();
        view_share_frame_end();
        fixation_frame_end();
    }
    bool observes_d3d11() const override { return apiPath_ || baselineDraws_; }
    void frame_end() override {
        if (baselineDraws_)
            api_focus_baseline_frame_end();
        if (apiPath_) {
            if ((livePending_ || boxPending_) && GetTickCount64() - liveChangedAt_ >= kLiveSettleMs)
                apply_live_layout();
            api_focus_frame_end();
            if (++settingsFrames_ % 45 == 1)
                read_mod_settings();  // leaf edges: ACC's own settings (settings.json)
            if (peripheryDlaaTry_ && ++peripheryDlaaFrames_ % 90 == 0 && periphery_dlaa_install(peripheryDlaa_))
                peripheryDlaaTry_ = false;  // _nvngx.dll loaded later than the session (ACC's DLSS switched on)
        }
    }
    void d3d11_session(ID3D11Device* device) override {
        if (fourViews_) {
            if (ourDlss_) {
                peripheryDlaaTry_ = !periphery_dlaa_install(true);
                if (peripheryDlaaTry_)
                    simqvfr::log_line("acc four views dlss: NGX not loaded yet (ACC's DLSS off?); tried again while ACC runs");
            } else if (dlssOffAtLaunch_) {
                simqvfr::log_line("acc four views dlss: the headset told ACC's DLSS is off (8 s)");
                notice(kNoticeAccDlssOff, kNoticeAccDlssOffLine, 8000);
            }
            view_share_start(device);
            fixation_start(device);
            return;
        }
        if (baselineDraws_ && !apiPath_)
            api_focus_baseline_start(device);
        if (!apiPath_)
            return;
        // Before our own NGX starts (focus DLAA): ACC's DLSS at DLAA in every mode (periphery_dlaa.h)
        peripheryDlaaTry_ = !periphery_dlaa_install(peripheryDlaa_);
        if (peripheryDlaaTry_)
            simqvfr::log_line("acc periphery dlaa: NGX not loaded yet (ACC's DLSS off?); tried again while ACC runs");
        // Launch check: ACC's DLSS off in its settings (the player's choice, kept): the headset says how MVR runs
        if (dlssOffAtLaunch_) {
            const bool set = noDlssRoom_ && roomSetFor_ > 1.0;
            const char* why = !noDlssRoom_ ? "acc_room_no_dlss=0" : !(offerScale_ > 1.0) ? "no room offered (the layout asks none)"
                                                                   : "the offer never reached the game (no view sizes asked)";
            simqvfr::logf("acc: launch check: ACC's DLSS is off in its settings (dLSSEnable=false): %s%s; the headset told (8 s)",
                          set ? "MVR on in the room the layer offered" : "MVR not available: ", set ? "" : why);
            if (set)
                simqvfr::games::game_notice("ACC DLSS is off", fsrOn_ ? (roomFits_ ? "MVR on (no-DLSS room, FSR)" : "MVR on (no-DLSS room, FSR; focus made smaller to fit)")
                                                            : roomFits_ ? "MVR on (no-DLSS room)" : "MVR on (no-DLSS room, focus made smaller to fit)", 8000);
            else
                simqvfr::games::game_notice("ACC DLSS is off", (std::string("MVR not available: ") + why).c_str(), 8000);
        }
        if (!api_focus_start(device, apiFocusConfig_))  // (its line says why): ACC's own eyes, no focus views
            simqvfr::games::qvfr_off(simqvfr::games::QvfrOffReason::Rendering,
                                     "acc api focus couldn't start (no D3D11.1 context, or its hooks)");
    }
    void session_destroyed() override {
        if (baselineDraws_)
            api_focus_baseline_stop();
        if (apiPath_)
            api_focus_stop();
        if (fourViews_) {
            fixation_stop();
            view_share_stop();
        }
    }

private:
    // Four views: Sim-QVFR's DLAA on the eyes and DLSS on the focus views through ACC's own DLSS (periphery_dlaa.h
    // periphery_dlaa_four_views, views.h views_set_focus_render). On while ACC's DLSS is on in its menu; [experiment]
    // acc_four_views_dlss=0 (measurement: run 2b's B step) leaves ACC's DLSS as the player set it.
    void four_views_dlss_config(const wchar_t* ini) {
        const simqvfr::DlssSettings dlss = simqvfr::read_dlss_settings(ini);
        dlssScale_ = dlss.focusScale;
        dlssPreset_ = dlss.focusPreset;
        eyePreset_ = dlss.eyePreset;
        const int accDlss = acc_dlss_setting();
        const bool key = GetPrivateProfileIntW(L"experiment", L"acc_four_views_dlss", 1, ini) != 0;
        dlssOffAtLaunch_ = accDlss == 0;
        ourDlss_ = key && accDlss != 0;
        if (ourDlss_ && GetPrivateProfileIntW(L"experiment", L"acc_four_views_dlss_dll", 1, ini) != 0) {
            // Sim-QVFR's DLSS DLL (or the player's [dlss] folder's) first in the path list ACC's NGX init passes on
            const std::wstring folder = dlss.folder.empty() ? simqvfr::core_directory() : dlss.folder;
            const bool there = GetFileAttributesW((folder + L"\\nvngx_dlss.dll").c_str()) != INVALID_FILE_ATTRIBUTES;
            simqvfr::logf("acc four views dlss: Sim-QVFR's DLSS DLL %ls\\nvngx_dlss.dll %s", folder.c_str(),
                          there ? "put first in ACC's NGX path list ([experiment] acc_four_views_dlss_dll=1)"
                                : "NOT there: ACC's own DLSS DLL");
            periphery_dlaa_dll_folder(there ? folder.c_str() : L"");
        }
        if (ourDlss_) {
            periphery_dlaa_watch(true);  // before ACC's DLSS asks its render size (render = output: the family at 1.0)
            periphery_dlaa_four_views(true, eyePreset_, dlssPreset_);
        }
        simqvfr::logf("acc four views dlss: %s (ACC's DLSS %s in its settings; focus mode %d%%, focus preset %d, eye "
                      "preset %d)",
                      ourDlss_ ? "on: the eyes at DLAA, the focus views at Sim-QVFR's focus mode, through ACC's own DLSS"
                      : !key   ? "off: [experiment] acc_four_views_dlss=0 (ACC's DLSS as the player set it)"
                               : "off: ACC's DLSS is off, every view rendered at its size with ACC's TAA",
                      accDlss == 1 ? "on" : accDlss == 0 ? "off" : "unknown (tried)", dlssScale_, dlssPreset_, eyePreset_);
    }
    void apply_four_views_dlss() {
        dlssPending_ = false;
        if (pendingScale_ == dlssScale_ && pendingPreset_ == dlssPreset_ && pendingEyePreset_ == eyePreset_)
            return;  // (stepped back to what runs)
        if (periphery_dlaa_four_views_failed())
            return;  // (Sim-QVFR's part off this launch: said so)
        dlssScale_ = pendingScale_;
        dlssPreset_ = pendingPreset_;
        eyePreset_ = pendingEyePreset_;
        // A preset: each feature of its role remade at its next evaluation (periphery_dlaa.h); the focus mode: the focus
        // views' size (ACC's DLSS takes a smaller input in the same feature, run 2b: no remake needed)
        periphery_dlaa_four_views(true, eyePreset_, dlssPreset_);
        views_set_focus_render(dlssScale_ / 100.0);
        simqvfr::logf("acc four views dlss: the headset's focus mode %d%%, focus preset %d, eye preset %d applied (the menu "
                      "settled %llu ms)", dlssScale_, dlssPreset_, eyePreset_, static_cast<unsigned long long>(kLiveSettleMs));
    }
    // The self-check: with ACC's DLSS and ours on, the eyes must render at their output size (DLAA); two checks in a row 5 s
    // apart (after the first 900 rendered frames, so ACC's DLSS has made its features) that find them smaller: logged
    // loudly and the headset told, once (run 2b's step A ran at ACC's own Quality without a word).
    void check_eyes_dlaa() {
        if (eyesChecked_ || ++eyeCheckFrames_ % 360 != 0 || views_rendered_frames() < 900 || periphery_dlaa_four_views_failed())
            return;
        int rendered[4] = {}, output[4] = {};
        if (!views_view_rect(0, rendered) || !views_output_rect(0, output))
            return;
        if (rendered[2] == output[2] && rendered[3] == output[3]) {
            eyesShort_ = 0;
            if (!eyesOkLogged_) {
                eyesOkLogged_ = true;
                simqvfr::logf("acc four views dlss: self-check: the eyes render at their output size %dx%d (DLAA)", output[2],
                              output[3]);
                simqvfr::logf("report: ACC: DLAA self-check passed: the eyes at their output size %dx%d; focus DLSS at %d%%",
                              output[2], output[3], dlssScale_);
            }
            return;
        }
        if (++eyesShort_ < 2)
            return;
        eyesChecked_ = true;
        simqvfr::logf("acc four views dlss: SELF-CHECK FAILED: the eyes render %dx%d of their %dx%d output, not DLAA (ACC's "
                      "DLSS kept its own render size: the query wasn't answered by ours); Sim-QVFR's focus DLSS off",
                      rendered[2], rendered[3], output[2], output[3]);
        views_set_focus_render(0);
        notice(kNoticeDlaaNotRunning, kNoticeDlaaNotRunningLine, 10000);
        simqvfr::log_line("report: ACC: DLAA self-check FAILED: the eyes below their output size (ACC's DLSS upscaled them)");
    }
    uint64_t eyeCheckFrames_ = 0;
    int eyesShort_ = 0;
    bool eyesChecked_ = false, eyesOkLogged_ = false;
    bool ourDlss_ = false;            // four views: Sim-QVFR's DLAA and focus DLSS through ACC's DLSS
    int dlssScale_ = 100, dlssPreset_ = 0, eyePreset_ = 11;
    bool dlssPending_ = false;
    int pendingScale_ = 100, pendingPreset_ = 0, pendingEyePreset_ = 11;
    ULONGLONG dlssChangedAt_ = 0;
    bool peripheryDlaa_ = true, peripheryDlaaTry_ = false;  // [experiment] acc_periphery_dlaa (periphery_dlaa.h)
    uint64_t peripheryDlaaFrames_ = 0;
    uint64_t settingsFrames_ = 0;  // (ACC's own settings read every 45 frames)
    // The API path's focus views: each the box's share of the native eye at the focus density (layout.focus x the
    // native width; the native size from what ACC was offered, outer x native).
    void send_focus_size() {
        if (!apiPath_ || !offered_[0] || !offered_[1] || !(layout_.outer_width() > 0) || !(layout_.outer_height() > 0) ||
            !(box_[0] > 0))
            return;
        const double nativeW = offered_[0] / (layout_.outer_width() * offerScale_),
                     nativeH = offered_[1] / (layout_.outer_height() * offerScale_);
        const int w = static_cast<int>(std::lround(layout_.focus * nativeW));
        const int h = static_cast<int>(std::lround(layout_.focusHeight * nativeH));
        api_focus_set_layout(w, h, box_[0], box_[1]);
    }
    // R2's room (periphery_dlaa.h): before ACC's DLSS asks its render size. Room beside the eye pair for the focus pair
    // (both focus views and a few pixels of gap, 5% more for the box or density raised live) and the focus view's
    // height; UE scales its targets on both axes. Above 200% none (UE's upscalers stop at 2x).
    void set_room(const Views4Layout& l) {
        if (noDlssRoom_) {  // the layer offered the room (qvfr_offer_scale)
            if (offerScale_ > 1.0) {
                api_focus_set_room(offerScale_);
                api_focus_set_room_no_dlss(true);
                simqvfr::logf("acc: room without ACC's DLSS: offered %.0f%% of the periphery's size; the eyes drawn at the "
                              "periphery's size in its targets' corner to its final image", offerScale_ * 100);
            }
            return;
        }
        if (!peripheryDlaa_ || roomSetting_ == 0 || !(l.outer_width() > 0) || !(l.outer_height() > 0))
            return;
        const RoomFactor plan = plan_room_factor(l.outer_width(), l.outer_height(), l.focus, l.focusHeight, kRoomMaxWithDlss);
        const double f = roomSetting_ > 100 ? std::min(roomSetting_ / 100.0, kRoomMaxWithDlss) : plan.factor;
        if (plan.capped && roomSetting_ <= 100)
            simqvfr::logf("acc: room: %.0f%% asked (focus %.2f x %.2f beside a %.2f x %.2f periphery), %.0f%% made (ACC's "
                          "DLSS stops at twice its output): the focus views drawn smaller to fit beside the eyes, Sim-QVFR's "
                          "DLSS bringing them to their size", plan.asked * 100, l.focus, l.focusHeight, l.outer_width(),
                          l.outer_height(), f * 100);
        periphery_dlaa_room_probe(static_cast<int>(std::lround(f * 100)));
        api_focus_set_room(f);
        simqvfr::logf("acc: room: ACC's render size asked at %.0f%% of its output (focus %.2f x %.2f beside a %.2f x %.2f "
                      "periphery): the eyes drawn at their output size in its corner", f * 100, l.focus, l.focusHeight,
                      l.outer_width(), l.outer_height());
    }
    int roomSetting_ = 0;
    bool noDlssRoom_ = false;          // ACC's DLSS off in its settings at launch: the room offered by the layer
    bool dlssOffAtLaunch_ = false;     // ACC's DLSS off in its settings at launch (the launch check's notice)
    double roomSetFor_ = 0;            // the offer the room without ACC's DLSS was set for (views_offered)
    bool roomFits_ = true;             // ... and whether the focus pair fits it in pixels
    bool fsrOn_ = false;               // ACC's FSR on at launch (aMDFSREnable)
    double fsrShare_ = 1.0;            // ... the share of the offer it renders at (aMDFSRQuality)
    mutable double offerScale_ = 1.0;  // qvfr_offer_scale's answer
    bool apiPath_ = false;      // QVFR with the API path (configure): the layer composes
    bool baselineDraws_ = false;  // baseline=1 with acc_baseline_draws: the game's draws counted (api_focus_baseline_*)
    Views4Layout layout_;       // the focus views' share of the native eye (launch, then live)
    double launchOuter_ = 0;    // the periphery's share at launch (R2's cut scales down from it)
    double box_[2] = {0.3, 0.3};
    Views4Layout pendingLayout_;       // the last live layout asked, waiting for the menu to settle
    bool livePending_ = false;
    double pendingBox_[2] = {0, 0};    // the last box asked (qvfr_set_live), waiting likewise
    bool boxPending_ = false, boxSet_ = false;
    ULONGLONG liveChangedAt_ = 0;
    uint32_t offered_[2] = {0, 0};
    ApiFocusConfig apiFocusConfig_;
    bool fourViews_ = false;         // the four views run this launch (configure: QVFR on, the build matched)
    mutable std::atomic<bool> deferLogged_{false};  // defer_swapchain_destroy's first answer in four views logged
    ViewsFixes fixes_;               // [experiment] acc_* fixes of the four views (views.h)
    PassProbeConfig passProbe_;      // acc_pass_probe / acc_focus_skip / acc_gather_clear (mesh_passes.h)
    GateRun gates_;                  // acc_focus / acc_copies (gates.h)
};

}  // namespace

simqvfr::games::GameAdapter& adapter() {
    static AccAdapter a;
    return a;
}

}  // namespace acc
