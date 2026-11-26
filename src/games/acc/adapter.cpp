#include "adapter.h"

#include <windows.h>

#include <shlobj.h>

#include <atomic>
#include <cmath>
#include <fstream>
#include <sstream>
#include <string>

#include "../../log.h"
#include "../diag_switches.h"
#include "api_focus.h"
#include "periphery_dlaa.h"
#include "api_probe.h"
#include "fixation.h"
#include "game.h"
#include "gates.h"
#include "mesh_passes.h"
#include "view_share.h"
#include "views.h"

namespace acc {
namespace {

using simqvfr::Views4Frame;
using simqvfr::Views4Layout;

// ACC's own video setting, read only (Documents\Assetto Corsa Competizione\Config\menuSettings.json, "dLSSEnable"):
// whether its DLSS will run this launch. -1: unknown.
int acc_dlss_setting() {
    PWSTR docs = nullptr;
    std::wstring path;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs)) && docs)
        path = std::wstring(docs) + L"\\Assetto Corsa Competizione\\Config\\menuSettings.json";
    if (docs)
        CoTaskMemFree(docs);
    if (path.empty())
        return -1;
    std::ifstream f(path, std::ios::binary);
    if (!f)
        return -1;
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string t = ss.str();
    const size_t k = t.find("\"dLSSEnable\"");
    if (k == std::string::npos)
        return -1;
    const size_t colon = t.find(':', k);
    if (colon == std::string::npos)
        return -1;
    const size_t v = t.find_first_not_of(" \t\r\n", colon + 1);
    if (v == std::string::npos)
        return -1;
    if (t.compare(v, 4, "true") == 0)
        return 1;
    if (t.compare(v, 5, "false") == 0)
        return 0;
    return -1;
}

// R2's room factor for a layout: room beside the eye pair for the focus pair (both focus views and a few pixels of
// gap, 5% more for the box or density raised live) and the focus view's height. 0: none (above 200%).
double room_factor(const Views4Layout& l, int setting) {
    if (!(l.outer_width() > 0) || !(l.outer_height() > 0))
        return 0;
    double f = setting > 100 ? setting / 100.0
                             : std::max(1.0 + 1.05 * l.focus / l.outer_width() + 0.01, 1.05 * l.focusHeight / l.outer_height());
    f = std::ceil(f * 100) / 100;
    return f > 2.0 ? 0 : f;
}

class AccAdapter final : public simqvfr::games::GameAdapter {
public:
    const simqvfr::games::GameInfo* info() const override { return &kGame; }
    bool qvfr_composable() const override { return false; }    // not by the D3D12 compositor:
    bool qvfr_compose_d3d11() const override { return true; }  // ACC is D3D11
    // The API path (acc_api_focus=1 with QVFR, api_focus.h): ACC draws its own two eyes at the periphery's size, the focus
    // views are our textures, and the layer composes the four from our atlas (built-in compositor or the runtime's).
    // Otherwise the deprecated 4views path: instanced stereo pairs, each its own width.
    void configure(const wchar_t* ini) override {
        wchar_t mode[32] = {};
        GetPrivateProfileStringW(L"experiment", L"mode", L"off", mode, 32, ini);
        const bool baseline = GetPrivateProfileIntW(L"experiment", L"baseline", 0, ini) != 0;
        const ApiFocusConfig focus = api_focus_config(ini);
        apiPath_ = focus.on && !baseline && _wcsicmp(mode, L"views4") == 0;
        if (apiPath_) {
            apiFocus_ = true;
            apiFocusConfig_ = focus;
            apiFocusConfig_.composed = true;
            const int dlaaMode = static_cast<int>(GetPrivateProfileIntW(L"experiment", L"acc_periphery_dlaa", 1, ini));
            peripheryDlaa_ = dlaaMode != 0;
            periphery_dlaa_mode(dlaaMode);
            // R2's room (acc_room: 1 worked out from the layout at the session's start, 0 off, > 100 that percent)
            // (the player's switch, [quad] multi_view, gives the room; [experiment] acc_room overrides it)
            const int multiView = static_cast<int>(GetPrivateProfileIntW(L"quad", L"multi_view", 0, ini)) != 0 ? 1 : 0;
            roomSetting_ = static_cast<int>(GetPrivateProfileIntW(L"experiment", L"acc_room", multiView, ini));
            // Without ACC's DLSS the room comes from the layer: ACC offered more than the periphery's size
            // (qvfr_offer_scale), its eyes cut to the periphery's size in their corner to its final image.
            const int dlssSetting = acc_dlss_setting();
            noDlssRoom_ = roomSetting_ != 0 && dlssSetting == 0;
            simqvfr::logf("acc: ACC's DLSS %s in its settings%s", dlssSetting == 1 ? "on" : dlssSetting == 0 ? "off" : "unknown",
                          noDlssRoom_ ? ": the room offered by the layer (ACC's targets larger than its eyes)" : "");
            periphery_dlaa_watch(peripheryDlaa_);
            const simqvfr::DlssSettings dlss = simqvfr::read_dlss_settings(ini);
            api_focus_set_dlss(dlss.focusScale, dlss.focusPreset);
            simqvfr::log_line("acc: QVFR through the API path (ACC's own two eyes at the periphery's size, the focus views "
                              "drawn again at the D3D11 level, the four composed by the layer); no game memory written");
        }
    }
    bool qvfr_eye_columns() const override { return !apiPath_; }
    bool defer_swapchain_destroy() const override { return apiPath_; }
    // ACC's DLSS on the eyes (at DLAA: periphery_dlaa.h), ours on the focus views with the player's mode and preset.
    bool qvfr_focus_dlss() const override { return apiPath_; }
    void qvfr_set_dlss(const simqvfr::DlssSettings& s) override {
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
        const double f = room_factor(l, roomSetting_);
        offerScale_ = f > 1.0 ? f : 1.0;
        return offerScale_;
    }
    void views_offered(uint32_t width, uint32_t height) override {
        offered_[0] = width;
        offered_[1] = height;
        send_focus_size();
    }

    bool qvfr_start(const simqvfr::games::QvfrStart& s) override {
        if (apiPath_) {  // nothing of the 4views path: the focus views' sizes, from the layout the layer offered ACC
            layout_ = s.layout;
            launchOuter_ = s.layout.outer_width();
            set_room(s.layout);
            box_[0] = s.focusFraction;
            box_[1] = s.focusFractionY > 0 ? s.focusFractionY : s.focusFraction;
            send_focus_size();
            return true;
        }
        // The copies gate: views 2-3 the eyes' cameras (no box), at the eyes' size (qvfr_copies_layout).
        const double box = gates_.copies ? 0.0 : s.focusFraction;
        if (!views_start(s.layout, box, s.focusFractionY, fixes_))
            return false;
        if (passProbe_.on())
            pass_probe_start(passProbe_);  // diagnostic: the mesh pass probe / A/B (mesh_passes.h)
        return true;
    }
    // No focus cull yet. Live resolution: the views laid out again in the launch target (views.cpp).
    void qvfr_set_gaze(const float (&tan)[2][2], const bool (&valid)[2], bool tracked) override {
        if (apiFocus_)
            api_focus_set_gaze(tan, valid, tracked);
        else
            views_set_gaze(tan, valid);
    }
    bool wants_gaze() const override { return apiFocus_ && apiFocusConfig_.gaze; }
    // The copies gate keeps its launch layout (views 2-3 at the eyes' size): no live resolution then. The API path
    // takes the focus views' sizes live (the periphery stays at ACC's launch size).
    bool qvfr_live_resolution() const override {
        return apiPath_ || (!gates_.copies && GameAdapter::qvfr_live_resolution());
    }
    void qvfr_set_live_layout(const Views4Layout& live) override {
        if (apiPath_) {
            layout_.focus = live.focus;
            layout_.focusHeight = live.focusHeight;
            send_focus_size();
            // R2's cut: the periphery live, down from the size ACC was launched with (that size is the ceiling)
            // (separate views: views4_live_one_size keeps the launch `outer` and puts the live share in width[0], half
            // of the periphery over the layer's width)
            const double liveOuter = live.live ? 2 * live.width[0] * live.layer_width() : live.outer_width();
            if (launchOuter_ > 0 && liveOuter > 0)
                api_focus_set_cut(std::min(1.0, liveOuter / launchOuter_));
            return;
        }
        if (gates_.copies) {
            if (!liveIgnoredLogged_)
                simqvfr::log_line("acc copies: live layouts ignored (the gate keeps views 2-3 at the eyes' size)");
            liveIgnoredLogged_ = true;
            return;
        }
        views_set_live_layout(live);
    }
    void qvfr_set_live(double focus, double focusY, double, bool) override {
        if (apiPath_) {
            box_[0] = focus;
            box_[1] = focusY > 0 ? focusY : focus;
            send_focus_size();
            return;
        }
        if (!gates_.copies)
            views_set_focus(focus, focusY);
    }
    bool qvfr_dlss_held() override { return false; }
    void qvfr_target_sizes(int (&render)[2], int (&output)[2]) override {
        if (apiPath_) {  // the atlas's cell (each of the four views inside one)
            api_focus_cell(render);
            output[0] = render[0];
            output[1] = render[1];
            return;
        }
        views_target(render);
        output[0] = render[0];
        output[1] = render[1];
    }
    bool qvfr_take_frame(Views4Frame& frame) override { return apiPath_ ? api_focus_record(frame) : views_take_frame(frame); }
    bool qvfr_latest_frame(Views4Frame& frame) override {
        return apiPath_ ? api_focus_record(frame) : views_latest_frame(frame);
    }
    ID3D11Texture2D* qvfr_views_atlas_rects(ID3D11Texture2D* const (&eyes)[2], const XrRect2Di (&rects)[2],
                                            float (&uv)[4][4]) override {
        return apiPath_ ? api_focus_atlas(eyes, rects, uv) : nullptr;
    }
    void qvfr_note_views(const XrView*, uint32_t) override {}
    bool qvfr_copies_layout(const wchar_t* ini) const override { return gate_run(ini).copies; }
    bool qvfr_wants_game_image() const override { return gates_on(); }
    void qvfr_game_image(ID3D11Texture2D* image, const int (&rects)[4][4]) override { gates_image(image, rects); }
    // The fixation distance (fixation.h), unless switch 6 (acc_diag) turned the convergence off: the boxes parallel.
    double qvfr_fixation_m() const override { return convergeOff_.load(std::memory_order_relaxed) ? 0.0 : fixation_m(); }
    void qvfr_frame_end() override {
        if (apiPath_)
            return;  // api_focus_frame_end runs at frame_end
        diag_poll();
        views_frame_end();
        view_share_frame_end();
        fixation_frame_end();
        pass_probe_frame_end();
    }
    void session_running(bool running) override {
        if (!apiPath_)
            views_session_running(running);
    }
    void instance_created(const wchar_t* ini, const wchar_t* mode) override {
        // The API-level probe (api_probe.h; acc_api_probe=1): ACC's own two eyes only (baseline=1), since QVFR's four
        // views hook the same d3d11 functions.
        const bool views4 = mode && _wcsicmp(mode, L"views4") == 0;
        // The API-level QVFR's first step (api_focus.h; acc_api_focus=1): likewise outside the four views; it owns the
        // context hooks, so the probe stays off with it.
        if (const ApiFocusConfig focus = api_focus_config(ini); focus.on && !apiPath_) {
            if (views4)
                simqvfr::log_line("acc api focus: off: QVFR's four views run (use it with baseline=1)");
            else {
                apiFocus_ = true;
                apiFocusConfig_ = focus;
            }
        }
        if (const ApiProbeConfig probe = api_probe_config(ini); probe.on) {
            if (views4)
                simqvfr::log_line("acc api probe: off: QVFR's four views run (use it with baseline=1)");
            else if (apiFocus_)
                simqvfr::log_line("acc api probe: off: acc_api_focus runs (they share the context hooks)");
            else
                apiProbe_ = api_probe_install(probe);
        }
        fixes_ = views_fixes(ini);
        gates_ = gate_run(ini);
        passProbe_ = pass_probe_config(ini);
        gates_start(gates_);
        view_share_configure(GetPrivateProfileIntW(L"experiment", L"acc_ssr_share", 1, ini) != 0,
                             GetPrivateProfileIntW(L"experiment", L"acc_ao_share", 1, ini) != 0,
                             GetPrivateProfileIntW(L"experiment", L"acc_bloom_share", 1, ini) != 0);
        // Diagnostic switches (acc_diag=1): Ctrl+Alt+1 SSR, 2 ambient occlusion, 3 the sun's shadows, 4 the focus
        // views' sharing of their eye's SSR, AO and bloom, 5 contact shadows, 6 the focus boxes' convergence, 7 the
        // bloom share alone.
        if (diag_.start(ini, L"acc", {L"ssr", L"ao", L"shadow", L"share", L"contact", L"converge", L"bloomshare"}) &&
            views_diag_start())
            simqvfr::logf("acc diagnostics: switches on (Ctrl+Alt+1 SSR, 2 AO, 3 sun shadows, 4 view share, 5 contact "
                          "shadows, 6 box convergence, 7 bloom share), the ini's read from %ls",
                          diag_.ini().c_str());
    }
    bool observes_d3d11() const override { return apiProbe_ || apiFocus_; }
    void frame_end() override {
        if (apiProbe_)
            api_probe_frame_end();
        if (apiFocus_) {
            api_focus_frame_end();
            if (peripheryDlaaTry_ && ++peripheryDlaaFrames_ % 90 == 0 && periphery_dlaa_install(peripheryDlaa_))
                peripheryDlaaTry_ = false;  // _nvngx.dll loaded later than the session (ACC's DLSS switched on)
        }
    }
    void d3d11_session(ID3D11Device* device) override {
        if (apiFocus_) {
            // Before our own NGX starts (focus DLAA): ACC's DLSS at DLAA in every mode (periphery_dlaa.h)
            peripheryDlaaTry_ = !periphery_dlaa_install(peripheryDlaa_);
            if (peripheryDlaaTry_)
                simqvfr::log_line("acc periphery dlaa: NGX not loaded yet (ACC's DLSS off?); tried again while ACC runs");
            api_focus_start(device, apiFocusConfig_);
            return;
        }
        if (apiProbe_) {
            api_probe_device(device);
            return;
        }
        view_share_start(device);
        fixation_start(device);
    }
    void session_destroyed() override {
        if (apiProbe_)
            api_probe_stop();
        if (apiFocus_)
            api_focus_stop();
        fixation_stop();
        view_share_stop();
    }

private:
    bool peripheryDlaa_ = true, peripheryDlaaTry_ = false;  // [experiment] acc_periphery_dlaa (periphery_dlaa.h)
    uint64_t peripheryDlaaFrames_ = 0;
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
        double f = roomSetting_ > 100 ? roomSetting_ / 100.0
                                      : std::max(1.0 + 1.05 * l.focus / l.outer_width() + 0.01, 1.05 * l.focusHeight / l.outer_height());
        f = std::ceil(f * 100) / 100;
        if (f > 2.0) {
            simqvfr::logf("acc: room: %.0f%% asked (focus %.2f beside a %.2f periphery): above 200%%, none: the focus views in "
                          "their own textures", f * 100, l.focus, l.outer_width());
            return;
        }
        periphery_dlaa_room_probe(static_cast<int>(std::lround(f * 100)));
        api_focus_set_room(f);
        simqvfr::logf("acc: room: ACC's render size asked at %.0f%% of its output (focus %.2f x %.2f beside a %.2f x %.2f "
                      "periphery): the eyes drawn at their output size in its corner", f * 100, l.focus, l.focusHeight,
                      l.outer_width(), l.outer_height());
    }
    int roomSetting_ = 0;
    bool noDlssRoom_ = false;          // ACC's DLSS off in its settings at launch: the room offered by the layer
    mutable double offerScale_ = 1.0;  // qvfr_offer_scale's answer
    bool apiPath_ = false;      // acc_api_focus=1 with QVFR: the layer composes (configure)
    Views4Layout layout_;       // the focus views' share of the native eye (launch, then live)
    double launchOuter_ = 0;    // the periphery's share at launch (R2's cut scales down from it)
    double box_[2] = {0.3, 0.3};
    uint32_t offered_[2] = {0, 0};
    ViewsFixes fixes_;                    // [experiment] acc_* fixes (views.h)
    GateRun gates_;                       // acc_copies / acc_focus (gates.h)
    PassProbeConfig passProbe_;           // acc_pass_probe / acc_focus_skip_ab (mesh_passes.h)
    bool liveIgnoredLogged_ = false;
    bool apiProbe_ = false;               // acc_api_probe=1 (api_probe.h)
    bool apiFocus_ = false;               // acc_api_focus=1 (api_focus.h)
    ApiFocusConfig apiFocusConfig_;
    std::atomic<bool> convergeOff_{false};  // acc_diag switch 6
    simqvfr::games::DiagSwitches diag_;  // acc_diag=1
    void diag_poll() {
        if (!diag_.poll())
            return;
        for (int k = 0; k < 3; ++k)
            views_set_diag(k, diag_.off(k));
        view_share_set_off(diag_.off(3), diag_.off(6));
        // Contact shadows (abi.h kDiagCvars[3]): switch 5 flips the launch setting (held off by acc_contact_shadows_off).
        const bool contactOff = views_contact_shadows_held() != diag_.off(4);
        views_set_diag(3, contactOff);
        convergeOff_.store(diag_.off(5), std::memory_order_relaxed);
        simqvfr::logf("acc diagnostics: SSR %s, AO %s, sun shadows %s, view share %s, contact shadows %s, box convergence %s, "
                      "bloom share %s (from the next frame)",
                      diag_.off(0) ? "OFF" : "on", diag_.off(1) ? "OFF" : "on", diag_.off(2) ? "OFF" : "on",
                      diag_.off(3) ? "OFF" : "on", contactOff ? "OFF" : "on", diag_.off(5) ? "OFF (parallel)" : "on",
                      diag_.off(6) ? "OFF" : "on");
    }
};

}  // namespace

simqvfr::games::GameAdapter& adapter() {
    static AccAdapter a;
    return a;
}

}  // namespace acc
