// A game mod's C table (mod_api.h) as the layer's GameAdapter (src/games/adapter.h): every method converts its
// arguments to the ABI's plain structs, calls the mod's entry, and converts the answer back. An entry the mod's table
// doesn't reach (beyond its `size`, an older mod) or leaves null gets GameAdapter's default, as does a query answered
// below 0. The game's identity (GameInfo) is the core's: the table only has to name the same game.
#pragma once

#include <atomic>
#include <memory>
#include <string>

#include "../games/adapter.h"
#include "../log.h"
#include "mod_api.h"
#include "mod_ext.h"
#include "mod_guard.h"

namespace simqvfr::mod_api {

// Why the core refuses `mod` for `game` (null `game`: any), or empty when it takes it: no table, another ABI version, a
// table too short to hold its own header, or another game's.
std::string table_problem(const SqvfrMod* mod, const games::GameInfo* game);

class PluginAdapter final : public games::GameAdapter {
public:
    // Null, with the reason in `why`, when table_problem refuses the table.
    static std::unique_ptr<PluginAdapter> create(const games::GameInfo* game, const SqvfrMod* mod, std::string& why);
    // Calls `entry` with the core's host table (host_services.h) naming `game`, then create. The adapter keeps that
    // table for the mod (a refused mod's is kept too: it may hold on to it). `firstParty`: one of Sim-QVFR's own mods
    // (built in, or a file the trust check took for the package's): its table gets the first-party extensions.
    static std::unique_ptr<PluginAdapter> load(const games::GameInfo* game, SqvfrModEntry entry, std::string& why,
                                               const std::string& modId = {}, bool firstParty = false);

    // The host table's callbacks stop naming its guard (mod_guard.h current_guard) once it is gone.
    ~PluginAdapter() override;

    const games::GameInfo* info() const override { return game_; }
    bool has_qvfr() const override;
    void views_offered(uint32_t width, uint32_t height) override;
    bool own_qvfr(const wchar_t* ini) const override;
    bool qvfr_composable() const override;
    bool qvfr_compose_d3d11() const override;
    bool qvfr_eye_columns() const override;
    bool qvfr_one_view_size() const override;
    bool qvfr_separate_views() const override;
    bool qvfr_eye_extent(unsigned (&width)[2], unsigned (&height)[2]) override;
    ID3D11Texture2D* qvfr_views_atlas(ID3D11Texture2D* const (&eyes)[2], float (&uv)[4][4]) override;
    bool attaches_action_sets() const override;
    unsigned hang_watch_s() const override;

    bool qvfr_start(const games::QvfrStart& start) override;
    void qvfr_set_gaze(const float (&tan)[2][2], const bool (&valid)[2], bool gazeSample) override;
    void qvfr_set_live_layout(const Views4Layout& live) override;
    bool qvfr_live_resolution() const override;
    bool qvfr_periphery_next_start() const override;
    bool framegen_paced_d3d12() const override;
    void qvfr_set_live(double focusFraction, double focusFractionY, double cullScale, bool gaze) override;
    void qvfr_set_focus_mask(bool on, const FocusArea& area, int marginTexels) override;
    void qvfr_set_focus_visible(const float (&visible)[4]) override;
    void qvfr_set_focus_corridor(bool on, int widthM, int heightDm, int spreadDeg, int blendDm, bool show) override;
    void qvfr_set_object_detail(int percent) override;
    void qvfr_set_dlss(const DlssSettings& settings) override;
    void qvfr_set_nr(const NrSettings& settings) override;
    bool qvfr_dlss_held() override;
    void qvfr_target_sizes(int (&render)[2], int (&output)[2]) override;
    bool qvfr_take_frame(Views4Frame& frame) override;
    bool qvfr_latest_frame(Views4Frame& frame) override;
    bool qvfr_copies_layout(const wchar_t* ini) const override;
    double qvfr_fixation_m() const override;
    void qvfr_set_fixation_aim(const float (&tan)[2], bool valid) override;
    bool qvfr_wants_game_image() const override;
    void qvfr_game_image(ID3D11Texture2D* image, const int (&rects)[4][4]) override;
    void qvfr_note_views(const XrView* views, uint32_t count) override;
    void qvfr_jitter_views(XrView* views, uint32_t count) override;
    void visibility_mask_taken(uint32_t viewIndex) override;
    void qvfr_frame_end() override;
    games::QvfrMultiView qvfr_multi_view() const override;
    bool qvfr_car_light_costs(double& gpuMs, double& cpuMs) const override;
    bool qvfr_upscaler(const wchar_t*& badge, unsigned long long& evaluations) const override;
    bool adapter_qvfr() const override;
    void qvfr_set_regulator(const GpuRegulatorSettings& settings, double density) override;
    void qvfr_set_density(double peripheryScale, double focusWidth, double focusHeight) override;
    void qvfr_set_focus_look(double feather, double cornerRadius, bool outline, const float (&outlineColor)[4],
                             double offsetDegrees) override;
    void qvfr_set_sharpness(double sharpness) override;
    games::QvfrRegulatorStatus qvfr_regulator_status() const override;
    void views_located(const XrViewLocateInfo* info, XrView* views, uint32_t count) override;
    void reference_space_created(XrSpace space, XrReferenceSpaceType type) override;
    const wchar_t* qvfr_dlss_waiting() const override;
    void configure(const wchar_t* ini) override;
    ID3D11Texture2D* qvfr_views_atlas_rects(ID3D11Texture2D* const (&eyes)[2], const XrRect2Di (&rects)[2],
                                            float (&uv)[4][4]) override;
    bool qvfr_focus_dlss() const override;
    bool qvfr_focus_own_targets() const override;
    bool defer_swapchain_destroy() const override;
    double qvfr_offer_scale(const Views4Layout& layout) const override;
    games::FramegenCaps framegen_caps() const override;
    bool framegen_view(int view, games::FramegenView& out) override;
    // The mod's own frame generation caps (framegen_caps adds the D3D12 multi-view service's where they report none).
    games::FramegenCaps mod_framegen_caps() const;
    ID3D11Texture2D* qvfr_ui_mask() override;

    void early_start(const wchar_t* ini) override;
    void instance_created(const wchar_t* ini, const wchar_t* mode) override;
    void session_created(bool probed) override;
    void d3d11_session(ID3D11Device* device) override;
    bool observes_d3d11() const override;
    bool wants_gaze() const override;
    bool shows_overlay() const override;
    void live_view(const LiveView& view) override;
    void qvfr_set_look(double feather, double cornerRadius, bool border, const float (&color)[4]) override;
    void session_running(bool running) override;
    void session_destroyed() override;
    void frame_end() override;
    void swapchain_acquired(XrSwapchain chain, uint32_t index, PFN_xrEnumerateSwapchainImages enumerate) override;
    void swapchain_releasing(XrSwapchain chain) override;
    void swapchain_destroyed(XrSwapchain chain) override;
    const XrFrameEndInfo* adjust_frame_end(const XrFrameEndInfo* info, PFN_xrEnumerateSwapchainImages enumerate) override;

    FocusImages* focus_images() override;

    const SqvfrMod& table() const { return *mod_; }
    // Its fail-soft state (mod_guard.h): off once one of its entries faulted.
    const ModGuard& guard() const { return *guard_; }
    // Turns the mod off for the rest of the session, as a fault would (its entries answer as if null, its callbacks are
    // skipped), for `why` (the anti-cheat came up after it loaded). Its own hooks into the game, if any, aren't undone.
    void turn_off(const char* why) {
        if (!guard_->off.exchange(true))
            logf("mod: %s off for the rest of this session: %s", guard_->id.c_str(), why ? why : "");
    }

private:
    PluginAdapter(const games::GameInfo* game, const SqvfrMod* mod)
        : game_(game), mod_(mod), guard_(std::make_unique<ModGuard>()) {
        guard_->id = game && game->id ? game->id : "?";
    }
    // The mod's one-game features (mod_ext.h), asked for once by name; null: the mod has none (GameAdapter's default).
    void find_extensions();
    template <class T> const T* find(const char* name, uint32_t version);
    // Entry `field` of extension table `t` (named `name` in the log), guarded; false where `t` is null or too short.
    template <class T, class Fn> GuardedEntry<Fn> ext(const T* t, Fn T::* field, const char* name) const;
    // The mod's entry `field` (named `name` in the log), guarded; false when its table is too short for it, it left it
    // null, or a fault turned the mod off.
    template <class Fn> GuardedEntry<Fn> entry(Fn SqvfrMod::* field, const char* name) const;

    const games::GameInfo* game_;
    const SqvfrMod* mod_;
    std::unique_ptr<SqvfrHost> host_;  // the table `load` passed to the mod
    std::unique_ptr<ModGuard> guard_;   // fail-soft (mod_guard.h)
    std::unique_ptr<FocusImages> images_;  // the mod's focus_images table as the core's FocusImages (first asked)
    bool imagesAsked_ = false;
    const SqvfrModExtRoadFocus* roadFocus_ = nullptr;
    const SqvfrModExtObjectDetail* objectDetail_ = nullptr;
    const SqvfrModExtCarLighting* carLighting_ = nullptr;
    const SqvfrModExtCopiesLayout* copiesLayout_ = nullptr;
    const SqvfrModExtGameImage* gameImage_ = nullptr;
    const SqvfrModExtDlssNr* dlssNr_ = nullptr;
    const SqvfrModExtUpscaler* upscaler_ = nullptr;
    const SqvfrModExtAdapterQvfr* adapterQvfr_ = nullptr;
    const SqvfrModExtFocusViews* focusViews_ = nullptr;
    const SqvfrModExtDlssChain* dlssChain_ = nullptr;
    mutable std::atomic<bool> providerSaid_{false};  // (the multi-view service's frame generation answer, said once)
};

}  // namespace simqvfr::mod_api
