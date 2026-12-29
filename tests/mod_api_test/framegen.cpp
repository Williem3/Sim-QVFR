// mod_api_test: frame generation, convergence's aim, the multi-view remap and the periphery at the next start through
// the tables.

#include "common.h"

using namespace mod_api_test_impl;

// Sim-QVFR's frame generation through the tables (appended to ABI 1): a mod's caps, its views' SRVs as they
// are (one device), its UI mask; a first-party adapter through AdapterMod; a table from before the entries (an older
// size) delivers nothing, so the layer's guard keeps frame generation off there (FramegenBlock::NoVectors).
int motionTag = 0, depthTag = 0, uiMaskTag = 0;
class FramegenMod final : public sqvfr::Mod {
public:
    int views = 0;
    SqvfrFramegenCaps framegen_caps() override {
        SqvfrFramegenCaps c = sqvfr::sized<SqvfrFramegenCaps>();
        c.vectors = c.depth = c.focusVectors = 1;
        return c;
    }
    bool framegen_view(int32_t view, SqvfrFramegenView& out) override {
        ++views;
        if (view < 0 || view > 3)
            return false;
        out.motion = &motionTag;
        out.depth = &depthTag;
        out.width = 640 + static_cast<uint32_t>(view);
        out.height = 480;
        out.viewWidth = 1280;
        out.viewHeight = 960;
        out.depthTerms[0] = 0.0;
        out.depthTerms[1] = 0.05;
        out.fresh = 1;
        out.headRemoved = 1;
        out.jitter[0] = 0.25f;
        out.jitter[1] = -0.25f;
        return true;
    }
    void* qvfr_ui_mask() override { return &uiMaskTag; }
};
class FramegenAdapter final : public simqvfr::games::IdentityAdapter {
public:
    FramegenAdapter() : IdentityAdapter(&test_game()) {}
    simqvfr::games::FramegenCaps framegen_caps() const override {
        simqvfr::games::FramegenCaps c;
        c.vectors = c.depth = true;
        c.uiMask = true;
        return c;
    }
    bool framegen_view(int view, simqvfr::games::FramegenView& out) override {
        if (view != 1)
            return false;
        out.motion = reinterpret_cast<ID3D11ShaderResourceView*>(&motionTag);
        out.width = 320;
        out.fresh = true;
        out.jitter[1] = 0.5f;
        return true;
    }
    ID3D11Texture2D* qvfr_ui_mask() override { return reinterpret_cast<ID3D11Texture2D*>(&uiMaskTag); }
};
simqvfr::layer::FramegenBlock block_with(bool vectors) {
    simqvfr::layer::FramegenGuards g;
    g.wanted = g.cpuSettings = g.composited = true;
    g.vectors = vectors;
    return simqvfr::layer::framegen_block(g);
}
// Convergence's aim (SqvfrMod::qvfr_set_fixation_aim, appended ): the core's aim reaches a mod's table and a
// first-party adapter behind AdapterMod; a table from before the entry never gets it.
class AimMod final : public sqvfr::Mod {
public:
    float tan[2] = {};
    bool valid = false;
    int calls = 0;
    void qvfr_set_fixation_aim(const float (&t)[2], bool v) override {
        tan[0] = t[0];
        tan[1] = t[1];
        valid = v;
        ++calls;
    }
};
class AimAdapter final : public simqvfr::games::IdentityAdapter {
public:
    AimAdapter() : IdentityAdapter(&test_game()) {}
    float tan[2] = {};
    bool valid = false;
    int calls = 0;
    void qvfr_set_fixation_aim(const float (&t)[2], bool v) override {
        tan[0] = t[0];
        tan[1] = t[1];
        valid = v;
        ++calls;
    }
};
// The SDK's multi-view remap (mod_multi_view.hpp): the focus view's clip position from its eye's, as the twins apply it.
void multi_view_remap_maths() {
    // An eye of +-1 tangent each way, a focus box of a quarter of it centred at (0.25, -0.1).
    const float eye[4] = {-1.0f, 1.0f, 1.0f, -1.0f}, focus[4] = {0.0f, 0.5f, 0.15f, -0.35f};
    const sqvfr::MultiViewRemap r = sqvfr::multi_view_remap(eye, focus);
    const auto ndc = [&](float tx, float ty, float& x, float& y) {  // the eye's NDC of a tangent, remapped
        x = r.a * tx + r.b;
        y = r.c * ty + r.d;
    };
    float x = 0, y = 0;
    ndc(0.25f, -0.1f, x, y);
    const bool centre = std::fabs(x) < 1e-5f && std::fabs(y) < 1e-5f;
    ndc(0.0f, 0.15f, x, y);
    const bool corner = std::fabs(x + 1) < 1e-5f && std::fabs(y - 1) < 1e-5f;
    ndc(0.5f, -0.35f, x, y);
    check(centre && corner && std::fabs(x - 1) < 1e-5f && std::fabs(y + 1) < 1e-5f && std::fabs(r.a - 4) < 1e-5f,
          "multi-view remap: the box's centre lands at the focus view's middle, its corners at its corners");
    // An eye off its axis (a canted headset): the same holds in the eye's own NDC.
    const float canted[4] = {-1.2f, 0.8f, 0.9f, -1.1f};
    const sqvfr::MultiViewRemap c = sqvfr::multi_view_remap(canted, focus);
    const float ex = (2 * 0.25f - (canted[0] + canted[1])) / (canted[1] - canted[0]);
    const float ey = (2 * -0.1f - (canted[3] + canted[2])) / (canted[2] - canted[3]);
    check(std::fabs(c.a * ex + c.b) < 1e-5f && std::fabs(c.c * ey + c.d) < 1e-5f,
          "multi-view remap: an off-axis eye's projection is taken into account");
    const float flat[4] = {0, 0, 0, 0};
    const sqvfr::MultiViewRemap none = sqvfr::multi_view_remap(eye, flat);
    check(none.a == 1 && none.b == 0 && none.c == 1 && none.d == 0, "multi-view remap: a box of no size is no remap");
    check(sizeof(sqvfr::MultiViewRemap) == 16 && sqvfr::kMultiViewRemapSlot == 13 &&
              std::memcmp(&simqvfr::mvs::kMvrTwinGuid, &sqvfr::kMultiViewTwin, sizeof(GUID)) == 0 &&
              std::memcmp(&simqvfr::mvs::kMvrInstancedTwinGuid, &sqvfr::kMultiViewInstancedTwin, sizeof(GUID)) == 0 &&
              std::memcmp(&simqvfr::mvs::kMvrInstancedLayoutGuid, &sqvfr::kMultiViewInstancedLayout, sizeof(GUID)) == 0 &&
              std::memcmp(&simqvfr::mvs::kMvrLayoutKindGuid, &sqvfr::kMultiViewLayoutKind, sizeof(GUID)) == 0,
          "multi-view: the SDK's names are the service's own");
}
void fixation_aim_through_the_tables() {
    std::string why;
    const float aim[2] = {0.125f, -0.25f}, none[2] = {0, 0};
    AimMod mod;
    SqvfrMod t = sqvfr::mod_table(mod, "testgame");
    auto a = PluginAdapter::create(&test_game(), &t, why);
    check(a != nullptr, "fixation aim: the table is taken");
    if (!a)
        return;
    a->qvfr_set_fixation_aim(aim, true);
    check(mod.calls == 1 && mod.valid && mod.tan[0] == 0.125f && mod.tan[1] == -0.25f,
          "fixation aim: the core's aim reaches the mod, its tangents as given");
    a->qvfr_set_fixation_aim(none, false);
    check(mod.calls == 2 && !mod.valid, "fixation aim: no aim reaches it as not valid");

    // A table from before the entry: never called (the mod reads at the box's centre, as before).
    SqvfrMod older = t;
    older.size = static_cast<uint32_t>(offsetof(SqvfrMod, qvfr_set_fixation_aim));
    auto o = PluginAdapter::create(&test_game(), &older, why);
    if (o)
        o->qvfr_set_fixation_aim(aim, true);
    check(o && mod.calls == 2, "fixation aim: an entry beyond the table is never called");

    // A first-party adapter (LMU's, the truck sims', ACC's) built as a mod: through AdapterMod and back.
    AimAdapter game;
    simqvfr::mod_api::AdapterMod gameMod(game);
    const SqvfrMod gt = sqvfr::mod_table(gameMod, "testgame");
    auto ga = PluginAdapter::create(&test_game(), &gt, why);
    if (ga)
        ga->qvfr_set_fixation_aim(aim, true);
    check(ga && game.calls == 1 && game.valid && game.tan[0] == 0.125f && game.tan[1] == -0.25f,
          "fixation aim: a first-party adapter built as a mod gets the aim");
}
// The periphery at the next start (SqvfrMod::qvfr_periphery_next_start, appended 2026-12-08): a mod's answer reaches the
// core and a first-party adapter behind AdapterMod; a table from before the entry, a mod that doesn't answer and every
// built-in game answer no (the menu as before).
class NextStartMod final : public sqvfr::Mod {
public:
    int32_t answer = kDefault;
    int calls = 0;
    int32_t qvfr_periphery_next_start() override {
        ++calls;
        return answer;
    }
};
class NextStartAdapter final : public simqvfr::games::IdentityAdapter {
public:
    NextStartAdapter() : IdentityAdapter(&test_game()) {}
    bool qvfr_periphery_next_start() const override { return true; }
};
void periphery_next_start_through_the_tables() {
    std::string why;
    NextStartMod mod;
    SqvfrMod t = sqvfr::mod_table(mod, "testgame");
    auto a = PluginAdapter::create(&test_game(), &t, why);
    check(a != nullptr, "periphery next start: the table is taken");
    if (!a)
        return;
    check(!a->qvfr_periphery_next_start() && mod.calls == 1, "periphery next start: a mod that doesn't answer: no");
    mod.answer = 1;
    check(a->qvfr_periphery_next_start(), "periphery next start: the mod's 1 reaches the core");
    mod.answer = 0;
    check(!a->qvfr_periphery_next_start(), "periphery next start: its 0 too");
    SqvfrMod older = t;
    older.size = static_cast<uint32_t>(offsetof(SqvfrMod, qvfr_periphery_next_start));
    mod.answer = 1;
    const int before = mod.calls;
    auto o = PluginAdapter::create(&test_game(), &older, why);
    check(o && !o->qvfr_periphery_next_start() && mod.calls == before,
          "periphery next start: an entry beyond the table is never called (no)");
    NextStartAdapter game;
    simqvfr::mod_api::AdapterMod gameMod(game);
    const SqvfrMod gt = sqvfr::mod_table(gameMod, "testgame");
    auto ga = PluginAdapter::create(&test_game(), &gt, why);
    check(ga && ga->qvfr_periphery_next_start(), "periphery next start: a first-party adapter built as a mod");
    simqvfr::games::IdentityAdapter plain(&test_game());
    check(!plain.qvfr_periphery_next_start(), "periphery next start: a built-in game's default is no");
}
// The paced frame generator on D3D12 (SqvfrMod::framegen_paced_d3d12, appended 2026-12-29): a mod's 1 reaches the core
// and a first-party adapter behind AdapterMod; a table from before the entry, a mod that doesn't answer and every
// built-in game answer no, so nothing of the engine runs for them.
class PacedD3d12Mod final : public sqvfr::Mod {
  public:
    int32_t answer = kDefault;
    int calls = 0;
    int32_t framegen_paced_d3d12() override {
        ++calls;
        return answer;
    }
};
class PacedD3d12Adapter final : public simqvfr::games::IdentityAdapter {
  public:
    PacedD3d12Adapter() : IdentityAdapter(&test_game()) {}
    bool framegen_paced_d3d12() const override { return true; }
};
void framegen_paced_d3d12_through_the_tables() {
    std::string why;
    PacedD3d12Mod mod;
    SqvfrMod t = sqvfr::mod_table(mod, "testgame");
    auto a = PluginAdapter::create(&test_game(), &t, why);
    check(a != nullptr, "paced d3d12: the table is taken");
    if (!a) return;
    check(!a->framegen_paced_d3d12() && mod.calls == 1, "paced d3d12: a mod that doesn't answer: no");
    mod.answer = 1;
    check(a->framegen_paced_d3d12(), "paced d3d12: the mod's 1 reaches the core");
    mod.answer = 0;
    check(!a->framegen_paced_d3d12(), "paced d3d12: its 0 too");
    SqvfrMod older = t;
    older.size = static_cast<uint32_t>(offsetof(SqvfrMod, framegen_paced_d3d12));
    mod.answer = 1;
    const int before = mod.calls;
    auto o = PluginAdapter::create(&test_game(), &older, why);
    check(o && !o->framegen_paced_d3d12() && mod.calls == before,
          "paced d3d12: an older mod's table (cut before the entry) is never asked: no");
    // The control: the same table at its full size is asked, so the cut is what kept the older one out.
    auto full = PluginAdapter::create(&test_game(), &t, why);
    check(full && full->framegen_paced_d3d12() && mod.calls == before + 1,
          "paced d3d12 control: the full table with the entry is asked");
    PacedD3d12Adapter game;
    simqvfr::mod_api::AdapterMod gameMod(game);
    const SqvfrMod gt = sqvfr::mod_table(gameMod, "testgame");
    auto ga = PluginAdapter::create(&test_game(), &gt, why);
    check(ga && ga->framegen_paced_d3d12(), "paced d3d12: a first-party adapter built as a mod");
    simqvfr::games::IdentityAdapter plain(&test_game());
    check(!plain.framegen_paced_d3d12(), "paced d3d12: a built-in game's default is no");
}
void framegen_through_the_tables() {
    using simqvfr::layer::FramegenBlock;
    std::string why;
    FramegenMod mod;
    SqvfrMod t = sqvfr::mod_table(mod, "testgame");
    auto a = PluginAdapter::create(&test_game(), &t, why);
    check(a != nullptr, "framegen: the table is taken");
    if (!a)
        return;
    const simqvfr::games::FramegenCaps caps = a->framegen_caps();
    check(caps.vectors && caps.depth && caps.focusVectors && !caps.uiMask, "framegen: the mod's caps");
    simqvfr::games::FramegenView v;
    check(a->framegen_view(2, v) && v.motion == reinterpret_cast<ID3D11ShaderResourceView*>(&motionTag) &&
              v.depth == reinterpret_cast<ID3D11ShaderResourceView*>(&depthTag) && v.width == 642 && v.height == 480 &&
              v.viewWidth == 1280 && v.viewHeight == 960 && v.depthTerms[1] == 0.05 && v.fresh && v.headRemoved &&
              v.jitter[0] == 0.25f && v.jitter[1] == -0.25f,
          "framegen: a view's inputs, its SRVs as they are");
    check(!a->framegen_view(7, v) && v.motion == nullptr, "framegen: no view, nothing");
    check(a->qvfr_ui_mask() == reinterpret_cast<ID3D11Texture2D*>(&uiMaskTag), "framegen: the mod's UI mask");
    check(block_with(a->framegen_caps().vectors) == FramegenBlock::None, "framegen: armed for a mod with vectors");

    // A table from before the entries: nothing delivered, the entries never called, frame generation off.
    mod.views = 0;
    SqvfrMod older = t;
    older.size = static_cast<uint32_t>(offsetof(SqvfrMod, framegen_caps));
    auto o = PluginAdapter::create(&test_game(), &older, why);
    check(o && !o->framegen_caps().vectors && !o->framegen_view(0, v) && o->qvfr_ui_mask() == nullptr && mod.views == 0,
          "framegen: entries beyond the table deliver nothing");
    check(o && block_with(o->framegen_caps().vectors) == FramegenBlock::NoVectors,
          "framegen: an older table leaves frame generation off (NoVectors)");
    // sqvfr::Mod's defaults: nothing either.
    FakeMod plain;
    SqvfrMod p = sqvfr::mod_table(plain, "testgame");
    auto pa = PluginAdapter::create(&test_game(), &p, why);
    check(pa && !pa->framegen_caps().vectors && !pa->framegen_view(0, v) && pa->qvfr_ui_mask() == nullptr &&
              block_with(pa->framegen_caps().vectors) == FramegenBlock::NoVectors,
          "framegen: a mod overriding none delivers nothing");

    // A first-party adapter (LMU's) through AdapterMod: its caps, views and UI mask.
    FramegenAdapter lmu;
    simqvfr::mod_api::AdapterMod lmuMod(lmu);
    const SqvfrMod lt = sqvfr::mod_table(lmuMod, "testgame");
    auto la = PluginAdapter::create(&test_game(), &lt, why);
    check(la && la->framegen_caps().vectors && la->framegen_caps().uiMask && !la->framegen_caps().focusVectors,
          "framegen: a first-party adapter's caps");
    check(la && la->framegen_view(1, v) && v.motion == reinterpret_cast<ID3D11ShaderResourceView*>(&motionTag) &&
              v.width == 320 && v.fresh && v.jitter[1] == 0.5f && !la->framegen_view(0, v),
          "framegen: a first-party adapter's views");
    check(la && la->qvfr_ui_mask() == reinterpret_cast<ID3D11Texture2D*>(&uiMaskTag),
          "framegen: a first-party adapter's UI mask");

    // A D3D12 game's textures (ACE): `api` 1 with the resting states, through a mod's table and a first-party adapter.
    class Framegen12Mod final : public sqvfr::Mod {
    public:
        SqvfrFramegenCaps framegen_caps() override {
            SqvfrFramegenCaps c = sqvfr::sized<SqvfrFramegenCaps>();
            c.vectors = c.depth = 1;
            return c;
        }
        bool framegen_view(int32_t view, SqvfrFramegenView& out) override {
            if (view > 1)
                return false;
            out.api = 1;
            out.motion = &motionTag;
            out.depth = &depthTag;
            out.motionState = 0x40;  // NON_PIXEL_SHADER_RESOURCE
            out.depthState = 0xc0;
            out.width = out.viewWidth = 1297;
            out.fresh = 1;
            return true;
        }
    } mod12;
    const SqvfrMod t12 = sqvfr::mod_table(mod12, "testgame");
    auto a12 = PluginAdapter::create(&test_game(), &t12, why);
    check(a12 && a12->framegen_view(0, v) && v.motion == nullptr && v.depth == nullptr &&
              v.motion12 == reinterpret_cast<ID3D12Resource*>(&motionTag) &&
              v.depth12 == reinterpret_cast<ID3D12Resource*>(&depthTag) && v.motionState == 0x40 &&
              v.depthState == 0xc0 && v.width == 1297,
          "framegen: a D3D12 game's textures and their states, not taken for D3D11 views");
    check(a && a->framegen_view(0, v) && v.motion12 == nullptr && v.motion != nullptr,
          "framegen: a mod that sets no api: D3D11 views as before");
    class Framegen12Adapter final : public simqvfr::games::IdentityAdapter {
    public:
        Framegen12Adapter() : IdentityAdapter(&test_game()) {}
        simqvfr::games::FramegenCaps framegen_caps() const override {
            simqvfr::games::FramegenCaps c;
            c.vectors = c.depth = true;
            return c;
        }
        bool framegen_view(int view, simqvfr::games::FramegenView& out) override {
            if (view != 0)
                return false;
            out.motion12 = reinterpret_cast<ID3D12Resource*>(&motionTag);
            out.depth12 = reinterpret_cast<ID3D12Resource*>(&depthTag);
            out.motionState = out.depthState = 0x40;
            out.reactive12 = reinterpret_cast<ID3D12Resource*>(&uiMaskTag);
            out.reactiveState = 0xc0;
            out.glassOpaque12 = reinterpret_cast<ID3D12Resource*>(&depthTag);
            out.glassComposed12 = reinterpret_cast<ID3D12Resource*>(&motionTag);
            out.glassState = 0x40;
            out.reactiveBits = 0xff;
            out.frameTimeMs = 16.25f;
            out.width = 1297;
            return true;
        }
    } ace;
    simqvfr::mod_api::AdapterMod aceMod(ace);
    const SqvfrMod at = sqvfr::mod_table(aceMod, "testgame");
    auto aa = PluginAdapter::create(&test_game(), &at, why);
    check(aa && aa->framegen_view(0, v) && v.motion12 == reinterpret_cast<ID3D12Resource*>(&motionTag) &&
              v.depth12 == reinterpret_cast<ID3D12Resource*>(&depthTag) && v.motion == nullptr && v.motionState == 0x40,
          "framegen: a first-party D3D12 adapter's textures cross as api 1");
    check(v.reactive12 == reinterpret_cast<ID3D12Resource*>(&uiMaskTag) && v.reactiveState == 0xc0 && v.reactive == nullptr,
          "framegen: a first-party D3D12 adapter's reactive mask crosses with its state");
    check(v.glassOpaque12 == reinterpret_cast<ID3D12Resource*>(&depthTag) &&
              v.glassComposed12 == reinterpret_cast<ID3D12Resource*>(&motionTag) && v.glassState == 0x40 &&
              v.glassOpaque == nullptr && v.glassComposed == nullptr,
          "framegen: a first-party D3D12 adapter's glass inputs cross with their state");
    check(v.reactiveBits == 0xff, "framegen: a first-party adapter's reactive default (ACE's 0xff) crosses");
    check(std::fabs(v.frameTimeMs - 16.25f) < 1e-5f, "framegen: a first-party adapter's frameTimeMs crosses");
    check(a12 && a12->framegen_view(0, v) && v.reactive12 == nullptr && v.reactive == nullptr && v.reactiveBits == 0 &&
              v.frameTimeMs == 0.0f,
          "framegen: a mod that sets no reactive mask or frameTimeMs: defaults (0)");
    check(v.glassOpaque12 == nullptr && v.glassComposed12 == nullptr && v.glassOpaque == nullptr,
          "framegen: a mod that sets no glass inputs: none");
    // A core built before the reactive mask passes a shorter struct: the mod writes nothing past it.
    struct Short {
        SqvfrFramegenView v;
    } shortView{};
    std::memset(&shortView, 0xab, sizeof(shortView));
    shortView.v.size = static_cast<uint32_t>(offsetof(SqvfrFramegenView, reactive));
    const bool answered = at.framegen_view && at.framegen_view(at.self, 0, &shortView.v) != 0;
    const unsigned char* tail = reinterpret_cast<const unsigned char*>(&shortView.v) + offsetof(SqvfrFramegenView, reactive);
    bool untouched = true;
    for (size_t i = 0; i < sizeof(SqvfrFramegenView) - offsetof(SqvfrFramegenView, reactive); ++i)
        untouched = untouched && tail[i] == 0xab;
    check(answered && untouched, "framegen: a core's shorter view struct: the reactive mask not written past its size");
    std::memset(&shortView, 0xab, sizeof(shortView));
    shortView.v.size = static_cast<uint32_t>(offsetof(SqvfrFramegenView, glassOpaque));
    const bool answered2 = at.framegen_view && at.framegen_view(at.self, 0, &shortView.v) != 0;
    const unsigned char* tail2 = reinterpret_cast<const unsigned char*>(&shortView.v) + offsetof(SqvfrFramegenView, glassOpaque);
    bool untouched2 = true;
    for (size_t i = 0; i < sizeof(SqvfrFramegenView) - offsetof(SqvfrFramegenView, glassOpaque); ++i)
        untouched2 = untouched2 && tail2[i] == 0xab;
    check(answered2 && untouched2 && shortView.v.reactiveState == 0xc0,
          "framegen: a core's view struct from before the glass inputs: the reactive mask written, the glass not past it");
    std::memset(&shortView, 0xab, sizeof(shortView));
    shortView.v.size = static_cast<uint32_t>(offsetof(SqvfrFramegenView, frameTimeMs));
    const bool answered3 = at.framegen_view && at.framegen_view(at.self, 0, &shortView.v) != 0;
    const unsigned char* tail3 = reinterpret_cast<const unsigned char*>(&shortView.v) + offsetof(SqvfrFramegenView, frameTimeMs);
    bool untouched3 = true;
    for (size_t i = 0; i < sizeof(SqvfrFramegenView) - offsetof(SqvfrFramegenView, frameTimeMs); ++i)
        untouched3 = untouched3 && tail3[i] == 0xab;
    check(answered3 && untouched3 && shortView.v.reactiveBits == 0xff,
          "framegen: a core's view struct from before frameTimeMs: reactiveBits written, frameTimeMs not written past it");
}
