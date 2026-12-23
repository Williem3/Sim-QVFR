// mod_api_test: the adapter through the tables: focus images, QVFR made by the adapter, focus views in the mod's own
// textures, fail-soft, the focus-image path for any mod, and the online path's fail-closed rules.

#include "common.h"

namespace mod_api_test_impl {

namespace {

// A game's own focus views (quad/focus_images.h), recorded: what the core sends reaches it, what it answers comes back.
class ImagesRecorder final : public simqvfr::FocusImages {
public:
    simqvfr::FocusImagesStart early_, start_;
    float gaze[2][2] = {};
    double k = 0, kY = 0, render = 0, box = 0, boxY = 0, eyeScale = 0, share = 0, mips = 0;
    bool stock = false, allowed = false, scope = false;
    unsigned censusFrames = 0, diag = 0;
    int frameEnds = 0;

    void early(const simqvfr::FocusImagesStart& s) override { early_ = s; }
    bool start(const simqvfr::FocusImagesStart& s) override {
        start_ = s;
        return true;
    }
    void frame_end() override { ++frameEnds; }
    void set_gaze(const float (&ndc)[2][2]) override { std::memcpy(gaze, ndc, sizeof(gaze)); }
    void set_size(double a, double b, double c) override {
        k = a;
        kY = b;
        render = c;
    }
    void set_box(double a, double b) override {
        box = a;
        boxY = b;
    }
    void set_eye_scale(double scale) override { eyeScale = scale; }
    void set_stock(bool on) override { stock = on; }
    void set_eye_texture_match(double a, double b) override {
        share = a;
        mips = b;
    }
    bool focus_image(simqvfr::FocusImage& out) override {
        out.image = reinterpret_cast<ID3D12Resource*>(static_cast<uintptr_t>(0x1230));
        out.state = 0x800;
        out.box = 0.22;
        out.boxY = 0.18;
        out.offset[1][0] = -0.05f;
        out.offset[0][1] = 0.07f;
        return true;
    }
    bool eye_region(float& fx, float& fy) override {
        fx = 0.75f;
        fy = 0.5f;
        return true;
    }
    void eye_allow(bool composed) override { allowed = composed; }
    void gpu_scope(bool compositor) override { scope = compositor; }
    bool census(unsigned frames) override {
        censusFrames = frames;
        return true;
    }
    void set_live_diag(unsigned bits) override { diag = bits; }
    int eyePreset = 0, focusPreset = 0;
    void set_dlss_presets(int eye, int focus) override {
        eyePreset = eye;
        focusPreset = focus;
    }
    bool dlss_state(simqvfr::FocusDlssState& out) override {
        out.seen = true;
        out.gameQuality = 5;
        out.width = out.outWidth = 2000;
        out.height = out.outHeight = 1900;
        out.eyePreset = 6;
        out.focusPreset = 11;
        out.focusRunning = true;
        out.focusRefusedScale = refusedScale;
        out.liveHold = 3;
        out.focusWaitScale = 0.58f;
        out.focusWaitWhy = 1;
        out.gameAa = SQVFR_GAME_AA_FSR;
        return true;
    }
    float refusedScale = 0.67f;
};

class ImagesAdapter final : public GameAdapter {
public:
    explicit ImagesAdapter(simqvfr::FocusImages* images) : images_(images) {}
    simqvfr::FocusImages* focus_images() override { return images_; }

    const GameInfo* info() const override { return &test_game(); }
    bool qvfr_start(const QvfrStart&) override { return false; }
    void qvfr_set_gaze(const float (&)[2][2], const bool (&)[2], bool) override {}
    void qvfr_set_live_layout(const Views4Layout&) override {}
    void qvfr_set_live(double, double, double, bool) override {}
    bool qvfr_dlss_held() override { return false; }
    void qvfr_target_sizes(int (&render)[2], int (&output)[2]) override {
        render[0] = render[1] = output[0] = output[1] = 0;
    }
    bool qvfr_take_frame(Views4Frame&) override { return false; }
    bool qvfr_latest_frame(Views4Frame&) override { return false; }
    void qvfr_note_views(const XrView*, uint32_t) override {}
    void qvfr_frame_end() override {}

private:
    simqvfr::FocusImages* images_;
};

}  // namespace

void focus_images_through_the_tables() {
    {  // a game without its own focus views: none on either side
        ImagesAdapter none(nullptr);
        simqvfr::mod_api::AdapterMod mod(none);
        const SqvfrMod t = sqvfr::mod_table(mod, "testgame");
        std::string why;
        auto a = PluginAdapter::create(&test_game(), &t, why);
        check(a && !a->focus_images(), "no focus views when the game has none");
        SqvfrMod old = t;
        old.size = static_cast<uint32_t>(offsetof(SqvfrMod, focus_images));
        auto o = PluginAdapter::create(&test_game(), &old, why);
        check(o && !o->focus_images(), "an older mod's table offers no focus views");
    }
    ImagesRecorder rec;
    ImagesAdapter game(&rec);
    simqvfr::mod_api::AdapterMod mod(game);
    const SqvfrMod t = sqvfr::mod_table(mod, "testgame");
    std::string why;
    auto a = PluginAdapter::create(&test_game(), &t, why);
    simqvfr::FocusImages* images = a ? a->focus_images() : nullptr;
    check(images != nullptr, "the game's focus views reach the core");
    if (!images)
        return;
    check(a->focus_images() == images, "one focus-image bridge for the process");

    simqvfr::FocusImagesStart s;
    s.device = reinterpret_cast<ID3D12Device*>(static_cast<uintptr_t>(0x10));
    s.queue = reinterpret_cast<ID3D12CommandQueue*>(static_cast<uintptr_t>(0x20));
    s.ini = L"C:\\run\\sim-qvfr.ini";
    s.mode = 2;
    s.compose = true;
    s.apiPath = true;
    s.boxFraction = 0.21;
    s.boxFractionY = 0.19;
    s.pixelScale = 1.7;
    s.pixelScaleY = 1.5;
    s.post = true;
    s.dlss = 1;
    s.dlssScale = 0.67;
    check(images->start(s), "start forwards");
    const simqvfr::FocusImagesStart& r = rec.start_;
    check(r.device == s.device && r.queue == s.queue && std::wcscmp(r.ini, s.ini) == 0 && r.mode == 2 && r.compose &&
              r.apiPath && r.boxFraction == 0.21 && r.boxFractionY == 0.19 && r.pixelScale == 1.7 &&
              r.pixelScaleY == 1.5 && r.post && r.dlss == 1 && r.dlssScale == 0.67,
          "the focus views' start round-trips");
    s.device = nullptr;
    s.queue = nullptr;
    images->early(s);
    check(!rec.early_.device && rec.early_.compose && rec.early_.mode == 2, "early forwards without a device");

    const float gaze[2][2] = {{0.1f, -0.2f}, {0.3f, 0.4f}};
    images->set_gaze(gaze);
    images->set_size(1.1, 0.9, 0.5);
    images->set_box(0.25, 0.2);
    images->set_eye_scale(0.8);
    images->set_stock(true);
    images->set_eye_texture_match(0.5, 1.5);
    images->eye_allow(true);
    images->gpu_scope(true);
    images->set_live_diag(0x5);
    images->frame_end();
    check(std::memcmp(rec.gaze, gaze, sizeof(gaze)) == 0 && rec.k == 1.1 && rec.kY == 0.9 && rec.render == 0.5 &&
              rec.box == 0.25 && rec.boxY == 0.2 && rec.eyeScale == 0.8 && rec.stock && rec.share == 0.5 &&
              rec.mips == 1.5 && rec.allowed && rec.scope && rec.diag == 0x5 && rec.frameEnds == 1,
          "the live calls reach the game's focus views");
    check(images->census(4) && rec.censusFrames == 4, "the census forwards");
    images->set_dlss_presets(6, 13);
    check(rec.eyePreset == 6 && rec.focusPreset == 13, "the DLSS presets forward");
    simqvfr::FocusDlssState d;
    check(images->dlss_state(d) && d.seen && !d.forcedDlaa && d.gameQuality == 5 && d.width == 2000 &&
              d.outHeight == 1900 && d.eyePreset == 6 && d.focusPreset == 11 && d.focusRunning,
          "what DLSS runs comes back");
    // The mode the mod's upscaler couldn't make (appended 2026-12-22): through both tables; a mod built before it
    // (its struct cut before the field) reads 0 (none); a core built before it gets no byte past its own size.
    // Control: the cut struct read past its size.
    {
        const bool through = d.focusRefusedScale == 0.67f;
        SqvfrFocusDlssState modSide = sqvfr::sized<SqvfrFocusDlssState>();
        modSide.seen = 1;
        modSide.focusRefusedScale = 0.5f;  // (in memory past an older mod's struct: never written by it)
        const uint32_t cut = static_cast<uint32_t>(offsetof(SqvfrFocusDlssState, focusRefusedScale));
        SqvfrFocusDlssState coreSide = sqvfr::sized<SqvfrFocusDlssState>();
        std::memcpy(&coreSide, &modSide, cut);  // (an older mod's write_sized: its own size)
        const float older = simqvfr::mod_api::from_c(coreSide).focusRefusedScale;
        SqvfrFocusDlssState naive = sqvfr::sized<SqvfrFocusDlssState>();
        std::memcpy(&naive, &modSide, sizeof(naive));  // (the control: past the older mod's size)
        const float naiveRead = simqvfr::mod_api::from_c(naive).focusRefusedScale;
        struct OldCore {
            SqvfrFocusDlssState s;
        } oldCore{};
        unsigned char* const raw = reinterpret_cast<unsigned char*>(&oldCore.s);
        std::memset(raw, 0xAB, sizeof(oldCore.s));
        oldCore.s.size = cut;  // (an older core's struct: as far as focusRunning)
        sqvfr::write_sized(&oldCore.s, simqvfr::mod_api::to_c(d));
        const bool untouched = raw[cut] == 0xAB && raw[sizeof(oldCore.s) - 1] == 0xAB && oldCore.s.size == cut &&
                               oldCore.s.focusRunning == 1;
        const bool layout = offsetof(SqvfrFocusDlssState, focusRefusedScale) ==
                            offsetof(SqvfrFocusDlssState, focusRunning) + sizeof(int32_t);
        const bool ok = through && older == 0 && untouched && layout;
        std::printf(
            "mod_api gate focus refused mode: through the tables %.2f, an older mod's struct reads %.2f, an older "
            "core's struct untouched past its size %d, layout %d -> %s\n",
            d.focusRefusedScale, older, untouched ? 1 : 0, layout ? 1 : 0, ok ? "PASS" : "CHECK (see the numbers)");
        std::printf("mod_api gate focus refused mode control: the older mod's struct read past its size %.2f -> %s\n",
                    naiveRead, naiveRead != 0 ? "FAIL as it must" : "CHECK (it read 0)");
        check(ok && naiveRead != 0,
              "focusRefusedScale: forwarded, 0 from an older mod, nothing written past an older core's struct");
    }
    // Why the mod holds the live periphery (appended 2026-12-22, liveHold): through both tables; a mod built before it
    // (its struct cut before the field: the 2026-12-22 struct with focusRefusedScale, or older) reads 0 (no reason
    // given); an older core's struct gets nothing past its size. Control: the cut struct read past its size.
    {
        const bool through = d.liveHold == 3;
        SqvfrFocusDlssState modSide = sqvfr::sized<SqvfrFocusDlssState>();
        modSide.seen = 1;
        modSide.focusRefusedScale = 0.5f;
        modSide.liveHold = SQVFR_LIVE_HOLD_MSAA;  // (past an older mod's struct: never written by it)
        const uint32_t cut = static_cast<uint32_t>(offsetof(SqvfrFocusDlssState, liveHold));
        SqvfrFocusDlssState coreSide = sqvfr::sized<SqvfrFocusDlssState>();
        std::memcpy(&coreSide, &modSide, cut);
        const simqvfr::FocusDlssState older = simqvfr::mod_api::from_c(coreSide);
        SqvfrFocusDlssState naive = sqvfr::sized<SqvfrFocusDlssState>();
        std::memcpy(&naive, &modSide, sizeof(naive));
        const int naiveRead = simqvfr::mod_api::from_c(naive).liveHold;
        SqvfrFocusDlssState oldCore{};
        unsigned char* const raw = reinterpret_cast<unsigned char*>(&oldCore);
        std::memset(raw, 0xAB, sizeof(oldCore));
        oldCore.size = cut;  // (a core with focusRefusedScale but not liveHold)
        sqvfr::write_sized(&oldCore, simqvfr::mod_api::to_c(d));
        const bool untouched = raw[cut] == 0xAB && raw[sizeof(oldCore) - 1] == 0xAB && oldCore.size == cut &&
                               oldCore.focusRefusedScale == 0.67f;
        const bool layout =
            offsetof(SqvfrFocusDlssState, liveHold) == offsetof(SqvfrFocusDlssState, focusRefusedScale) + sizeof(float);
        const bool ok = through && older.liveHold == 0 && older.focusRefusedScale == 0.5f && untouched && layout;
        std::printf(
            "mod_api gate live hold: through the tables %d, an older mod's struct reads %d (its refused mode %.2f "
            "kept), an older core's struct untouched past its size %d, layout %d -> %s\n",
            d.liveHold, older.liveHold, older.focusRefusedScale, untouched ? 1 : 0, layout ? 1 : 0,
            ok ? "PASS" : "CHECK (see the numbers)");
        std::printf("mod_api gate live hold control: the older mod's struct read past its size %d -> %s\n", naiveRead,
                    naiveRead != 0 ? "FAIL as it must" : "CHECK (it read 0)");
        check(ok && naiveRead != 0, "liveHold: forwarded, 0 from an older mod, nothing written past an older core's");
    }
    // The mode that waits for the mod's budget (appended 2026-12-22, after liveHold): through both tables; a mod built
    // with liveHold but before these (its struct cut there) reads none and keeps its liveHold; an older core's struct
    // gets nothing past its size. Control: the cut struct read past its size.
    {
        const bool through = d.focusWaitScale == 0.58f && d.focusWaitWhy == 1;
        SqvfrFocusDlssState modSide = sqvfr::sized<SqvfrFocusDlssState>();
        modSide.seen = 1;
        modSide.liveHold = SQVFR_LIVE_HOLD_FSR;
        modSide.focusWaitScale = 0.5f;  // (past an older mod's struct: never written by it)
        modSide.focusWaitWhy = 2;
        const uint32_t cut = static_cast<uint32_t>(offsetof(SqvfrFocusDlssState, focusWaitScale));
        SqvfrFocusDlssState coreSide = sqvfr::sized<SqvfrFocusDlssState>();
        std::memcpy(&coreSide, &modSide, cut);
        const simqvfr::FocusDlssState older = simqvfr::mod_api::from_c(coreSide);
        SqvfrFocusDlssState naive = sqvfr::sized<SqvfrFocusDlssState>();
        std::memcpy(&naive, &modSide, sizeof(naive));
        const simqvfr::FocusDlssState naiveRead = simqvfr::mod_api::from_c(naive);
        struct OldCore {
            SqvfrFocusDlssState s;
        } oldCore{};
        unsigned char* const raw = reinterpret_cast<unsigned char*>(&oldCore.s);
        std::memset(raw, 0xAB, sizeof(oldCore.s));
        oldCore.s.size = cut;  // (a core built before them: as far as liveHold)
        sqvfr::write_sized(&oldCore.s, simqvfr::mod_api::to_c(d));
        const bool untouched = raw[cut] == 0xAB && raw[sizeof(oldCore.s) - 1] == 0xAB && oldCore.s.size == cut &&
                               oldCore.s.focusRefusedScale == d.focusRefusedScale && oldCore.s.liveHold == d.liveHold;
        const bool layout = offsetof(SqvfrFocusDlssState, focusWaitScale) ==
                                offsetof(SqvfrFocusDlssState, liveHold) + sizeof(int32_t) &&
                            offsetof(SqvfrFocusDlssState, focusWaitWhy) ==
                                offsetof(SqvfrFocusDlssState, focusWaitScale) + sizeof(float);
        SqvfrFocusDlssState junk = sqvfr::sized<SqvfrFocusDlssState>();
        junk.focusWaitScale = 3.0f, junk.focusWaitWhy = 7;  // (out of range: none)
        const simqvfr::FocusDlssState junkRead = simqvfr::mod_api::from_c(junk);
        SqvfrFocusDlssState sizeWait = sqvfr::sized<SqvfrFocusDlssState>();
        sizeWait.focusWaitScale = 0.67f, sizeWait.focusWaitWhy = 6;  // (+4: the focus size waits, the session's)
        const bool sizeOk = simqvfr::mod_api::from_c(sizeWait).focusWaitWhy == 6;
        const bool ok = through && older.focusWaitScale == 0 && older.focusWaitWhy == 0 &&
                        older.liveHold == SQVFR_LIVE_HOLD_FSR && untouched && layout && junkRead.focusWaitScale == 0 &&
                        junkRead.focusWaitWhy == 0 && sizeOk;
        std::printf(
            "mod_api gate focus mode waits: through the tables %.2f why %d, an older mod's struct reads %.2f why %d, "
            "an older core's struct untouched past its size %d, layout %d, out of range read as none %d -> %s\n",
            d.focusWaitScale, d.focusWaitWhy, older.focusWaitScale, older.focusWaitWhy, untouched ? 1 : 0,
            layout ? 1 : 0, junkRead.focusWaitScale == 0 ? 1 : 0, ok ? "PASS" : "CHECK (see the numbers)");
        std::printf("mod_api gate focus mode waits control: the older mod's struct read past its size %.2f -> %s\n",
                    naiveRead.focusWaitScale, naiveRead.focusWaitScale != 0 ? "FAIL as it must" : "CHECK (it read 0)");
        check(ok && naiveRead.focusWaitScale != 0,
              "focusWaitScale/focusWaitWhy: forwarded, none from an older mod, nothing past an older core's struct");
    }
    // The game's anti-aliasing (appended 2026-12-22, gameAa, after focusWaitWhy): through both tables; a mod built
    // before it (its struct cut there) reads 0 (not said: the menu's words as before) and keeps its wait; an older
    // core's struct gets nothing past its size; a value the core doesn't know reads 0. Control: the cut struct read
    // past its size.
    static_assert(sizeof(SqvfrFocusDlssState) == 64 && offsetof(SqvfrFocusDlssState, gameAa) == 60,
                  "SqvfrFocusDlssState: gameAa the last field, at 60 (ABI 1, appended 2026-12-22)");
    {
        const bool through = d.gameAa == SQVFR_GAME_AA_FSR;
        SqvfrFocusDlssState modSide = sqvfr::sized<SqvfrFocusDlssState>();
        modSide.seen = 1;
        modSide.focusWaitScale = 0.5f, modSide.focusWaitWhy = 2;
        modSide.gameAa = SQVFR_GAME_AA_MSAA;  // (past an older mod's struct: never written by it)
        const uint32_t cut = static_cast<uint32_t>(offsetof(SqvfrFocusDlssState, gameAa));
        SqvfrFocusDlssState coreSide = sqvfr::sized<SqvfrFocusDlssState>();
        std::memcpy(&coreSide, &modSide, cut);
        const simqvfr::FocusDlssState older = simqvfr::mod_api::from_c(coreSide);
        SqvfrFocusDlssState naive = sqvfr::sized<SqvfrFocusDlssState>();
        std::memcpy(&naive, &modSide, sizeof(naive));
        const int naiveRead = simqvfr::mod_api::from_c(naive).gameAa;
        struct OldCore {
            SqvfrFocusDlssState s;
        } oldCore{};
        unsigned char* const raw = reinterpret_cast<unsigned char*>(&oldCore.s);
        std::memset(raw, 0xAB, sizeof(oldCore.s));
        oldCore.s.size = cut;  // (a core built before it: as far as focusWaitWhy)
        sqvfr::write_sized(&oldCore.s, simqvfr::mod_api::to_c(d));
        const bool untouched = raw[cut] == 0xAB && raw[sizeof(oldCore.s) - 1] == 0xAB && oldCore.s.size == cut &&
                               oldCore.s.focusWaitWhy == d.focusWaitWhy;
        const bool layout =
            offsetof(SqvfrFocusDlssState, gameAa) == offsetof(SqvfrFocusDlssState, focusWaitWhy) + sizeof(int32_t);
        SqvfrFocusDlssState junk = sqvfr::sized<SqvfrFocusDlssState>();
        junk.gameAa = 9;
        const int junkRead = simqvfr::mod_api::from_c(junk).gameAa;
        const bool ok = through && older.gameAa == SQVFR_GAME_AA_UNKNOWN && older.focusWaitScale == 0.5f &&
                        older.focusWaitWhy == 2 && untouched && layout && junkRead == 0;
        std::printf(
            "mod_api gate game aa: through the tables %d, an older mod's struct reads %d (its wait %.2f why %d kept), "
            "an older core's struct untouched past its size %d, layout %d, unknown value read as %d -> %s\n",
            d.gameAa, older.gameAa, older.focusWaitScale, older.focusWaitWhy, untouched ? 1 : 0, layout ? 1 : 0,
            junkRead, ok ? "PASS" : "CHECK (see the numbers)");
        std::printf("mod_api gate game aa control: the older mod's struct read past its size %d -> %s\n", naiveRead,
                    naiveRead != 0 ? "FAIL as it must" : "CHECK (it read 0)");
        check(ok && naiveRead != 0, "gameAa: forwarded, 0 from an older mod, nothing past an older core's struct");
    }

    simqvfr::FocusImage f;
    check(images->focus_image(f) && reinterpret_cast<uintptr_t>(f.image) == 0x1230 && f.state == 0x800 &&
              f.box == 0.22 && f.boxY == 0.18 && f.offset[1][0] == -0.05f && f.offset[0][1] == 0.07f,
          "the focus image comes back whole");
    float fx = 0, fy = 0;
    check(images->eye_region(fx, fy) && fx == 0.75f && fy == 0.5f, "the eye region comes back");

    // A mod's focus-image table from before set_live_diag: the missing entry does nothing.
    SqvfrFocusImages shortTable = *mod.focus_images();
    shortTable.size = static_cast<uint32_t>(offsetof(SqvfrFocusImages, set_live_diag));
    rec.diag = 0;
    SqvfrMod withShort = t;
    static const SqvfrFocusImages* shortPtr = nullptr;
    shortPtr = &shortTable;
    withShort.focus_images = [](void*) { return shortPtr; };
    auto b = PluginAdapter::create(&test_game(), &withShort, why);
    simqvfr::FocusImages* older = b ? b->focus_images() : nullptr;
    check(older != nullptr, "a shorter focus-image table is taken");
    if (older) {
        older->set_live_diag(0x7);
        older->frame_end();
        check(rec.diag == 0 && rec.frameEnds == 2, "an entry beyond the focus-image table does nothing");
    }
}

namespace {

// An adapter that makes QVFR itself (rFactor 2's): its regulator, sizes, focus look and status cross the tables whole.
class RegulatorRecorder final : public simqvfr::games::IdentityAdapter {
public:
    RegulatorRecorder() : IdentityAdapter(&test_game()) {}
    simqvfr::GpuRegulatorSettings regulator;
    double density = 0, periphery = 0, width = 0, height = 0, feather = 0, radius = 0, offset = 0, sharpness = -1;
    bool outline = false;
    float color[4] = {};
    bool adapter_qvfr() const override { return true; }
    void qvfr_set_regulator(const simqvfr::GpuRegulatorSettings& s, double d) override {
        regulator = s;
        density = d;
    }
    void qvfr_set_density(double p, double w, double h) override {
        periphery = p;
        width = w;
        height = h;
    }
    void qvfr_set_focus_look(double f, double r, bool o, const float (&c)[4], double off) override {
        feather = f;
        radius = r;
        outline = o;
        for (int i = 0; i < 4; ++i)
            color[i] = c[i];
        offset = off;
    }
    void qvfr_set_sharpness(double s) override { sharpness = s; }
    simqvfr::games::QvfrRegulatorStatus qvfr_regulator_status() const override {
        simqvfr::games::QvfrRegulatorStatus r;
        r.active = true;
        r.focus = true;
        r.peripheryPercent = 81.5;
        r.densityPercent = 77;
        r.cutDensity = 23;
        r.gpuMs = 9.5;
        return r;
    }
};

}  // namespace

void adapter_qvfr_through_the_tables() {
    RegulatorRecorder rec;
    simqvfr::mod_api::AdapterMod mod(rec);
    const SqvfrMod t = sqvfr::mod_table(mod, "testgame");
    check(t.extension(t.self, SQVFR_MOD_EXT_ADAPTER_QVFR, SQVFR_MOD_EXT_ADAPTER_QVFR_VERSION) != nullptr &&
              !t.extension(t.self, SQVFR_MOD_EXT_ADAPTER_QVFR, SQVFR_MOD_EXT_ADAPTER_QVFR_VERSION + 1) &&
              !t.extension(t.self, "sqvfr.nothing", 1) && !t.extension(t.self, nullptr, 1),
          "adapter QVFR: the first-party mod answers its extension by name and version only");
    std::string why;
    auto a = PluginAdapter::create(&test_game(), &t, why);
    check(a != nullptr, "adapter QVFR: the table is taken");
    if (!a)
        return;
    check(a->adapter_qvfr(), "adapter QVFR: adapter_qvfr forwards");
    simqvfr::GpuRegulatorSettings s;
    s.focus = true;
    s.decreaseAbove = 111;
    s.increaseBelow = 95;
    s.lowerFrames = 3;
    s.raiseFrames = 120;
    a->qvfr_set_regulator(s, 0.9);
    check(rec.regulator == s && rec.density == 0.9, "adapter QVFR: the regulator's settings arrive whole");
    s.requireGpuBusy = false;
    a->qvfr_set_regulator(s, 0.9);
    check(rec.regulator == s && !rec.regulator.requireGpuBusy, "adapter QVFR: require_gpu_busy off arrives");
    s.requireGpuBusy = true;
    a->qvfr_set_regulator(s, 0.9);
    check(rec.regulator == s && rec.regulator.requireGpuBusy, "adapter QVFR: require_gpu_busy on arrives");
    {
        // A host from before requireGpuBusy was appended: its struct ends before it, which means on (the default).
        const auto* ext = static_cast<const SqvfrModExtAdapterQvfr*>(
            t.extension(t.self, SQVFR_MOD_EXT_ADAPTER_QVFR, SQVFR_MOD_EXT_ADAPTER_QVFR_VERSION));
        SqvfrRegulatorSettings olderSettings = {sizeof(SqvfrRegulatorSettings), 1, 0, 111, 95, 3, 120, 0};
        olderSettings.size = static_cast<uint32_t>(offsetof(SqvfrRegulatorSettings, requireGpuBusy));
        rec.regulator.requireGpuBusy = false;
        ext->set_regulator(ext->self, &olderSettings, 0.9);
        check(rec.regulator.requireGpuBusy && rec.regulator.focus && rec.regulator.decreaseAbove == 111,
              "adapter QVFR: an older settings struct without require_gpu_busy: on");
    }
    a->qvfr_set_density(0.6, 0.4, 0.35);
    check(rec.periphery == 0.6 && rec.width == 0.4 && rec.height == 0.35, "adapter QVFR: the view sizes arrive");
    const float c[4] = {0.1f, 0.2f, 0.3f, 1.f};
    a->qvfr_set_focus_look(0.1, 0.2, true, c, -3.5);
    check(rec.feather == 0.1 && rec.radius == 0.2 && rec.outline && rec.color[2] == 0.3f && rec.offset == -3.5,
          "adapter QVFR: the focus look arrives");
    a->qvfr_set_sharpness(0.65);
    check(rec.sharpness == 0.65, "adapter QVFR: the sharpness arrives (set_sharpness, appended)");
    const simqvfr::games::QvfrRegulatorStatus r = a->qvfr_regulator_status();
    check(r.active && r.focus && !r.periphery && r.peripheryPercent == 81.5 && r.densityPercent == 77 &&
              r.cutDensity == 23 && r.gpuMs == 9.5,
          "adapter QVFR: the regulator's status comes back, its GPU time with it (gpuMs, appended)");
    {
        // A mod built before gpuMs was appended: its status struct ends at cutDensity, so it writes no further and the
        // host keeps -1 (not known); the rest still arrives.
        static SqvfrModExtAdapterQvfr preGpuMs = {};
        preGpuMs = *static_cast<const SqvfrModExtAdapterQvfr*>(
            t.extension(t.self, SQVFR_MOD_EXT_ADAPTER_QVFR, SQVFR_MOD_EXT_ADAPTER_QVFR_VERSION));
        preGpuMs.regulator_status = [](void*, SqvfrRegulatorStatus* out) {
            SqvfrRegulatorStatus c = {};
            c.size = static_cast<uint32_t>(offsetof(SqvfrRegulatorStatus, gpuMs));
            c.active = c.focus = 1;
            c.densityPercent = 77;
            c.cutDensity = 23;
            const uint32_t size = out->size;
            std::memcpy(out, &c, std::min(size, c.size));  // as an older sqvfr::write_sized: its own struct's size
            out->size = size;
            return int32_t{1};
        };
        SqvfrMod pre = t;
        pre.extension = [](void*, const char* name, uint32_t) -> const void* {
            return std::strcmp(name, SQVFR_MOD_EXT_ADAPTER_QVFR) == 0 ? &preGpuMs : nullptr;
        };
        auto p = PluginAdapter::create(&test_game(), &pre, why);
        const simqvfr::games::QvfrRegulatorStatus ps =
            p ? p->qvfr_regulator_status() : simqvfr::games::QvfrRegulatorStatus{};
        check(p && ps.active && ps.densityPercent == 77 && ps.cutDensity == 23 && ps.gpuMs == -1,
              "adapter QVFR: an older mod's status without gpuMs: the GPU time not known (-1), the rest arrives");
    }

    // A mod without the extension (a community mod): the core's defaults.
    SqvfrMod without = t;
    without.extension = nullptr;
    auto o = PluginAdapter::create(&test_game(), &without, why);
    check(o && !o->adapter_qvfr() && !o->qvfr_regulator_status().active, "adapter QVFR: no extension, the defaults");
    // An extension table too short for an entry: that entry is the default.
    static SqvfrModExtAdapterQvfr shortExt = {};
    shortExt = *static_cast<const SqvfrModExtAdapterQvfr*>(
        t.extension(t.self, SQVFR_MOD_EXT_ADAPTER_QVFR, SQVFR_MOD_EXT_ADAPTER_QVFR_VERSION));
    shortExt.size = static_cast<uint32_t>(offsetof(SqvfrModExtAdapterQvfr, regulator_status));
    SqvfrMod shorter = t;
    shorter.extension = [](void*, const char* name, uint32_t) -> const void* {
        return std::strcmp(name, SQVFR_MOD_EXT_ADAPTER_QVFR) == 0 ? &shortExt : nullptr;
    };
    auto sh = PluginAdapter::create(&test_game(), &shorter, why);
    check(sh && sh->adapter_qvfr() && !sh->qvfr_regulator_status().active,
          "adapter QVFR: an entry past the extension's size is the default");
    // A first-party mod built before set_sharpness was appended: its table ends at regulator_status, so the host never
    // calls past it, and everything before still forwards.
    static SqvfrModExtAdapterQvfr oldExt = {};
    oldExt = *static_cast<const SqvfrModExtAdapterQvfr*>(
        t.extension(t.self, SQVFR_MOD_EXT_ADAPTER_QVFR, SQVFR_MOD_EXT_ADAPTER_QVFR_VERSION));
    oldExt.size = static_cast<uint32_t>(offsetof(SqvfrModExtAdapterQvfr, set_sharpness));
    oldExt.set_sharpness = [](void*, double) { std::abort(); };  // past the size: must never be called
    SqvfrMod older = t;
    older.extension = [](void*, const char* name, uint32_t) -> const void* {
        return std::strcmp(name, SQVFR_MOD_EXT_ADAPTER_QVFR) == 0 ? &oldExt : nullptr;
    };
    auto old = PluginAdapter::create(&test_game(), &older, why);
    check(old != nullptr, "adapter QVFR: a table from before set_sharpness is taken");
    if (old) {
        old->qvfr_set_sharpness(0.3);
        check(rec.sharpness == 0.65, "adapter QVFR: an older table without set_sharpness: the sharpness is not sent");
        old->qvfr_set_focus_look(0.25, 0.2, true, c, -3.5);
        check(rec.feather == 0.25 && old->qvfr_regulator_status().active,
              "adapter QVFR: an older table without set_sharpness: the rest still forwards");
    }
}

namespace {

// QVFR with the focus views in the mod's own textures: SqvfrMod's entries appended (a community mod's
// through sqvfr::Mod), read only where the table's size reaches them; a shorter table's "sqvfr.focus_views" extension
// (first-party builds from before) answers instead; neither: GameAdapter's defaults.
int atlasTag = 0, rectsTag = 0;
class FocusViewsMod final : public sqvfr::Mod {
public:
    int32_t own = 1, dlss = 1, defer = 1;
    double scale = 1.5;
    int32_t rects[2][4] = {};
    double layoutOuter = 0;
    int32_t qvfr_focus_own_targets() override { return own; }
    double qvfr_offer_scale(const SqvfrLayout& l) override {
        layoutOuter = l.outer;
        return scale;
    }
    int32_t qvfr_focus_dlss() override { return dlss; }
    int32_t defer_swapchain_destroy() override { return defer; }
    void* qvfr_views_atlas(void* const (&)[2], float (&)[4][4]) override { return &atlasTag; }
    void* qvfr_views_atlas_rects(void* const (&)[2], const int32_t (&r)[2][4], float (&uv)[4][4]) override {
        std::memcpy(rects, r, sizeof(rects));
        uv[3][2] = 0.25f;
        return &rectsTag;
    }
};
class OwnTargetsAdapter final : public simqvfr::games::IdentityAdapter {
public:
    OwnTargetsAdapter() : IdentityAdapter(&test_game()) {}
    bool qvfr_focus_own_targets() const override { return true; }
    bool qvfr_focus_dlss() const override { return true; }
    bool defer_swapchain_destroy() const override { return true; }
    double qvfr_offer_scale(const Views4Layout&) const override { return 1.25; }
    ID3D11Texture2D* qvfr_views_atlas_rects(ID3D11Texture2D* const (&)[2], const XrRect2Di (&r)[2],
                                            float (&)[4][4]) override {
        lastWidth = r[1].extent.width;
        return reinterpret_cast<ID3D11Texture2D*>(&rectsTag);
    }
    int lastWidth = 0;
};

}  // namespace

void focus_views_through_the_tables() {
    ID3D11Texture2D* const eyes[2] = {nullptr, nullptr};
    const XrRect2Di rects[2] = {{{0, 0}, {800, 600}}, {{800, 0}, {700, 500}}};
    Views4Layout layout;
    layout.outer = 0.7;
    std::string why;

    // A community mod with the whole table: its answers.
    FocusViewsMod mod;
    SqvfrMod t = sqvfr::mod_table(mod, "testgame");
    auto a = PluginAdapter::create(&test_game(), &t, why);
    check(a != nullptr, "focus views: the table is taken");
    if (!a)
        return;
    check(a->qvfr_focus_own_targets() && a->qvfr_focus_dlss() && a->defer_swapchain_destroy(),
          "focus views: the public queries are the mod's");
    check(a->qvfr_offer_scale(layout) == 1.5 && mod.layoutOuter == 0.7, "focus views: offer scale with the layout");
    float uv[4][4] = {};
    check(a->qvfr_views_atlas_rects(eyes, rects, uv) == reinterpret_cast<ID3D11Texture2D*>(&rectsTag) &&
              mod.rects[1][0] == 800 && mod.rects[1][2] == 700 && mod.rects[1][3] == 500 && uv[3][2] == 0.25f,
          "focus views: the atlas with the eyes' rects");
    mod.own = mod.dlss = mod.defer = sqvfr::Mod::kDefault;
    check(!a->qvfr_focus_own_targets() && !a->qvfr_focus_dlss() && !a->defer_swapchain_destroy(),
          "focus views: kDefault answers are GameAdapter's");
    mod.scale = 99;
    check(a->qvfr_offer_scale(layout) == 1.0, "focus views: an offer scale out of range is 1");
    mod.scale = 0;
    check(a->qvfr_offer_scale(layout) == 1.0, "focus views: an offer scale of 0 is 1");

    // sqvfr::Mod's defaults: the rects form falls back to the mod's qvfr_views_atlas.
    FakeMod plain;
    SqvfrMod p = sqvfr::mod_table(plain, "testgame");
    auto pa = PluginAdapter::create(&test_game(), &p, why);
    check(pa && !pa->qvfr_focus_own_targets() && !pa->qvfr_focus_dlss() && !pa->defer_swapchain_destroy() &&
              pa->qvfr_offer_scale(layout) == 1.0 && pa->qvfr_views_atlas_rects(eyes, rects, uv) == nullptr,
          "focus views: a mod overriding none gets the defaults");

    // A table from before the entries (its size stops after extension), no extension: the defaults, the entries never
    // called, the atlas from qvfr_views_atlas.
    mod.own = mod.dlss = mod.defer = 1;
    mod.scale = 1.5;
    mod.layoutOuter = 0;
    std::memset(mod.rects, 0, sizeof(mod.rects));
    SqvfrMod older = t;
    older.size = static_cast<uint32_t>(offsetof(SqvfrMod, qvfr_focus_own_targets));
    older.extension = nullptr;
    auto o = PluginAdapter::create(&test_game(), &older, why);
    check(o && !o->qvfr_focus_own_targets() && !o->qvfr_focus_dlss() && !o->defer_swapchain_destroy() &&
              o->qvfr_offer_scale(layout) == 1.0 && mod.layoutOuter == 0,
          "focus views: entries beyond the table are the defaults");
    check(o && o->qvfr_views_atlas_rects(eyes, rects, uv) == reinterpret_cast<ID3D11Texture2D*>(&atlasTag) &&
              mod.rects[1][2] == 0,
          "focus views: beyond the table, the atlas from qvfr_views_atlas");
    // Cut inside the new entries: the ones reached are the mod's.
    SqvfrMod partial = older;
    partial.size = static_cast<uint32_t>(offsetof(SqvfrMod, qvfr_focus_dlss));
    auto pt = PluginAdapter::create(&test_game(), &partial, why);
    check(pt && pt->qvfr_focus_own_targets() && pt->qvfr_offer_scale(layout) == 1.5 && !pt->qvfr_focus_dlss(),
          "focus views: a table cut inside the entries answers what it reaches");

    // A first-party adapter (ACC's API path) through AdapterMod: the public entries with the whole table; the
    // "sqvfr.focus_views" extension from a table too short for them.
    OwnTargetsAdapter acc;
    simqvfr::mod_api::AdapterMod accMod(acc);
    const SqvfrMod at = sqvfr::mod_table(accMod, "testgame");
    auto fa = PluginAdapter::create(&test_game(), &at, why);
    check(fa && fa->qvfr_focus_own_targets() && fa->qvfr_focus_dlss() && fa->defer_swapchain_destroy() &&
              fa->qvfr_offer_scale(layout) == 1.25,
          "focus views: a first-party adapter through the public entries");
    check(fa && fa->qvfr_views_atlas_rects(eyes, rects, uv) == reinterpret_cast<ID3D11Texture2D*>(&rectsTag) &&
              acc.lastWidth == 700,
          "focus views: a first-party adapter's atlas with the rects");
    SqvfrMod accOld = at;
    accOld.size = static_cast<uint32_t>(offsetof(SqvfrMod, qvfr_focus_own_targets));
    acc.lastWidth = 0;
    auto fo = PluginAdapter::create(&test_game(), &accOld, why);
    check(fo && fo->qvfr_focus_own_targets() && fo->qvfr_focus_dlss() && fo->defer_swapchain_destroy() &&
              fo->qvfr_offer_scale(layout) == 1.25,
          "focus views: an older first-party table through the extension");
    check(fo && fo->qvfr_views_atlas_rects(eyes, rects, uv) == reinterpret_cast<ID3D11Texture2D*>(&rectsTag) &&
              acc.lastWidth == 700,
          "focus views: an older first-party table's atlas through the extension");
}

namespace {

// Fail-soft (mod_guard.h): a fault in a mod's entry turns the mod off for the session; the core's calls answer as if
// it had no entries, and the game runs on. A C++ exception leaving the mod is a fault too; the entry point is guarded.
volatile int* volatile faultAt = nullptr;
int guardFrameEnds = 0;

}  // namespace

void mod_faults_turn_it_off() {
    using simqvfr::mod_api::fault_line;
    using simqvfr::mod_api::stops_fault;
    SqvfrMod t = {};
    t.size = sizeof t;
    t.abi = SQVFR_ABI_VERSION;
    t.gameId = "testgame";
    t.frame_end = [](void*) { ++guardFrameEnds; };
    t.has_qvfr = [](void*) -> int32_t { return 1; };
    t.qvfr_start = [](void*, const SqvfrQvfrStart*) -> int32_t { return *faultAt; };
    std::string why;
    auto a = PluginAdapter::create(&test_game(), &t, why);
    check(a != nullptr, "guard: the table is taken");
    if (!a)
        return;
    a->frame_end();
    check(guardFrameEnds == 1 && !a->guard().off, "guard: a good entry runs");
    check(!a->qvfr_start(QvfrStart{}) && a->guard().off && a->guard().faults == 1,
          "guard: a fault in an entry is stopped and turns the mod off");
    a->frame_end();
    check(guardFrameEnds == 1, "guard: once off, its entries aren't called");
    check(a->has_qvfr(), "guard: once off, a query gets GameAdapter's answer");

    SqvfrMod th = t;
    th.qvfr_start = [](void*, const SqvfrQvfrStart*) -> int32_t { throw std::runtime_error("from the mod"); };
    auto c = PluginAdapter::create(&test_game(), &th, why);
    check(c && !c->qvfr_start(QvfrStart{}) && c->guard().off, "guard: a C++ exception leaving the mod is a fault");

    check(!PluginAdapter::load(&test_game(), [](const SqvfrHost*) -> const SqvfrMod* { return reinterpret_cast<const SqvfrMod*>(static_cast<intptr_t>(*faultAt)); }, why, "crashy") &&
              why.find("faulted in its entry point") != std::string::npos,
          "guard: a fault in the entry point refuses the mod");

    check(stops_fault(0xC0000005) && stops_fault(0xE06D7363) && !stops_fault(0xC00000FD) && !stops_fault(0x80000003),
          "guard: faults stopped, a stack overflow and a breakpoint not");
    const std::string line = fault_line("hello", "frame_end", 0xC0000005, "sqvfr-mod-hello.dll+0x1a2b0", false);
    check(line == "mod: hello faulted in frame_end (exception 0xC0000005 at sqvfr-mod-hello.dll+0x1a2b0): it is off for "
                  "the rest of this session, the game runs on without it",
          "guard: the log line the launcher reads");
    check(fault_line("hello", "qvfr_start", 5, "sim-qvfr.dll+0x9", true).find("Sim-QVFR's own code") != std::string::npos,
          "guard: a fault in the core during a mod's call says so");

    using simqvfr::mod_api::safe_mode_names;
    check(safe_mode_names(L"a, hello", L"hello", false) && safe_mode_names(L"HELLO", L"hello", false) &&
              !safe_mode_names(L"hello", L"hello", true) && !safe_mode_names(L"", L"hello", false) &&
              !safe_mode_names(L"hello2", L"hello", false),
          "safe mode: the layer leaves out a named community mod, never a first-party one");
}

}  // namespace mod_api_test_impl

using namespace mod_api_test_impl;

// The focus-image path (quad/focus_images.h focus_images_path, the layer's apiPath): ACE's as before, and any other game
// whose mod offers focus images through its table.
void focus_images_path_for_any_mod() {
    int asked = 0;
    const auto never = [&] {
        ++asked;
        return false;
    };
    check(simqvfr::focus_images_path("ace", true, never) && asked == 0, "ACE: the path on with QVFR, images not asked");
    check(!simqvfr::focus_images_path("ace", false, never) && asked == 0, "ACE: no path without QVFR");
    check(!simqvfr::focus_images_path("testgame", false, never) && asked == 0, "no QVFR: images not asked");
    std::string why;
    {  // a mod without focus images: no path
        ImagesAdapter none(nullptr);
        simqvfr::mod_api::AdapterMod mod(none);
        const SqvfrMod t = sqvfr::mod_table(mod, "testgame");
        auto a = PluginAdapter::create(&test_game(), &t, why);
        check(a && !simqvfr::focus_images_path("testgame", true, [&] { return a->focus_images() != nullptr; }),
              "a mod without focus images: no focus-image path");
    }
    ImagesRecorder rec;
    ImagesAdapter game(&rec);
    simqvfr::mod_api::AdapterMod mod(game);
    const SqvfrMod t = sqvfr::mod_table(mod, "testgame");
    auto a = PluginAdapter::create(&test_game(), &t, why);
    check(a && simqvfr::focus_images_path("testgame", true, [&] { return a->focus_images() != nullptr; }),
          "a mod with a focus-images table: the focus-image path");
    check(a && !simqvfr::focus_images_path("testgame", false, [&] { return a->focus_images() != nullptr; }),
          "a mod with a table, but no QVFR this launch: no path");
}

// The online path's fail-closed rules (the security review): the verdict for a mod's game, Run with
// anti-cheat per game, the well-known anti-cheats, an official signature under a community id, an unreadable mod.json,
// other DLLs in a mod's folder, and a mod turned off when its game's anti-cheat shows after it loaded.
void online_path_fails_closed() {
    namespace games = simqvfr::games;
    using games::anticheat_gate;
    using simqvfr::mod_api::decide_mod_trust;
    using simqvfr::mod_api::ModTrust;
    using simqvfr::mod_api::TrustInput;
    // The verdict for a mod's game: online unless the launcher started it directly and no anti-cheat is seen at all.
    check(anticheat_gate(false, false, false, true, false, false).online,
          "a mod's game not started directly by the launcher (Steam, the mark lost): judged online");
    check(!anticheat_gate(false, false, false, true, true, false).online, "the launcher's direct start: offline");
    check(anticheat_gate(false, false, false, true, true, true).online &&
              !anticheat_gate(false, false, false, true, true, true).guarded,
          "another known anti-cheat on the PC: judged online, Sim-QVFR not switched off");
    check(anticheat_gate(true, false, true, true, true, false).guarded, "its own anti-cheat running: only logs");
    for (int chosen = 0; chosen < 2; ++chosen)
        for (int start = 0; start < 2; ++start)
            for (int direct = 0; direct < 2; ++direct)
                for (int elsewhere = 0; elsewhere < 2; ++elsewhere)
                    for (int running = 0; running < 2; ++running) {
                        const auto g = anticheat_gate(running != 0, chosen != 0, start != 0, false, direct != 0,
                                                      elsewhere != 0);
                        check(g.guarded == (running && !(chosen && start)) && g.online == (running != 0),
                              "Sim-QVFR's own games: the new inputs change nothing");
                    }

    // The launcher's mark: "direct:<its pid>", taken only from a near ancestor.
    {
        const unsigned long parent[3] = {1234, 0, 0}, grand[3] = {5, 1234, 0}, other[3] = {5, 6, 7}, none[3] = {};
        check(games::launch_mark_value(false, 1234) == L"direct:1234" && games::launch_mark_value(true, 1234) == L"anticheat",
              "the launcher's mark: direct with its id, or anticheat");
        check(games::direct_launch_mark(L"direct:1234", parent) && games::direct_launch_mark(L"direct:1234", grand),
              "a direct mark from the parent or a near ancestor is taken");
        check(!games::direct_launch_mark(L"direct:1234", other) && !games::direct_launch_mark(L"direct:1234", none),
              "a direct mark another process left in the environment isn't");
        check(!games::direct_launch_mark(L"direct", parent) && !games::direct_launch_mark(L"direct:12x4", parent) &&
                  !games::direct_launch_mark(L"anticheat", parent) && !games::direct_launch_mark(L"", parent),
              "anything else isn't a direct start");
    }

    // The process scan: this test's own exe named as a game's anti-cheat is found as the game's own.
    {
        wchar_t self[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        const std::wstring exeName = std::filesystem::path(self).filename().wstring();
        const wchar_t* list[] = {exeName.c_str(), nullptr};
        games::GameInfo g{};
        g.id = "scantest";
        g.name = L"Scan test";
        g.exeName = L"ScanTest.exe";
        g.antiCheat = list;
        const games::AntiCheatScan scan = games::anticheat_scan(g);
        check(scan.own && !scan.unreadable && scan.found.find(exeName) != std::wstring::npos && scan.ancestors[0] != 0 &&
                  scan.parent == scan.ancestors[0],
              "anticheat_scan: a running process the game names is its own anti-cheat; the parent is known");
        std::wstring found;
        check(games::anticheat_running(g, found) && !found.empty(), "anticheat_running (Sim-QVFR's own games): found");
        g.antiCheat = nullptr;
        check(!games::anticheat_running(g, found), "anticheat_running: no names, nothing (the known list isn't theirs)");
        check(!games::anticheat_scan(g).own, "anticheat_scan: no names and not started by a known one: not its own");

        // The session check's step: once an anti-cheat runs, the mod is turned off and the notice shown.
        g.antiCheat = list;
        ImagesAdapter none(nullptr);
        simqvfr::mod_api::AdapterMod mod(none);
        const SqvfrMod t = sqvfr::mod_table(mod, "testgame");
        std::string why;
        auto a = PluginAdapter::create(&test_game(), &t, why);
        simqvfr::games::qvfr_off_reset_for_tests();
        check(a && games::anticheat_drop_if_running(g, *a) && a->guard().off.load() && games::qvfr_off_reported() &&
                  games::qvfr_dropped(),
              "the session check turns the mod off, drops the core's QVFR and shows Sim-QVFR is off");
        simqvfr::games::qvfr_off_reset_for_tests();
        // With the mod's file: the online trust check again first; one that fails it (here: no such file) is dropped.
        auto b = PluginAdapter::create(&test_game(), &t, why);
        check(b && games::anticheat_drop_if_running(g, *b, L"C:\\nowhere\\sim-qvfr-x.dll", L"x", false) &&
                  b->guard().off.load(),
              "a mod that fails the online trust check again is dropped");
        simqvfr::games::qvfr_off_reset_for_tests();
    }

    // Well-known anti-cheats, for every mod's game.
    check(games::known_anticheat(L"EasyAntiCheat_EOS.exe") && games::known_anticheat(L"beservice.EXE") &&
              !games::known_anticheat(L"SpaceSim.exe") && !games::known_anticheat(L""),
          "known anti-cheat process names, any case");

    // Run with anti-cheat per game: a first-party game takes the old shared switch until it has its own key; a mod's
    // game never does.
    {
        wchar_t temp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, temp);
        const std::wstring ini = std::wstring(temp) + L"sqvfr-anticheat-test.ini";
        DeleteFileW(ini.c_str());
        WritePrivateProfileStringW(L"launcher", L"anticheat", L"1", ini.c_str());
        check(games::anticheat_chosen(ini.c_str(), ::lmu::kGame), "a choice made before it was per game carries over");
        check(games::anticheat_key(::lmu::kGame) == L"anticheat_lmu", "the per-game key");
        WritePrivateProfileStringW(L"launcher", L"anticheat_lmu", L"0", ini.c_str());
        check(!games::anticheat_chosen(ini.c_str(), ::lmu::kGame), "the game's own key decides once it has one");
        WritePrivateProfileStringW(L"launcher", L"anticheat_lmu", L"1", ini.c_str());
        WritePrivateProfileStringW(L"launcher", L"anticheat", L"0", ini.c_str());
        check(games::anticheat_chosen(ini.c_str(), ::lmu::kGame), "and on");
        const games::GameInfo* mod = games::game_by_id("spacesim");  // mod_adds_a_game's
        if (mod) {
            WritePrivateProfileStringW(L"launcher", L"anticheat", L"1", ini.c_str());
            check(!games::anticheat_chosen(ini.c_str(), *mod), "a mod's game never takes the shared switch");
            WritePrivateProfileStringW(L"launcher", L"anticheat_spacesim", L"1", ini.c_str());
            check(games::anticheat_chosen(ini.c_str(), *mod), "a mod's game: its own opt-in");
        } else {
            check(false, "mod_adds_a_game's game is listed (run order)");
        }
        DeleteFileW(ini.c_str());
    }

    const std::string hash(64, 'a');
    const std::wstring official = L"4683DA63C881A76D5A1E803751B481F621ADF9C1";
    const std::wstring author = L"0123456789ABCDEF0123456789ABCDEF01234567";
    {  // the maintainer's signature under a community id: refused, online and offline, approved or not
        TrustInput in;
        in.mod.sha256 = hash;
        in.mod.signatureTrusted = true;
        in.mod.thumbprint = official;
        in.approval.sha256 = hash;
        in.approval.online = true;
        for (int online = 0; online < 2; ++online) {
            in.onlineLaunch = online != 0;
            const auto v = decide_mod_trust(in);
            check(v.trust == ModTrust::Refused && v.why.find("community mod's folder") != std::string::npos,
                  "an officially signed DLL under a community id is refused, and the log says why");
        }
        in.firstPartyId = true;
        in.onlineLaunch = true;
        check(decide_mod_trust(in).trust == ModTrust::Official, "under Sim-QVFR's own id it stays official");
        in.foreignCompanion = "vendor.dll";
        check(decide_mod_trust(in).trust == ModTrust::Official, "Sim-QVFR's own mod: its folder isn't held to the rule");
        in.foreignCompanion.clear();
        in.modAddedGame = true;
        check(decide_mod_trust(in).trust == ModTrust::Refused,
              "the maintainer's signature for a game a mod adds: refused, even under a first-party folder name");
    }
    {  // online, what can't be checked refuses; offline it doesn't matter
        TrustInput in;
        in.mod.sha256 = hash;
        in.mod.signatureTrusted = true;
        in.mod.thumbprint = author;
        in.approval.sha256 = hash;
        in.approval.online = true;
        in.onlineLaunch = true;
        check(decide_mod_trust(in).trust == ModTrust::Community, "signed, approved, allowed online: runs (the base case)");
        in.manifestUnreadable = true;
        check(decide_mod_trust(in).trust == ModTrust::Refused, "online: a mod.json that can't be read refuses");
        in.onlineLaunch = false;
        check(decide_mod_trust(in).trust == ModTrust::Community, "offline: approval is enough");
        in.manifestUnreadable = false;
        in.onlineLaunch = true;
        in.foreignCompanion = "helper.dll";
        const auto v = decide_mod_trust(in);
        check(v.trust == ModTrust::Refused && v.why.find("helper.dll") != std::string::npos,
              "online: another DLL in its folder not signed by its author refuses, named");
        in.mod.signatureTrusted = false;
        in.mod.thumbprint.clear();
        check(decide_mod_trust(in).why.find("not signed") != std::string::npos,
              "an unsigned mod with a companion is refused for its own signature first");
    }
    {  // the folder scan and the manifest read
        namespace fs = std::filesystem;
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        const fs::path folder = fs::path(tmp) / L"sqvfr-companion-test";
        std::error_code ec;
        fs::remove_all(folder, ec);
        fs::create_directories(folder, ec);
        const auto put = [&](const wchar_t* name, const char* text) {
            std::ofstream(folder / name, std::ios::binary) << text;
        };
        put(L"sim-qvfr-x.dll", "not a real dll");
        check(simqvfr::mod_api::foreign_companion_dll((folder / L"sim-qvfr-x.dll").wstring(), author).empty(),
              "a mod's folder with its one DLL: nothing foreign");
        put(L"notes.txt", "just text");
        check(simqvfr::mod_api::foreign_companion_dll((folder / L"sim-qvfr-x.dll").wstring(), author).empty(),
              "a file that isn't code doesn't count");
        put(L"helper.bin", "MZ and then some code");
        check(simqvfr::mod_api::foreign_companion_dll((folder / L"sim-qvfr-x.dll").wstring(), author) == L"helper.bin",
              "code under another extension (an MZ header) is named");
        fs::remove(folder / L"helper.bin", ec);
        put(L"helper.dll", "unsigned");
        check(simqvfr::mod_api::foreign_companion_dll((folder / L"sim-qvfr-x.dll").wstring(), author) == L"helper.dll",
              "an unsigned second DLL is named");
        check(simqvfr::mod_api::foreign_companion_dll((folder / L"missing" / L"x.dll").wstring(), author) ==
                  L"(the folder can't be listed)",
              "a folder that can't be listed counts as foreign");
        check(!simqvfr::mod_api::read_manifest_flags(folder.wstring()).readable, "no mod.json: not readable");
        put(L"mod.json", "{ not json");
        check(!simqvfr::mod_api::read_manifest_flags(folder.wstring()).readable, "a broken mod.json: not readable");
        put(L"mod.json", R"({"patchesGameCode": "yes"})");
        check(!simqvfr::mod_api::read_manifest_flags(folder.wstring()).readable, "a flag that isn't a bool: not trusted");
        put(L"mod.json", R"({"patchesGameCode": true})");
        const auto flags = simqvfr::mod_api::read_manifest_flags(folder.wstring());
        check(flags.readable && flags.patchesGameCode, "a good mod.json: read, its flag");
        fs::remove_all(folder, ec);
    }
    {  // a mod turned off for the rest of the session (its game's anti-cheat came up after it loaded)
        ImagesAdapter none(nullptr);
        simqvfr::mod_api::AdapterMod mod(none);
        const SqvfrMod t = sqvfr::mod_table(mod, "testgame");
        std::string why;
        auto a = PluginAdapter::create(&test_game(), &t, why);
        check(a && !a->guard().off.load(), "loaded, on");
        if (a) {
            a->turn_off("a test");
            check(a->guard().off.load(), "turned off: its entries are no longer called");
        }
    }
}
