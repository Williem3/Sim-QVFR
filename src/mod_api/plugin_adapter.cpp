#include "plugin_adapter.h"

#include <cstddef>
#include <cstring>

#include "convert.h"
#include "../engine/d3d12_multiview.h"
#include "../quad/regulator_settings.h"
#include "host_services.h"

namespace simqvfr::mod_api {

namespace {

// The header every table has, whatever its version: size, abi, self, gameId.
constexpr std::size_t kHeaderSize = offsetof(SqvfrMod, gameId) + sizeof(const char*);

bool answer(int32_t a, bool fallback) { return a < 0 ? fallback : a != 0; }

// The D3D12 multi-view service's frame generation inputs (its mod's start framegen=1) as the core's FramegenView.
bool multiview_framegen_view(int view, games::FramegenView& out) {
    mv12::FramegenView v;
    if (!mv12::framegen_view(view, v)) return false;
    out.motion12 = v.motion;
    out.depth12 = v.depth;
    out.reactive12 = v.reactive;
    out.motionState = out.depthState = out.reactiveState =
        static_cast<int>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    out.width = out.viewWidth = v.width;
    out.height = out.viewHeight = v.height;
    out.depthTerms[0] = v.depthTerms[0];
    out.depthTerms[1] = v.depthTerms[1];
    out.fresh = v.fresh;
    out.headRemoved = false;
    out.jitter[0] = v.jitter[0];
    out.jitter[1] = v.jitter[1];
    out.reactiveBits = v.reactive ? v.reactiveBits : 0;
    out.frameTimeMs = v.frameTimeMs;
    return true;
}

}  // namespace

std::string table_problem(const SqvfrMod* mod, const games::GameInfo* game) {
    if (!mod)
        return "the mod returned no table";
    if (mod->size < kHeaderSize)
        return "the mod's table is too short (" + std::to_string(mod->size) + " bytes)";
    if (mod->abi != SQVFR_ABI_VERSION)
        return "the mod is built for ABI " + std::to_string(mod->abi) + ", this Sim-QVFR has ABI " +
               std::to_string(SQVFR_ABI_VERSION);
    if (game && (!mod->gameId || _stricmp(mod->gameId, game->id) != 0))
        return std::string("the mod is for game \"") + (mod->gameId ? mod->gameId : "") + "\", not \"" + game->id +
               "\"";
    return {};
}

std::unique_ptr<PluginAdapter> PluginAdapter::create(const games::GameInfo* game, const SqvfrMod* mod,
                                                     std::string& why) {
    why = table_problem(mod, game);
    if (!why.empty())
        return nullptr;
    std::unique_ptr<PluginAdapter> adapter(new PluginAdapter(game, mod));
    adapter->find_extensions();
    return adapter;
}

std::unique_ptr<PluginAdapter> PluginAdapter::load(const games::GameInfo* game, SqvfrModEntry entry,
                                                   std::string& why, const std::string& modId, bool firstParty) {
    if (!entry) {
        why = "the mod has no entry point";
        return nullptr;
    }
    auto host = std::make_unique<SqvfrHost>(host_table());
    host->gameId = game ? game->id : "";
    // Its own copy of the id, for the process (the table is, a refused mod's too).
    host->modId = modId.empty() ? "" : (new std::string(modId))->c_str();
    if (firstParty)
        mark_first_party(host.get());
    // The entry point is the first of the mod's code the core calls: guarded like the rest (mod_guard.h).
    auto guard = std::make_unique<ModGuard>();
    guard->id = !modId.empty() ? modId : std::string(game ? game->id : "?");
    const SqvfrMod* table = guarded(*guard, SQVFR_MOD_ENTRY_NAME, entry, static_cast<const SqvfrHost*>(host.get()));
    if (guard->off.load()) {
        (void)host.release();  // a faulting mod may still hold it: kept for the process
        why = "the mod faulted in its entry point (" SQVFR_MOD_ENTRY_NAME ")";
        return nullptr;
    }
    why = table_problem(table, game);
    if (!why.empty()) {
        (void)host.release();  // a refused mod may still hold it: kept for the process
        return nullptr;
    }
    std::unique_ptr<PluginAdapter> adapter(new PluginAdapter(game, table));
    adapter->host_ = std::move(host);
    adapter->guard_ = std::move(guard);
    adapter->find_extensions();  // under the mod's own guard
    set_current_guard(adapter->guard_.get());
    return adapter;
}

PluginAdapter::~PluginAdapter() { clear_current_guard(guard_.get()); }

template <class Fn> GuardedEntry<Fn> PluginAdapter::entry(Fn SqvfrMod::* field, const char* name) const {
    // The entry's offset in the table, from the member pointer (tables are standard layout).
    const auto offset =
        static_cast<std::size_t>(reinterpret_cast<const char*>(&(mod_->*field)) - reinterpret_cast<const char*>(mod_));
    if (offset + sizeof(Fn) > mod_->size)
        return {nullptr, name, guard_.get()};
    return {mod_->*field, name, guard_.get()};
}

template <class T> const T* PluginAdapter::find(const char* name, uint32_t version) {
    auto fn = entry(&SqvfrMod::extension, "extension");
    const T* t = fn ? static_cast<const T*>(fn(mod_->self, name, version)) : nullptr;
    return t && t->size >= offsetof(T, self) + sizeof(void*) ? t : nullptr;
}

void PluginAdapter::find_extensions() {
    roadFocus_ = find<SqvfrModExtRoadFocus>(SQVFR_MOD_EXT_ROAD_FOCUS, SQVFR_MOD_EXT_ROAD_FOCUS_VERSION);
    objectDetail_ = find<SqvfrModExtObjectDetail>(SQVFR_MOD_EXT_OBJECT_DETAIL, SQVFR_MOD_EXT_OBJECT_DETAIL_VERSION);
    carLighting_ = find<SqvfrModExtCarLighting>(SQVFR_MOD_EXT_CAR_LIGHTING, SQVFR_MOD_EXT_CAR_LIGHTING_VERSION);
    copiesLayout_ = find<SqvfrModExtCopiesLayout>(SQVFR_MOD_EXT_COPIES_LAYOUT, SQVFR_MOD_EXT_COPIES_LAYOUT_VERSION);
    gameImage_ = find<SqvfrModExtGameImage>(SQVFR_MOD_EXT_GAME_IMAGE, SQVFR_MOD_EXT_GAME_IMAGE_VERSION);
    dlssNr_ = find<SqvfrModExtDlssNr>(SQVFR_MOD_EXT_DLSS_NR, SQVFR_MOD_EXT_DLSS_NR_VERSION);
    upscaler_ = find<SqvfrModExtUpscaler>(SQVFR_MOD_EXT_UPSCALER, SQVFR_MOD_EXT_UPSCALER_VERSION);
    adapterQvfr_ = find<SqvfrModExtAdapterQvfr>(SQVFR_MOD_EXT_ADAPTER_QVFR, SQVFR_MOD_EXT_ADAPTER_QVFR_VERSION);
    focusViews_ = find<SqvfrModExtFocusViews>(SQVFR_MOD_EXT_FOCUS_VIEWS, SQVFR_MOD_EXT_FOCUS_VIEWS_VERSION);
    dlssChain_ = find<SqvfrModExtDlssChain>(SQVFR_MOD_EXT_DLSS_CHAIN, SQVFR_MOD_EXT_DLSS_CHAIN_VERSION);
}

template <class T, class Fn> GuardedEntry<Fn> PluginAdapter::ext(const T* t, Fn T::* field, const char* name) const {
    if (!t)
        return {nullptr, name, guard_.get()};
    const auto offset =
        static_cast<std::size_t>(reinterpret_cast<const char*>(&(t->*field)) - reinterpret_cast<const char*>(t));
    return {offset + sizeof(Fn) <= t->size ? t->*field : nullptr, name, guard_.get()};
}

// ---- Queries: below 0 (or no entry) is GameAdapter's own answer ----

#define SQVFR_QUERY(method, field)                                                       \
    bool PluginAdapter::method() const {                                                 \
        auto fn = entry(&SqvfrMod::field, #field);                                               \
        return fn ? answer(fn(mod_->self), GameAdapter::method()) : GameAdapter::method(); \
    }

SQVFR_QUERY(has_qvfr, has_qvfr)
SQVFR_QUERY(qvfr_composable, qvfr_composable)
SQVFR_QUERY(qvfr_compose_d3d11, qvfr_compose_d3d11)
SQVFR_QUERY(qvfr_eye_columns, qvfr_eye_columns)
SQVFR_QUERY(qvfr_one_view_size, qvfr_one_view_size)
SQVFR_QUERY(qvfr_separate_views, qvfr_separate_views)
SQVFR_QUERY(attaches_action_sets, attaches_action_sets)
SQVFR_QUERY(qvfr_live_resolution, qvfr_live_resolution)
SQVFR_QUERY(qvfr_periphery_next_start, qvfr_periphery_next_start)  // (appended 2026-12-08: an older table has none)
SQVFR_QUERY(framegen_paced_d3d12, framegen_paced_d3d12)            // (appended 2026-12-29: an older table has none)
SQVFR_QUERY(observes_d3d11, observes_d3d11)
SQVFR_QUERY(wants_gaze, wants_gaze)
SQVFR_QUERY(shows_overlay, shows_overlay)

#undef SQVFR_QUERY

bool PluginAdapter::own_qvfr(const wchar_t* ini) const {
    auto fn = entry(&SqvfrMod::own_qvfr, "own_qvfr");
    return fn ? answer(fn(mod_->self, ini), GameAdapter::own_qvfr(ini)) : GameAdapter::own_qvfr(ini);
}

bool PluginAdapter::qvfr_copies_layout(const wchar_t* ini) const {
    auto fn = ext(copiesLayout_, &SqvfrModExtCopiesLayout::copies_layout, "copies_layout.copies_layout");
    return fn ? answer(fn(copiesLayout_->self, ini), GameAdapter::qvfr_copies_layout(ini))
              : GameAdapter::qvfr_copies_layout(ini);
}

bool PluginAdapter::qvfr_wants_game_image() const {
    auto fn = ext(gameImage_, &SqvfrModExtGameImage::wants, "game_image.wants");
    return fn ? answer(fn(gameImage_->self), GameAdapter::qvfr_wants_game_image()) : GameAdapter::qvfr_wants_game_image();
}

unsigned PluginAdapter::hang_watch_s() const {
    auto fn = entry(&SqvfrMod::hang_watch_s, "hang_watch_s");
    const unsigned s = fn ? fn(mod_->self) : 0;
    return s ? s : GameAdapter::hang_watch_s();
}

// ---- Everything else ----

void PluginAdapter::views_offered(uint32_t width, uint32_t height) {
    if (auto fn = entry(&SqvfrMod::views_offered, "views_offered"))
        fn(mod_->self, width, height);
}

bool PluginAdapter::qvfr_eye_extent(unsigned (&width)[2], unsigned (&height)[2]) {
    auto fn = entry(&SqvfrMod::qvfr_eye_extent, "qvfr_eye_extent");
    if (!fn)
        return false;
    uint32_t w[2] = {width[0], width[1]}, h[2] = {height[0], height[1]};
    const bool ok = fn(mod_->self, w, h) != 0;
    for (int e = 0; e < 2; ++e) {
        width[e] = w[e];
        height[e] = h[e];
    }
    return ok;
}

ID3D11Texture2D* PluginAdapter::qvfr_views_atlas(ID3D11Texture2D* const (&eyes)[2], float (&uv)[4][4]) {
    auto fn = entry(&SqvfrMod::qvfr_views_atlas, "qvfr_views_atlas");
    if (!fn)
        return nullptr;
    void* const e[2] = {eyes[0], eyes[1]};
    return static_cast<ID3D11Texture2D*>(fn(mod_->self, e, uv));
}

bool PluginAdapter::qvfr_start(const games::QvfrStart& start) {
    auto fn = entry(&SqvfrMod::qvfr_start, "qvfr_start");
    if (!fn)
        return false;  // no QVFR: the game runs as it is
    note_view_layout(start.layout, qvfr_eye_columns());  // before the mod's start, which may ask for its rects
    const SqvfrLayout layout = to_c(start.layout);
    const SqvfrQvfrStart c = to_c(start, &layout);
    return fn(mod_->self, &c) != 0;
}

void PluginAdapter::qvfr_set_gaze(const float (&tan)[2][2], const bool (&valid)[2], bool gazeSample) {
    if (auto fn = entry(&SqvfrMod::qvfr_set_gaze, "qvfr_set_gaze")) {
        const int32_t v[2] = {to_c(valid[0]), to_c(valid[1])};
        fn(mod_->self, tan, v, to_c(gazeSample));
    }
}

void PluginAdapter::qvfr_set_live_layout(const Views4Layout& live) {
    note_view_layout(live, qvfr_eye_columns());
    if (auto fn = entry(&SqvfrMod::qvfr_set_live_layout, "qvfr_set_live_layout")) {
        const SqvfrLayout c = to_c(live);
        fn(mod_->self, &c);
    }
}

void PluginAdapter::qvfr_set_live(double focusFraction, double focusFractionY, double cullScale, bool gaze) {
    if (auto fn = entry(&SqvfrMod::qvfr_set_live, "qvfr_set_live"))
        fn(mod_->self, focusFraction, focusFractionY, cullScale, to_c(gaze));
}

void PluginAdapter::qvfr_set_focus_mask(bool on, const FocusArea& area, int marginTexels) {
    if (auto fn = entry(&SqvfrMod::qvfr_set_focus_mask, "qvfr_set_focus_mask")) {
        const SqvfrFocusArea c = to_c(area);
        fn(mod_->self, to_c(on), &c, marginTexels);
    }
}

void PluginAdapter::qvfr_set_focus_visible(const float (&visible)[4]) {
    if (auto fn = entry(&SqvfrMod::qvfr_set_focus_visible, "qvfr_set_focus_visible"))
        fn(mod_->self, visible);
}

void PluginAdapter::qvfr_set_focus_corridor(bool on, int widthM, int heightDm, int spreadDeg, int blendDm, bool show) {
    if (auto fn = ext(roadFocus_, &SqvfrModExtRoadFocus::set, "road_focus.set"))
        fn(roadFocus_->self, to_c(on), widthM, heightDm, spreadDeg, blendDm, to_c(show));
}

void PluginAdapter::qvfr_set_object_detail(int percent) {
    if (auto fn = ext(objectDetail_, &SqvfrModExtObjectDetail::set, "object_detail.set"))
        fn(objectDetail_->self, percent);
}

void PluginAdapter::qvfr_set_dlss(const DlssSettings& settings) {
    if (auto fn = entry(&SqvfrMod::qvfr_set_dlss, "qvfr_set_dlss")) {
        const SqvfrDlssSettings c = to_c(settings);
        fn(mod_->self, &c);
    }
}

void PluginAdapter::qvfr_set_nr(const NrSettings& settings) {
    if (auto fn = ext(dlssNr_, &SqvfrModExtDlssNr::set, "dlss_nr.set")) {
        const SqvfrNrSettings c = to_c(settings);
        fn(dlssNr_->self, &c);
    }
}

bool PluginAdapter::qvfr_dlss_held() {
    auto fn = entry(&SqvfrMod::qvfr_dlss_held, "qvfr_dlss_held");
    return fn && fn(mod_->self) != 0;
}

void PluginAdapter::qvfr_target_sizes(int (&render)[2], int (&output)[2]) {
    int32_t r[2] = {}, o[2] = {};
    if (auto fn = entry(&SqvfrMod::qvfr_target_sizes, "qvfr_target_sizes"))
        fn(mod_->self, r, o);
    for (int i = 0; i < 2; ++i) {
        render[i] = r[i];
        output[i] = o[i];
    }
}

bool PluginAdapter::qvfr_take_frame(Views4Frame& frame) {
    auto fn = entry(&SqvfrMod::qvfr_take_frame, "qvfr_take_frame");
    SqvfrViews4Frame c = to_c(frame);
    if (!fn || fn(mod_->self, &c) == 0)
        return false;
    frame = from_c(c);
    return true;
}

bool PluginAdapter::qvfr_latest_frame(Views4Frame& frame) {
    auto fn = entry(&SqvfrMod::qvfr_latest_frame, "qvfr_latest_frame");
    SqvfrViews4Frame c = to_c(frame);
    if (!fn || fn(mod_->self, &c) == 0)
        return false;
    frame = from_c(c);
    return true;
}

double PluginAdapter::qvfr_fixation_m() const {
    auto fn = entry(&SqvfrMod::qvfr_fixation_m, "qvfr_fixation_m");
    return fn ? fn(mod_->self) : GameAdapter::qvfr_fixation_m();
}

// Appended to ABI 1: a table from before it never gets the aim (its mod reads at the box's centre).
void PluginAdapter::qvfr_set_fixation_aim(const float (&tan)[2], bool valid) {
    if (auto fn = entry(&SqvfrMod::qvfr_set_fixation_aim, "qvfr_set_fixation_aim"))
        fn(mod_->self, tan, to_c(valid));
}

void PluginAdapter::qvfr_game_image(ID3D11Texture2D* image, const int (&rects)[4][4]) {
    if (auto fn = ext(gameImage_, &SqvfrModExtGameImage::image, "game_image.image")) {
        int32_t r[4][4];
        for (int v = 0; v < 4; ++v)
            for (int i = 0; i < 4; ++i)
                r[v][i] = rects[v][i];
        fn(gameImage_->self, image, r);
    }
}

namespace {
constexpr uint32_t kViewsMax = 16;  // OpenXR's view configurations have 1, 2 or 4 views; anything more is cut
}

void PluginAdapter::qvfr_note_views(const XrView* views, uint32_t count) {
    auto fn = entry(&SqvfrMod::qvfr_note_views, "qvfr_note_views");
    if (!fn)
        return;
    SqvfrView c[kViewsMax];
    const uint32_t n = views ? (count < kViewsMax ? count : kViewsMax) : 0;
    for (uint32_t i = 0; i < n; ++i)
        c[i] = to_c(views[i]);
    fn(mod_->self, n ? c : nullptr, n);
}

void PluginAdapter::qvfr_jitter_views(XrView* views, uint32_t count) {
    auto fn = entry(&SqvfrMod::qvfr_jitter_views, "qvfr_jitter_views");
    if (!fn || !views)
        return;
    SqvfrView c[kViewsMax];
    const uint32_t n = count < kViewsMax ? count : kViewsMax;
    for (uint32_t i = 0; i < n; ++i)
        c[i] = to_c(views[i]);
    fn(mod_->self, c, n);
    for (uint32_t i = 0; i < n; ++i)
        from_c(c[i], views[i]);
}

void PluginAdapter::visibility_mask_taken(uint32_t viewIndex) {
    if (auto fn = entry(&SqvfrMod::visibility_mask_taken, "visibility_mask_taken"))
        fn(mod_->self, viewIndex);
}

void PluginAdapter::qvfr_frame_end() {
    if (auto fn = entry(&SqvfrMod::qvfr_frame_end, "qvfr_frame_end"))
        fn(mod_->self);
}

games::QvfrMultiView PluginAdapter::qvfr_multi_view() const {
    auto fn = entry(&SqvfrMod::qvfr_multi_view, "qvfr_multi_view");
    if (!fn)
        return GameAdapter::qvfr_multi_view();
    switch (fn(mod_->self)) {
        case SQVFR_MULTI_VIEW_NVIDIA: return games::QvfrMultiView::nvidia;
        case SQVFR_MULTI_VIEW_SOFTWARE: return games::QvfrMultiView::software;
        case SQVFR_MULTI_VIEW_FALLBACK: return games::QvfrMultiView::fallback;
        case SQVFR_MULTI_VIEW_EYES_ONLY: return games::QvfrMultiView::eyesOnly;
        default: return games::QvfrMultiView::none;
    }
}

bool PluginAdapter::qvfr_car_light_costs(double& gpuMs, double& cpuMs) const {
    auto fn = ext(carLighting_, &SqvfrModExtCarLighting::costs, "car_lighting.costs");
    if (!fn)
        return GameAdapter::qvfr_car_light_costs(gpuMs, cpuMs);
    return fn(carLighting_->self, &gpuMs, &cpuMs) != 0;
}

void PluginAdapter::views_located(const XrViewLocateInfo* info, XrView* views, uint32_t count) {
    if (auto fn = ext(dlssChain_, &SqvfrModExtDlssChain::views_located, "dlss_chain.views_located"))
        fn(dlssChain_->self, info, views, count);
}

void PluginAdapter::reference_space_created(XrSpace space, XrReferenceSpaceType type) {
    if (auto fn = ext(dlssChain_, &SqvfrModExtDlssChain::reference_space_created, "dlss_chain.reference_space_created"))
        fn(dlssChain_->self, reinterpret_cast<uint64_t>(space), static_cast<int32_t>(type));
}

const wchar_t* PluginAdapter::qvfr_dlss_waiting() const {
    auto fn = ext(dlssChain_, &SqvfrModExtDlssChain::dlss_waiting, "dlss_chain.dlss_waiting");
    return fn ? fn(dlssChain_->self) : GameAdapter::qvfr_dlss_waiting();
}

bool PluginAdapter::qvfr_upscaler(const wchar_t*& badge, unsigned long long& evaluations) const {
    auto fn = ext(upscaler_, &SqvfrModExtUpscaler::badge, "upscaler.badge");
    if (!fn)
        return GameAdapter::qvfr_upscaler(badge, evaluations);
    const wchar_t* b = nullptr;
    uint64_t n = 0;
    if (fn(upscaler_->self, &b, &n) == 0 || !b)
        return false;
    badge = b;
    evaluations = n;
    return true;
}

// The focus views in the mod's own textures: SqvfrMod's entries (appended ) where the mod's table reaches them,
// else the "sqvfr.focus_views" extension of first-party mods built before them, else GameAdapter's defaults.
// (without the rects form a mod's adapter that has only it, ACC's, answered nothing: no focus area)
ID3D11Texture2D* PluginAdapter::qvfr_views_atlas_rects(ID3D11Texture2D* const (&eyes)[2], const XrRect2Di (&rects)[2],
                                                       float (&uv)[4][4]) {
    void* const e[2] = {eyes[0], eyes[1]};
    const int32_t r[2][4] = {{rects[0].offset.x, rects[0].offset.y, rects[0].extent.width, rects[0].extent.height},
                             {rects[1].offset.x, rects[1].offset.y, rects[1].extent.width, rects[1].extent.height}};
    if (auto fn = entry(&SqvfrMod::qvfr_views_atlas_rects, "qvfr_views_atlas_rects"))
        return static_cast<ID3D11Texture2D*>(fn(mod_->self, e, r, uv));
    if (auto fn = ext(focusViews_, &SqvfrModExtFocusViews::views_atlas_rects, "focus_views.views_atlas_rects"))
        return static_cast<ID3D11Texture2D*>(fn(focusViews_->self, e, r, uv));
    return qvfr_views_atlas(eyes, uv);
}

// Sim-QVFR's frame generation (appended ): a table too short for these entries, or null ones, deliver
// nothing (GameAdapter's defaults: frame generation off in that game, FramegenBlock::NoVectors).
// A mod whose own caps report no vectors, with the D3D12 multi-view service's provider on (its start framegen=1): the
// service answers both (its line says so once). The mod's own answer always wins.
games::FramegenCaps PluginAdapter::framegen_caps() const {
    games::FramegenCaps caps = mod_framegen_caps();
    if (caps.vectors || !mv12::framegen_on()) return caps;
    const mv12::FramegenCaps m = mv12::framegen_caps();
    caps.vectors = m.vectors;
    caps.depth = m.depth;
    caps.focusVectors = m.focusVectors;
    if (!providerSaid_.exchange(true))
        log_line(
            "mod api: frame generation: the mod's own caps report no vectors: the D3D12 multi-view service's "
            "inputs answer (its start framegen=1)");
    return caps;
}

games::FramegenCaps PluginAdapter::mod_framegen_caps() const {
    games::FramegenCaps caps;
    auto fn = entry(&SqvfrMod::framegen_caps, "framegen_caps");
    if (!fn)
        return caps;
    SqvfrFramegenCaps c = {};
    c.size = sizeof(c);
    fn(mod_->self, &c);
    caps.vectors = c.vectors != 0;
    caps.depth = c.depth != 0;
    caps.uiMask = c.uiMask != 0;
    caps.focusVectors = c.focusVectors != 0;
    return caps;
}

bool PluginAdapter::framegen_view(int view, games::FramegenView& out) {
    out = {};
    if (mv12::framegen_on() && !mod_framegen_caps().vectors)  // (the provider's, as framegen_caps says)
        return multiview_framegen_view(view, out);
    auto fn = entry(&SqvfrMod::framegen_view, "framegen_view");
    if (!fn)
        return false;
    SqvfrFramegenView v = {};
    v.size = sizeof(v);
    if (fn(mod_->self, view, &v) == 0)
        return false;
    // A mod built before the D3D12 fields (or the reactive mask) leaves them as the core zeroed them: api 0, its views
    // D3D11, no reactive mask.
    if (v.api == 1) {
        out.motion12 = static_cast<ID3D12Resource*>(v.motion);
        out.depth12 = static_cast<ID3D12Resource*>(v.depth);
        out.motionState = v.motionState;
        out.depthState = v.depthState;
        out.reactive12 = static_cast<ID3D12Resource*>(v.reactive);
        out.reactiveState = v.reactiveState;
        out.glassOpaque12 = static_cast<ID3D12Resource*>(v.glassOpaque);
        out.glassComposed12 = static_cast<ID3D12Resource*>(v.glassComposed);
        out.glassState = v.glassState;
    } else {
        out.motion = static_cast<ID3D11ShaderResourceView*>(v.motion);
        out.depth = static_cast<ID3D11ShaderResourceView*>(v.depth);
        out.reactive = static_cast<ID3D11ShaderResourceView*>(v.reactive);
        out.glassOpaque = static_cast<ID3D11ShaderResourceView*>(v.glassOpaque);
        out.glassComposed = static_cast<ID3D11ShaderResourceView*>(v.glassComposed);
    }
    out.width = v.width;
    out.height = v.height;
    out.viewWidth = v.viewWidth;
    out.viewHeight = v.viewHeight;
    out.depthTerms[0] = v.depthTerms[0];
    out.depthTerms[1] = v.depthTerms[1];
    out.fresh = v.fresh != 0;
    out.headRemoved = v.headRemoved != 0;
    out.jitter[0] = v.jitter[0];
    out.jitter[1] = v.jitter[1];
    out.reactiveBits = v.reactiveBits;  // (a mod built before leaves it 0: none said)
    out.frameTimeMs = v.frameTimeMs;    // (a mod built before leaves it 0: core uses smoothed interval)
    return true;
}

ID3D11Texture2D* PluginAdapter::qvfr_ui_mask() {
    auto fn = entry(&SqvfrMod::qvfr_ui_mask, "qvfr_ui_mask");
    return fn ? static_cast<ID3D11Texture2D*>(fn(mod_->self)) : nullptr;
}

void PluginAdapter::configure(const wchar_t* ini) {
    if (auto fn = ext(focusViews_, &SqvfrModExtFocusViews::configure, "focus_views.configure"))
        fn(focusViews_->self, ini);
}

#define SQVFR_FOCUS_VIEWS_QUERY(method, field, extField)                                                          bool PluginAdapter::method() const {                                                                            if (auto fn = entry(&SqvfrMod::field, #field))                                                                  return answer(fn(mod_->self), GameAdapter::method());                                                   if (auto fn = ext(focusViews_, &SqvfrModExtFocusViews::extField, "focus_views." #extField))                     return answer(fn(focusViews_->self), GameAdapter::method());                                            return GameAdapter::method();                                                                           }

SQVFR_FOCUS_VIEWS_QUERY(qvfr_focus_dlss, qvfr_focus_dlss, focus_dlss)
SQVFR_FOCUS_VIEWS_QUERY(qvfr_focus_own_targets, qvfr_focus_own_targets, focus_own_targets)
SQVFR_FOCUS_VIEWS_QUERY(defer_swapchain_destroy, defer_swapchain_destroy, defer_swapchain_destroy)

#undef SQVFR_FOCUS_VIEWS_QUERY

double PluginAdapter::qvfr_offer_scale(const Views4Layout& layout) const {
    const SqvfrLayout c = to_c(layout);
    double s;
    if (auto fn = entry(&SqvfrMod::qvfr_offer_scale, "qvfr_offer_scale"))
        s = fn(mod_->self, &c);
    else if (auto fe = ext(focusViews_, &SqvfrModExtFocusViews::offer_scale, "focus_views.offer_scale"))
        s = fe(focusViews_->self, &c);
    else
        return GameAdapter::qvfr_offer_scale(layout);
    return s > 0 && s < 16 ? s : 1.0;
}

bool PluginAdapter::adapter_qvfr() const {
    auto fn = ext(adapterQvfr_, &SqvfrModExtAdapterQvfr::adapter_qvfr, "adapter_qvfr.adapter_qvfr");
    return fn ? answer(fn(adapterQvfr_->self), GameAdapter::adapter_qvfr()) : GameAdapter::adapter_qvfr();
}

void PluginAdapter::qvfr_set_regulator(const GpuRegulatorSettings& s, double density) {
    if (auto fn = ext(adapterQvfr_, &SqvfrModExtAdapterQvfr::set_regulator, "adapter_qvfr.set_regulator")) {
        const SqvfrRegulatorSettings c = {sizeof(SqvfrRegulatorSettings), to_c(s.focus), to_c(s.periphery),
                                          s.decreaseAbove, s.increaseBelow, s.lowerFrames, s.raiseFrames,
                                          to_c(s.requireGpuBusy)};
        fn(adapterQvfr_->self, &c, density);
    }
}

void PluginAdapter::qvfr_set_density(double peripheryScale, double focusWidth, double focusHeight) {
    if (auto fn = ext(adapterQvfr_, &SqvfrModExtAdapterQvfr::set_density, "adapter_qvfr.set_density"))
        fn(adapterQvfr_->self, peripheryScale, focusWidth, focusHeight);
}

void PluginAdapter::qvfr_set_focus_look(double feather, double cornerRadius, bool outline, const float (&color)[4],
                                        double offsetDegrees) {
    if (auto fn = ext(adapterQvfr_, &SqvfrModExtAdapterQvfr::set_focus_look, "adapter_qvfr.set_focus_look"))
        fn(adapterQvfr_->self, feather, cornerRadius, to_c(outline), color, offsetDegrees);
}

// An older mod's table ends before set_sharpness: ext() answers null and nothing is called.
void PluginAdapter::qvfr_set_sharpness(double sharpness) {
    if (auto fn = ext(adapterQvfr_, &SqvfrModExtAdapterQvfr::set_sharpness, "adapter_qvfr.set_sharpness"))
        fn(adapterQvfr_->self, sharpness);
}

games::QvfrRegulatorStatus PluginAdapter::qvfr_regulator_status() const {
    auto fn = ext(adapterQvfr_, &SqvfrModExtAdapterQvfr::regulator_status, "adapter_qvfr.regulator_status");
    if (!fn)
        return GameAdapter::qvfr_regulator_status();
    SqvfrRegulatorStatus c = sqvfr::sized<SqvfrRegulatorStatus>();
    c.gpuMs = -1;  // an older mod's struct ends before it: left as not known
    games::QvfrRegulatorStatus r;
    if (fn(adapterQvfr_->self, &c) == 0)
        return r;
    r.active = c.active != 0;
    r.periphery = c.periphery != 0;
    r.focus = c.focus != 0;
    r.peripheryPercent = c.peripheryPercent;
    r.densityPercent = c.densityPercent;
    r.cutPeriphery = c.cutPeriphery;
    r.cutDensity = c.cutDensity;
    r.gpuMs = c.gpuMs;
    return r;
}

void PluginAdapter::early_start(const wchar_t* ini) {
    if (auto fn = entry(&SqvfrMod::early_start, "early_start"))
        fn(mod_->self, ini);
}

void PluginAdapter::instance_created(const wchar_t* ini, const wchar_t* mode) {
    if (auto fn = entry(&SqvfrMod::instance_created, "instance_created"))
        fn(mod_->self, ini, mode);
}

void PluginAdapter::session_created(bool probed) {
    if (auto fn = entry(&SqvfrMod::session_created, "session_created"))
        fn(mod_->self, to_c(probed));
}

void PluginAdapter::d3d11_session(ID3D11Device* device) {
    if (auto fn = entry(&SqvfrMod::d3d11_session, "d3d11_session"))
        fn(mod_->self, device);
}

void PluginAdapter::live_view(const LiveView& view) {
    if (auto fn = entry(&SqvfrMod::live_view, "live_view")) {
        const SqvfrLiveView c = to_c(view);
        fn(mod_->self, &c);
    }
}

void PluginAdapter::qvfr_set_look(double feather, double cornerRadius, bool border, const float (&color)[4]) {
    if (auto fn = entry(&SqvfrMod::qvfr_set_look, "qvfr_set_look"))
        fn(mod_->self, feather, cornerRadius, to_c(border), color);
}

void PluginAdapter::session_running(bool running) {
    if (auto fn = entry(&SqvfrMod::session_running, "session_running"))
        fn(mod_->self, to_c(running));
}

void PluginAdapter::session_destroyed() {
    if (auto fn = entry(&SqvfrMod::session_destroyed, "session_destroyed"))
        fn(mod_->self);
}

void PluginAdapter::frame_end() {
    if (auto fn = entry(&SqvfrMod::frame_end, "frame_end"))
        fn(mod_->self);
}

void PluginAdapter::swapchain_acquired(XrSwapchain chain, uint32_t index, PFN_xrEnumerateSwapchainImages enumerate) {
    if (auto fn = entry(&SqvfrMod::swapchain_acquired, "swapchain_acquired"))
        fn(mod_->self, reinterpret_cast<uint64_t>(chain), index, reinterpret_cast<void*>(enumerate));
}

void PluginAdapter::swapchain_releasing(XrSwapchain chain) {
    if (auto fn = entry(&SqvfrMod::swapchain_releasing, "swapchain_releasing"))
        fn(mod_->self, reinterpret_cast<uint64_t>(chain));
}

void PluginAdapter::swapchain_destroyed(XrSwapchain chain) {
    if (auto fn = entry(&SqvfrMod::swapchain_destroyed, "swapchain_destroyed"))
        fn(mod_->self, reinterpret_cast<uint64_t>(chain));
}

const XrFrameEndInfo* PluginAdapter::adjust_frame_end(const XrFrameEndInfo* info,
                                                      PFN_xrEnumerateSwapchainImages enumerate) {
    auto fn = entry(&SqvfrMod::adjust_frame_end, "adjust_frame_end");
    if (!fn)
        return info;
    const void* out = fn(mod_->self, info, reinterpret_cast<void*>(enumerate));
    return out ? static_cast<const XrFrameEndInfo*>(out) : info;
}

namespace {

// A mod's SqvfrFocusImages table as the core's FocusImages: an entry beyond the table's size, or null, does nothing
// (a query answers "none").
class PluginFocusImages final : public FocusImages {
public:
    PluginFocusImages(const SqvfrFocusImages* t, ModGuard* guard) : t_(t), guard_(guard) {}

    void early(const FocusImagesStart& s) override {
        const SqvfrFocusImagesStart c = to_c(s);
        if (auto fn = entry(&SqvfrFocusImages::early, "focus_images.early"))
            fn(t_->self, &c);
    }
    bool start(const FocusImagesStart& s) override {
        const SqvfrFocusImagesStart c = to_c(s);
        auto fn = entry(&SqvfrFocusImages::start, "focus_images.start");
        return fn && fn(t_->self, &c) != 0;
    }
    void frame_end() override {
        if (auto fn = entry(&SqvfrFocusImages::frame_end, "focus_images.frame_end"))
            fn(t_->self);
    }
    void set_gaze(const float (&ndc)[2][2]) override {
        if (auto fn = entry(&SqvfrFocusImages::set_gaze, "focus_images.set_gaze"))
            fn(t_->self, ndc);
    }
    void set_size(double k, double kY, double render) override {
        if (auto fn = entry(&SqvfrFocusImages::set_size, "focus_images.set_size"))
            fn(t_->self, k, kY, render);
    }
    void set_box(double box, double boxY) override {
        if (auto fn = entry(&SqvfrFocusImages::set_box, "focus_images.set_box"))
            fn(t_->self, box, boxY);
    }
    void set_eye_scale(double scale) override {
        if (auto fn = entry(&SqvfrFocusImages::set_eye_scale, "focus_images.set_eye_scale"))
            fn(t_->self, scale);
    }
    void set_stock(bool on) override {
        if (auto fn = entry(&SqvfrFocusImages::set_stock, "focus_images.set_stock"))
            fn(t_->self, to_c(on));
    }
    void set_eye_texture_match(double share, double mips) override {
        if (auto fn = entry(&SqvfrFocusImages::set_eye_texture_match, "focus_images.set_eye_texture_match"))
            fn(t_->self, share, mips);
    }
    bool focus_image(FocusImage& out) override {
        auto fn = entry(&SqvfrFocusImages::focus_image, "focus_images.focus_image");
        SqvfrFocusImage c = sqvfr::sized<SqvfrFocusImage>();
        if (!fn || !fn(t_->self, &c))
            return false;
        out = from_c(c);
        return true;
    }
    bool eye_region(float& fx, float& fy) override {
        auto fn = entry(&SqvfrFocusImages::eye_region, "focus_images.eye_region");
        if (!fn) {
            fx = fy = 1;
            return false;
        }
        return fn(t_->self, &fx, &fy) != 0;
    }
    void eye_allow(bool composed) override {
        if (auto fn = entry(&SqvfrFocusImages::eye_allow, "focus_images.eye_allow"))
            fn(t_->self, to_c(composed));
    }
    void gpu_scope(bool compositor) override {
        if (auto fn = entry(&SqvfrFocusImages::gpu_scope, "focus_images.gpu_scope"))
            fn(t_->self, to_c(compositor));
    }
    bool census(unsigned frames) override {
        auto fn = entry(&SqvfrFocusImages::census, "focus_images.census");
        return fn && fn(t_->self, frames) != 0;
    }
    void set_live_diag(unsigned bits) override {
        if (auto fn = entry(&SqvfrFocusImages::set_live_diag, "focus_images.set_live_diag"))
            fn(t_->self, bits);
    }
    void set_dlss_presets(int eye, int focus) override {
        if (auto fn = entry(&SqvfrFocusImages::set_dlss_presets, "focus_images.set_dlss_presets"))
            fn(t_->self, eye, focus);
    }
    bool dlss_state(FocusDlssState& out) override {
        auto fn = entry(&SqvfrFocusImages::dlss_state, "focus_images.dlss_state");
        SqvfrFocusDlssState c = sqvfr::sized<SqvfrFocusDlssState>();
        if (!fn || !fn(t_->self, &c))
            return false;
        out = from_c(c);
        return true;
    }
    bool allowed(const wchar_t* ini, std::string& why) override {
        auto fn = entry(&SqvfrFocusImages::allowed, "focus_images.allowed");
        if (!fn)
            return true;  // (a mod built before the entry)
        char text[512] = {};
        const bool ok = fn(t_->self, ini ? ini : L"", text, static_cast<uint32_t>(sizeof(text))) != 0;
        text[sizeof(text) - 1] = 0;
        why = text;
        return ok;
    }
    bool take_off_notice() override {
        auto fn = entry(&SqvfrFocusImages::take_off_notice, "focus_images.take_off_notice");
        return fn && fn(t_->self) != 0;
    }

private:
    template <class Fn> GuardedEntry<Fn> entry(Fn SqvfrFocusImages::* field, const char* name) const {
        const auto offset =
            static_cast<std::size_t>(reinterpret_cast<const char*>(&(t_->*field)) - reinterpret_cast<const char*>(t_));
        return {offset + sizeof(Fn) <= t_->size ? t_->*field : nullptr, name, guard_};
    }

    const SqvfrFocusImages* t_;
    ModGuard* guard_;
};

}  // namespace

FocusImages* PluginAdapter::focus_images() {
    if (!imagesAsked_) {
        imagesAsked_ = true;
        auto fn = entry(&SqvfrMod::focus_images, "focus_images");
        const SqvfrFocusImages* t = fn ? fn(mod_->self) : nullptr;
        if (t && t->size >= offsetof(SqvfrFocusImages, self) + sizeof(void*))
            images_ = std::make_unique<PluginFocusImages>(t, guard_.get());
    }
    return images_.get();
}

}  // namespace simqvfr::mod_api
