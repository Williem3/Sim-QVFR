// A first-party game's GameAdapter as a mod (mod.hpp), for the games still built into sim-qvfr.dll: every entry
// converts the ABI's structs back to the core's types and forwards to the adapter, and every query answers the
// adapter's own value (never the core's default), so the game behaves exactly as when the layer held its adapter
// directly. The step before a game moves into its own DLL (docs/architecture/mod-manager-plan.md, phase 1).
#pragma once

#include <cstddef>
#include <cstring>
#include <string>
#include <memory>

#include "../games/adapter.h"
#include "../quad/regulator_settings.h"
#include "convert.h"
#include "mod.hpp"
#include "mod_ext.h"

namespace simqvfr::mod_api {

// A first-party adapter's focus views (quad/focus_images.h) as the ABI's FocusImages.
class FocusImagesMod final : public sqvfr::FocusImages {
public:
    explicit FocusImagesMod(simqvfr::FocusImages& images) : i_(images) {}

    void early(const SqvfrFocusImagesStart& s) override { i_.early(from_c(s)); }
    bool start(const SqvfrFocusImagesStart& s) override { return i_.start(from_c(s)); }
    void frame_end() override { i_.frame_end(); }
    void set_gaze(const float (&ndc)[2][2]) override { i_.set_gaze(ndc); }
    void set_size(double k, double kY, double render) override { i_.set_size(k, kY, render); }
    void set_box(double box, double boxY) override { i_.set_box(box, boxY); }
    void set_eye_scale(double scale) override { i_.set_eye_scale(scale); }
    void set_stock(bool on) override { i_.set_stock(on); }
    void set_eye_texture_match(double share, double mips) override { i_.set_eye_texture_match(share, mips); }
    bool focus_image(SqvfrFocusImage& out) override {
        simqvfr::FocusImage f;
        if (!i_.focus_image(f))
            return false;
        sqvfr::write_sized(&out, to_c(f));  // (no further than the core's struct: an older core's is smaller)
        return true;
    }
    bool eye_region(float& fx, float& fy) override { return i_.eye_region(fx, fy); }
    void eye_allow(bool composed) override { i_.eye_allow(composed); }
    void gpu_scope(bool compositor) override { i_.gpu_scope(compositor); }
    bool census(uint32_t frames) override { return i_.census(frames); }
    void set_live_diag(uint32_t bits) override { i_.set_live_diag(bits); }
    void set_dlss_presets(int32_t eye, int32_t focus) override { i_.set_dlss_presets(eye, focus); }
    bool dlss_state(SqvfrFocusDlssState& out) override {
        simqvfr::FocusDlssState d;
        if (!i_.dlss_state(d))
            return false;
        sqvfr::write_sized(&out, to_c(d));  // (no further than the core's struct: an older core's is smaller)
        return true;
    }
    bool allowed(const wchar_t* ini, char* why, uint32_t whyBytes) override {
        std::string text;
        const bool ok = i_.allowed(ini, text);
        if (why && whyBytes) {
            const size_t n = text.size() < whyBytes - 1 ? text.size() : whyBytes - 1;
            std::memcpy(why, text.data(), n);
            why[n] = 0;
        }
        return ok;
    }
    bool take_off_notice() override { return i_.take_off_notice(); }

private:
    simqvfr::FocusImages& i_;
};

class AdapterMod final : public sqvfr::Mod {
public:
    explicit AdapterMod(games::GameAdapter& adapter) : a_(adapter) { make_extensions(); }
    AdapterMod(const AdapterMod&) = delete;  // its extension tables point at it
    AdapterMod& operator=(const AdapterMod&) = delete;

    int32_t has_qvfr() override { return to_c(a_.has_qvfr()); }
    void views_offered(uint32_t w, uint32_t h) override { a_.views_offered(w, h); }
    int32_t own_qvfr(const wchar_t* ini) override { return to_c(a_.own_qvfr(ini)); }
    int32_t qvfr_composable() override { return to_c(a_.qvfr_composable()); }
    int32_t qvfr_compose_d3d11() override { return to_c(a_.qvfr_compose_d3d11()); }
    int32_t qvfr_eye_columns() override { return to_c(a_.qvfr_eye_columns()); }
    int32_t qvfr_one_view_size() override { return to_c(a_.qvfr_one_view_size()); }
    int32_t qvfr_separate_views() override { return to_c(a_.qvfr_separate_views()); }
    bool qvfr_eye_extent(uint32_t (&w)[2], uint32_t (&h)[2]) override {
        unsigned uw[2] = {w[0], w[1]}, uh[2] = {h[0], h[1]};
        const bool ok = a_.qvfr_eye_extent(uw, uh);
        for (int e = 0; e < 2; ++e) {
            w[e] = uw[e];
            h[e] = uh[e];
        }
        return ok;
    }
    void* qvfr_views_atlas(void* const (&eyes)[2], float (&uv)[4][4]) override {
        ID3D11Texture2D* const e[2] = {static_cast<ID3D11Texture2D*>(eyes[0]), static_cast<ID3D11Texture2D*>(eyes[1])};
        return a_.qvfr_views_atlas(e, uv);
    }
    int32_t attaches_action_sets() override { return to_c(a_.attaches_action_sets()); }
    // 0 would read as "the core's default" (30): an adapter answering 0 itself is passed as 0 seconds can't be, so it
    // gets 1 instead (no first-party adapter answers 0).
    uint32_t hang_watch_s() override {
        const unsigned s = a_.hang_watch_s();
        return s ? s : 1;
    }

    bool qvfr_start(const SqvfrQvfrStart& s) override { return a_.qvfr_start(from_c(s)); }
    void qvfr_set_gaze(const float (&tan)[2][2], const int32_t (&valid)[2], bool gazeSample) override {
        const bool v[2] = {valid[0] != 0, valid[1] != 0};
        a_.qvfr_set_gaze(tan, v, gazeSample);
    }
    void qvfr_set_live_layout(const SqvfrLayout& live) override { a_.qvfr_set_live_layout(from_c(live)); }
    int32_t qvfr_live_resolution() override { return to_c(a_.qvfr_live_resolution()); }
    int32_t qvfr_periphery_next_start() override { return to_c(a_.qvfr_periphery_next_start()); }
    int32_t framegen_paced_d3d12() override { return to_c(a_.framegen_paced_d3d12()); }
    void qvfr_set_live(double fx, double fy, double cull, bool gaze) override { a_.qvfr_set_live(fx, fy, cull, gaze); }
    void qvfr_set_focus_mask(bool on, const SqvfrFocusArea& area, int32_t margin) override {
        a_.qvfr_set_focus_mask(on, from_c(area), margin);
    }
    void qvfr_set_focus_visible(const float (&visible)[4]) override { a_.qvfr_set_focus_visible(visible); }
    void qvfr_set_dlss(const SqvfrDlssSettings& d) override { a_.qvfr_set_dlss(from_c(d)); }
    bool qvfr_dlss_held() override { return a_.qvfr_dlss_held(); }
    void qvfr_target_sizes(int32_t (&render)[2], int32_t (&output)[2]) override {
        int r[2] = {}, o[2] = {};
        a_.qvfr_target_sizes(r, o);
        for (int i = 0; i < 2; ++i) {
            render[i] = r[i];
            output[i] = o[i];
        }
    }
    bool qvfr_take_frame(SqvfrViews4Frame& c) override {
        Views4Frame f = from_c(c);
        if (!a_.qvfr_take_frame(f))
            return false;
        c = to_c(f);
        return true;
    }
    bool qvfr_latest_frame(SqvfrViews4Frame& c) override {
        Views4Frame f = from_c(c);
        if (!a_.qvfr_latest_frame(f))
            return false;
        c = to_c(f);
        return true;
    }
    double qvfr_fixation_m() override { return a_.qvfr_fixation_m(); }
    void qvfr_note_views(const SqvfrView* views, uint32_t count) override {
        XrView x[kViewsMax];
        const uint32_t n = views ? (count < kViewsMax ? count : kViewsMax) : 0;
        for (uint32_t i = 0; i < n; ++i)
            x[i] = xr_view_from_c(views[i]);
        a_.qvfr_note_views(n ? x : nullptr, n);
    }
    void qvfr_jitter_views(SqvfrView* views, uint32_t count) override {
        if (!views)
            return;
        XrView x[kViewsMax];
        const uint32_t n = count < kViewsMax ? count : kViewsMax;
        for (uint32_t i = 0; i < n; ++i)
            x[i] = xr_view_from_c(views[i]);
        a_.qvfr_jitter_views(x, n);
        for (uint32_t i = 0; i < n; ++i)
            views[i] = to_c(x[i]);
    }
    void visibility_mask_taken(uint32_t view) override { a_.visibility_mask_taken(view); }
    void qvfr_frame_end() override { a_.qvfr_frame_end(); }
    int32_t qvfr_multi_view() override {
        switch (a_.qvfr_multi_view()) {
            case games::QvfrMultiView::nvidia: return SQVFR_MULTI_VIEW_NVIDIA;
            case games::QvfrMultiView::software: return SQVFR_MULTI_VIEW_SOFTWARE;
            case games::QvfrMultiView::fallback: return SQVFR_MULTI_VIEW_FALLBACK;
            case games::QvfrMultiView::eyesOnly: return SQVFR_MULTI_VIEW_EYES_ONLY;
            default: return SQVFR_MULTI_VIEW_NONE;
        }
    }

    void early_start(const wchar_t* ini) override { a_.early_start(ini); }
    void instance_created(const wchar_t* ini, const wchar_t* mode) override { a_.instance_created(ini, mode); }
    void session_created(bool probed) override { a_.session_created(probed); }
    void d3d11_session(void* device) override { a_.d3d11_session(static_cast<ID3D11Device*>(device)); }
    int32_t observes_d3d11() override { return to_c(a_.observes_d3d11()); }
    int32_t wants_gaze() override { return to_c(a_.wants_gaze()); }
    int32_t shows_overlay() override { return to_c(a_.shows_overlay()); }
    void live_view(const SqvfrLiveView& v) override { a_.live_view(from_c(v)); }
    void qvfr_set_look(double feather, double radius, bool border, const float (&color)[4]) override {
        a_.qvfr_set_look(feather, radius, border, color);
    }
    void session_running(bool running) override { a_.session_running(running); }
    void session_destroyed() override { a_.session_destroyed(); }
    void frame_end() override { a_.frame_end(); }
    void swapchain_acquired(uint64_t chain, uint32_t index, void* enumerate) override {
        a_.swapchain_acquired(reinterpret_cast<XrSwapchain>(chain), index,
                              reinterpret_cast<PFN_xrEnumerateSwapchainImages>(enumerate));
    }
    void swapchain_releasing(uint64_t chain) override { a_.swapchain_releasing(reinterpret_cast<XrSwapchain>(chain)); }
    void swapchain_destroyed(uint64_t chain) override { a_.swapchain_destroyed(reinterpret_cast<XrSwapchain>(chain)); }
    const void* adjust_frame_end(const void* info, void* enumerate) override {
        return a_.adjust_frame_end(static_cast<const XrFrameEndInfo*>(info),
                                   reinterpret_cast<PFN_xrEnumerateSwapchainImages>(enumerate));
    }
    const SqvfrFocusImages* focus_images() override {
        if (!images_) {
            simqvfr::FocusImages* own = a_.focus_images();
            if (!own)
                return nullptr;
            images_ = std::make_unique<FocusImagesMod>(*own);
            imagesTable_ = sqvfr::focus_images_table(*images_);
        }
        return &imagesTable_;
    }

    // The focus views in the adapter's own textures (ACC's API path), through SqvfrMod's public entries; the core still
    // reads the "sqvfr.focus_views" extension below from a table too short for them.
    int32_t qvfr_focus_own_targets() override { return to_c(a_.qvfr_focus_own_targets()); }
    double qvfr_offer_scale(const SqvfrLayout& l) override { return a_.qvfr_offer_scale(from_c(l)); }
    int32_t qvfr_focus_dlss() override { return to_c(a_.qvfr_focus_dlss()); }
    void* qvfr_views_atlas_rects(void* const (&eyes)[2], const int32_t (&rects)[2][4], float (&uv)[4][4]) override {
        ID3D11Texture2D* const e[2] = {static_cast<ID3D11Texture2D*>(eyes[0]), static_cast<ID3D11Texture2D*>(eyes[1])};
        XrRect2Di r[2] = {};
        for (int i = 0; i < 2; ++i)
            r[i] = {{rects[i][0], rects[i][1]}, {rects[i][2], rects[i][3]}};
        return a_.qvfr_views_atlas_rects(e, r, uv);
    }
    int32_t defer_swapchain_destroy() override { return to_c(a_.defer_swapchain_destroy()); }

    // Sim-QVFR's frame generation: the adapter's caps and views, its D3D11 views passed as they are (one device).
    SqvfrFramegenCaps framegen_caps() override {
        const games::FramegenCaps caps = a_.framegen_caps();
        SqvfrFramegenCaps c = sqvfr::sized<SqvfrFramegenCaps>();
        c.vectors = to_c(caps.vectors);
        c.depth = to_c(caps.depth);
        c.uiMask = to_c(caps.uiMask);
        c.focusVectors = to_c(caps.focusVectors);
        return c;
    }
    bool framegen_view(int32_t view, SqvfrFramegenView& out) override {
        games::FramegenView v;
        if (!a_.framegen_view(view, v))
            return false;
        // A D3D12 game's textures (FramegenView::motion12 / depth12) cross as `api` 1 with their resting states.
        out.api = v.motion12 ? 1 : 0;
        out.motion = v.motion12 ? static_cast<void*>(v.motion12) : static_cast<void*>(v.motion);
        out.depth = v.motion12 ? static_cast<void*>(v.depth12) : static_cast<void*>(v.depth);
        out.motionState = v.motionState;
        out.depthState = v.depthState;
        out.width = v.width;
        out.height = v.height;
        out.viewWidth = v.viewWidth;
        out.viewHeight = v.viewHeight;
        out.depthTerms[0] = v.depthTerms[0];
        out.depthTerms[1] = v.depthTerms[1];
        out.fresh = to_c(v.fresh);
        out.headRemoved = to_c(v.headRemoved);
        out.jitter[0] = v.jitter[0];
        out.jitter[1] = v.jitter[1];
        // The reactive mask (the table's thunk copies only as much as the core's struct holds: write_sized).
        out.reactive = v.motion12 ? static_cast<void*>(v.reactive12) : static_cast<void*>(v.reactive);
        out.reactiveState = v.reactiveState;
        out.glassOpaque = v.motion12 ? static_cast<void*>(v.glassOpaque12) : static_cast<void*>(v.glassOpaque);
        out.glassComposed = v.motion12 ? static_cast<void*>(v.glassComposed12) : static_cast<void*>(v.glassComposed);
        out.glassState = v.glassState;
        out.reactiveBits = v.reactiveBits;
        out.frameTimeMs = v.frameTimeMs;
        return true;
    }
    void* qvfr_ui_mask() override { return a_.qvfr_ui_mask(); }
    void qvfr_set_fixation_aim(const float (&tan)[2], bool valid) override { a_.qvfr_set_fixation_aim(tan, valid); }

    // The adapter's one-game features (mod_ext.h), each a table the core asks for by name. Every adapter has them all:
    // GameAdapter's defaults answer for a game that hasn't the feature, as they did when it was built in.
    const void* extension(const char* name, uint32_t version) override {
        const auto is = [&](const char* n, uint32_t v) { return std::strcmp(name, n) == 0 && version == v; };
        if (is(SQVFR_MOD_EXT_ROAD_FOCUS, SQVFR_MOD_EXT_ROAD_FOCUS_VERSION))
            return &roadFocus_;
        if (is(SQVFR_MOD_EXT_OBJECT_DETAIL, SQVFR_MOD_EXT_OBJECT_DETAIL_VERSION))
            return &objectDetail_;
        if (is(SQVFR_MOD_EXT_CAR_LIGHTING, SQVFR_MOD_EXT_CAR_LIGHTING_VERSION))
            return &carLighting_;
        if (is(SQVFR_MOD_EXT_COPIES_LAYOUT, SQVFR_MOD_EXT_COPIES_LAYOUT_VERSION))
            return &copiesLayout_;
        if (is(SQVFR_MOD_EXT_GAME_IMAGE, SQVFR_MOD_EXT_GAME_IMAGE_VERSION))
            return &gameImage_;
        if (is(SQVFR_MOD_EXT_DLSS_NR, SQVFR_MOD_EXT_DLSS_NR_VERSION))
            return &dlssNr_;
        if (is(SQVFR_MOD_EXT_UPSCALER, SQVFR_MOD_EXT_UPSCALER_VERSION))
            return &upscaler_;
        if (is(SQVFR_MOD_EXT_ADAPTER_QVFR, SQVFR_MOD_EXT_ADAPTER_QVFR_VERSION))
            return &adapterQvfr_;
        if (is(SQVFR_MOD_EXT_FOCUS_VIEWS, SQVFR_MOD_EXT_FOCUS_VIEWS_VERSION))
            return &focusViews_;
        if (is(SQVFR_MOD_EXT_DLSS_CHAIN, SQVFR_MOD_EXT_DLSS_CHAIN_VERSION))
            return &dlssChain_;
        return nullptr;
    }

private:
    static games::GameAdapter& game(void* self) { return static_cast<AdapterMod*>(self)->a_; }

    void make_extensions() {
        roadFocus_ = sqvfr::sized<SqvfrModExtRoadFocus>();
        roadFocus_.self = this;
        roadFocus_.set = [](void* s, int32_t on, int32_t w, int32_t h, int32_t spread, int32_t blend, int32_t show) {
            game(s).qvfr_set_focus_corridor(on != 0, w, h, spread, blend, show != 0);
        };
        objectDetail_ = sqvfr::sized<SqvfrModExtObjectDetail>();
        objectDetail_.self = this;
        objectDetail_.set = [](void* s, int32_t percent) { game(s).qvfr_set_object_detail(percent); };
        carLighting_ = sqvfr::sized<SqvfrModExtCarLighting>();
        carLighting_.self = this;
        carLighting_.costs = [](void* s, double* gpu, double* cpu) {
            double g = 0, c = 0;
            const bool ok = game(s).qvfr_car_light_costs(g, c);
            if (gpu)
                *gpu = g;
            if (cpu)
                *cpu = c;
            return to_c(ok);
        };
        copiesLayout_ = sqvfr::sized<SqvfrModExtCopiesLayout>();
        copiesLayout_.self = this;
        copiesLayout_.copies_layout = [](void* s, const wchar_t* ini) { return to_c(game(s).qvfr_copies_layout(ini)); };
        gameImage_ = sqvfr::sized<SqvfrModExtGameImage>();
        gameImage_.self = this;
        gameImage_.wants = [](void* s) { return to_c(game(s).qvfr_wants_game_image()); };
        gameImage_.image = [](void* s, void* image, const int32_t rects[4][4]) {
            int r[4][4];
            for (int v = 0; v < 4; ++v)
                for (int i = 0; i < 4; ++i)
                    r[v][i] = rects[v][i];
            game(s).qvfr_game_image(static_cast<ID3D11Texture2D*>(image), r);
        };
        dlssNr_ = sqvfr::sized<SqvfrModExtDlssNr>();
        dlssNr_.self = this;
        dlssNr_.set = [](void* s, const SqvfrNrSettings* n) {
            if (n)
                game(s).qvfr_set_nr(from_c(sqvfr::read_sized(n)));
        };
        upscaler_ = sqvfr::sized<SqvfrModExtUpscaler>();
        upscaler_.self = this;
        upscaler_.badge = [](void* s, const wchar_t** badge, uint64_t* evaluations) {
            const wchar_t* b = nullptr;
            unsigned long long n = 0;
            const bool ok = game(s).qvfr_upscaler(b, n);
            if (badge)
                *badge = ok ? b : nullptr;
            if (evaluations)
                *evaluations = ok ? n : 0;
            return to_c(ok);
        };
        focusViews_ = sqvfr::sized<SqvfrModExtFocusViews>();
        focusViews_.self = this;
        focusViews_.focus_dlss = [](void* s) { return to_c(game(s).qvfr_focus_dlss()); };
        focusViews_.focus_own_targets = [](void* s) { return to_c(game(s).qvfr_focus_own_targets()); };
        focusViews_.defer_swapchain_destroy = [](void* s) { return to_c(game(s).defer_swapchain_destroy()); };
        focusViews_.offer_scale = [](void* s, const SqvfrLayout* l) {
            return l ? game(s).qvfr_offer_scale(from_c(sqvfr::read_sized(l))) : 1.0;
        };
        focusViews_.configure = [](void* s, const wchar_t* ini) { game(s).configure(ini); };
        focusViews_.views_atlas_rects = [](void* s, void* const eyes[2], const int32_t rects[2][4], float uv[4][4]) -> void* {
            ID3D11Texture2D* const e[2] = {static_cast<ID3D11Texture2D*>(eyes[0]), static_cast<ID3D11Texture2D*>(eyes[1])};
            XrRect2Di r[2] = {};
            for (int i = 0; i < 2; ++i)
                r[i] = {{rects[i][0], rects[i][1]}, {rects[i][2], rects[i][3]}};
            return game(s).qvfr_views_atlas_rects(e, r, *reinterpret_cast<float(*)[4][4]>(uv));
        };
        dlssChain_ = sqvfr::sized<SqvfrModExtDlssChain>();
        dlssChain_.self = this;
        dlssChain_.views_located = [](void* s, const void* info, void* views, uint32_t count) {
            game(s).views_located(static_cast<const XrViewLocateInfo*>(info), static_cast<XrView*>(views), count);
        };
        dlssChain_.reference_space_created = [](void* s, uint64_t space, int32_t type) {
            game(s).reference_space_created(reinterpret_cast<XrSpace>(space), static_cast<XrReferenceSpaceType>(type));
        };
        dlssChain_.dlss_waiting = [](void* s) { return game(s).qvfr_dlss_waiting(); };
        adapterQvfr_ = sqvfr::sized<SqvfrModExtAdapterQvfr>();
        adapterQvfr_.self = this;
        adapterQvfr_.adapter_qvfr = [](void* s) { return to_c(game(s).adapter_qvfr()); };
        adapterQvfr_.set_regulator = [](void* s, const SqvfrRegulatorSettings* in, double density) {
            if (!in)
                return;
            const SqvfrRegulatorSettings c = sqvfr::read_sized(in);
            GpuRegulatorSettings r;
            r.focus = c.focus != 0;
            r.periphery = c.periphery != 0;
            r.decreaseAbove = c.decreaseAbove;
            r.increaseBelow = c.increaseBelow;
            r.lowerFrames = c.lowerFrames;
            r.raiseFrames = c.raiseFrames;
            // Appended field: an older host's struct ends before it, which means on (the setting's default).
            r.requireGpuBusy = in->size < offsetof(SqvfrRegulatorSettings, requireGpuBusy) + sizeof(int32_t) ||
                               c.requireGpuBusy != 0;
            game(s).qvfr_set_regulator(r, density);
        };
        adapterQvfr_.set_density = [](void* s, double periphery, double width, double height) {
            game(s).qvfr_set_density(periphery, width, height);
        };
        adapterQvfr_.set_focus_look = [](void* s, double feather, double radius, int32_t outline, const float color[4],
                                         double offset) {
            static const float none[4] = {0, 0, 0, 0};
            game(s).qvfr_set_focus_look(feather, radius, outline != 0,
                                        *reinterpret_cast<const float(*)[4]>(color ? color : none), offset);
        };
        adapterQvfr_.set_sharpness = [](void* s, double sharpness) { game(s).qvfr_set_sharpness(sharpness); };
        adapterQvfr_.regulator_status = [](void* s, SqvfrRegulatorStatus* out) {
            const games::QvfrRegulatorStatus r = game(s).qvfr_regulator_status();
            SqvfrRegulatorStatus c = sqvfr::sized<SqvfrRegulatorStatus>();
            c.active = to_c(r.active);
            c.periphery = to_c(r.periphery);
            c.focus = to_c(r.focus);
            c.peripheryPercent = r.peripheryPercent;
            c.densityPercent = r.densityPercent;
            c.cutPeriphery = r.cutPeriphery;
            c.cutDensity = r.cutDensity;
            c.gpuMs = r.gpuMs;  // appended: write_sized stops at an older host's size
            sqvfr::write_sized(out, c);
            return int32_t{1};
        };
    }

    static constexpr uint32_t kViewsMax = 16;
    games::GameAdapter& a_;
    SqvfrModExtRoadFocus roadFocus_ = {};
    SqvfrModExtObjectDetail objectDetail_ = {};
    SqvfrModExtCarLighting carLighting_ = {};
    SqvfrModExtCopiesLayout copiesLayout_ = {};
    SqvfrModExtGameImage gameImage_ = {};
    SqvfrModExtDlssNr dlssNr_ = {};
    SqvfrModExtUpscaler upscaler_ = {};
    SqvfrModExtAdapterQvfr adapterQvfr_ = {};
    SqvfrModExtFocusViews focusViews_ = {};
    SqvfrModExtDlssChain dlssChain_ = {};
    std::unique_ptr<FocusImagesMod> images_;
    SqvfrFocusImages imagesTable_ = {};
};

}  // namespace simqvfr::mod_api
