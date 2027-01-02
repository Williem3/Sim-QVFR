// Shared log readers and the release watch, and the pure checks of rooms, focus sizes, remap constants and focus view
// placement.
#include "multiview/logic_pure.h"
#include "engine/multiview/logic_kept_lookup.h"

namespace mv12test {


// A folder of this test process's own under the temp folder (its id in the name): two runs at once never empty or
// half-write each other's caches. Removed at the end of the run.
std::wstring proc_temp(const wchar_t* name) {
    return temp_path(name) + L"-" + std::to_wstring(GetCurrentProcessId());
}

// The lines of this run's log that hold `needle` (the log is written at once in a test).
int log_count(const char* needle) {
    std::ifstream f(simqvfr::log_file(), std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    int n = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) ++n;
    return n;
}
// ... written on this thread only (its lines carry its id: a log file may hold an earlier run's lines too; the draws
// of these tests are recorded on it).
int log_count_here(const char* needle) {
    std::ifstream f(simqvfr::log_file(), std::ios::binary);
    char tag[32];
    std::snprintf(tag, sizeof(tag), "[%lu]", static_cast<unsigned long>(GetCurrentThreadId()));
    int n = 0;
    for (std::string line; std::getline(f, line);)
        n += line.find(needle) != std::string::npos && line.find(tag) != std::string::npos ? 1 : 0;
    return n;
}
// The last line of the log that holds `needle` (empty: none), shown under a gate line.
std::string log_last(const char* needle) {
    std::ifstream f(simqvfr::log_file(), std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const size_t at = text.rfind(needle);
    if (at == std::string::npos) return {};
    const size_t from = text.rfind('\n', at), to = text.find('\n', at);
    const size_t start = from == std::string::npos ? 0 : from + 1;
    return text.substr(start, (to == std::string::npos ? text.size() : to) - start);
}
// A weak reference to a D3D12 object: `gone` set when the object is destroyed (private data it releases then).
struct ReleaseFlag final : IUnknown {
    std::atomic<ULONG> refs{1};
    std::shared_ptr<std::atomic<bool>> gone;
    explicit ReleaseFlag(std::shared_ptr<std::atomic<bool>> g) : gone(std::move(g)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (!out) return E_POINTER;
        if (id != __uuidof(IUnknown)) return *out = nullptr, E_NOINTERFACE;
        AddRef();
        *out = static_cast<IUnknown*>(this);
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refs;
        if (!n) {
            gone->store(true);
            delete this;
        }
        return n;
    }
};
// (null: not watched)
std::shared_ptr<std::atomic<bool>> watch_release(ID3D12Object* o) {
    static const GUID kFlag = {0x5c1e7a11, 0x2b6d, 0x4f0e, {0x9a, 0x31, 0x7d, 0x52, 0x0c, 0x44, 0xe1, 0x93}};
    if (!o) return nullptr;
    auto gone = std::make_shared<std::atomic<bool>>(false);
    auto* f = new ReleaseFlag(gone);
    const bool ok = SUCCEEDED(o->SetPrivateDataInterface(kFlag, f));
    f->Release();
    return ok ? gone : nullptr;
}
// ... the last such line written on this thread (copies of the test run at once may share a log file).
std::string log_last_here(const char* needle) {
    std::ifstream f(simqvfr::log_file(), std::ios::binary);
    char tag[32];
    std::snprintf(tag, sizeof(tag), "[%lu]", static_cast<unsigned long>(GetCurrentThreadId()));
    std::string last;
    for (std::string line; std::getline(f, line);)
        if (line.find(needle) != std::string::npos && line.find(tag) != std::string::npos) last = line;
    return last;
}
// The log's lines holding `needle` from the `skip`th on, printed under a gate (what the service decided, and why).
int log_print(const char* needle, int skip) {
    std::ifstream f(simqvfr::log_file(), std::ios::binary);
    int n = 0;
    for (std::string line; std::getline(f, line);)
        if (line.find(needle) != std::string::npos && n++ >= skip) std::printf("     log: %s\n", line.c_str());
    return n;
}

// ---- pure parts ----

namespace {
// The kept lookups (signature_layout's): over a stream of asks against a map that changes, every answer is the map's
// (found or not, the value), the map read only on a key not kept or after a write; control: a write not counted in
// the generation leaves a stale answer, as it must be caught.
void kept_lookup_checks() {
    std::map<int, int> map;
    uint64_t gen = 0;
    const auto read = [&](int key, int& value, uint64_t& at) {
        at = gen;
        const auto it = map.find(key);
        if (it == map.end()) return false;
        value = it->second;
        return true;
    };
    mv::KeptLookup<int, int> kept;
    int wrong = 0, asks = 0;
    uint64_t seed = 12345;
    for (int n = 0; n < 4000; ++n) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        const int key = static_cast<int>((seed >> 33) % 4);                          // (as many keys as it keeps)
        if ((seed >> 20) % 50 == 0) map[key] = static_cast<int>(seed >> 40), ++gen;  // (a signature made there)
        int got = -1, want = -1;
        const bool found = kept.get(key, gen, got, read), there = map.count(key) != 0;
        if (there) want = map[key];
        wrong += found != there || (found && got != want) ? 1 : 0;
        ++asks;
    }
    const bool ok = wrong == 0 && kept.asked < static_cast<uint64_t>(asks) / 4;
    std::printf("d3d12 multiview gate kept lookup: asks %d, map reads %llu, wrong answers %d -> %s\n", asks,
                static_cast<unsigned long long>(kept.asked), wrong, ok ? "PASS" : "CHECK");
    mv::KeptLookup<int, int> stale;
    map[1] = 10, ++gen;
    int v = 0;
    stale.get(1, gen, v, read);
    map[1] = 11;  // (written without the generation bumped)
    stale.get(1, gen, v, read);
    std::printf(
        "d3d12 multiview gate kept lookup control: a write without its generation, the answer %d not 11 -> %s\n", v,
        v != 11 ? "FAIL as it must" : "CHECK");
    check(ok && v != 11, "kept lookup: every kept answer is the map's while its generation holds");
}
}  // namespace

void logic_checks() {
    kept_lookup_checks();
    D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                          0,
                          4152,
                          1667,
                          1,
                          1,
                          DXGI_FORMAT_R11G11B10_FLOAT,
                          {1, 0},
                          D3D12_TEXTURE_LAYOUT_UNKNOWN,
                          D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    check(mv::room_verdict(d, 4152, 1667) == mv::RoomVerdict::kRoom, "room: an eye-atlas render target gets the slice");
    D3D12_RESOURCE_DESC x = d;
    x.Width = 2076;
    check(mv::room_verdict(x, 4152, 1667) == mv::RoomVerdict::kNotAtlasSize, "room: a per-eye size doesn't");
    x = d;
    x.Flags = D3D12_RESOURCE_FLAG_NONE;
    check(mv::room_verdict(x, 4152, 1667) == mv::RoomVerdict::kRoom,
          "room: a plain atlas texture (a copy destination) gets the slice");
    x.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    check(mv::room_verdict(x, 4152, 1667) == mv::RoomVerdict::kRoom,
          "room: an atlas UAV texture (a compute post's) too");
    check(mv::room_verdict(x, 4152, 1667, false) == mv::RoomVerdict::kNotTarget &&
              mv::room_verdict(d, 4152, 1667, false) == mv::RoomVerdict::kRoom,
          "room: ace_multiview_rooms_extra=0, render targets and depth only (a UAV atlas texture doesn't)");
    x.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
    check(mv::room_verdict(x, 4152, 1667) == mv::RoomVerdict::kNotTarget, "room: a cross-adapter texture doesn't");
    x = d;
    x.Format = DXGI_FORMAT_R24G8_TYPELESS;
    x.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    check(mv::room_verdict(x, 4152, 1667) == mv::RoomVerdict::kPlanar, "room: a depth with a stencil plane doesn't");
    x.Format = DXGI_FORMAT_R32_TYPELESS;
    check(mv::room_verdict(x, 4152, 1667) == mv::RoomVerdict::kRoom, "room: a depth without one does");

    mv::Geometry g;
    g.eyeW = 2076;
    g.eyeH = 1667;
    g.box = 0.23;
    mv::focus_size(g, 2.75, 0);
    check(!g.capped && g.focusW == 1312 && g.focusH == 1054 && g.focusW % 2 == 0,
          ("focus size: box 23% at 2.75 per eye pixel: " + std::to_string(g.focusW) + "x" + std::to_string(g.focusH))
              .c_str());
    {  // a NaN or 0 density never reaches a cast: the smallest size, within the eye
        mv::Geometry n = g;
        mv::focus_size(n, std::nan(""), std::nan(""));
        mv::Geometry z = g;
        mv::focus_size(z, 0.0, -1.0);
        check(n.focusW >= 16 && n.focusW <= n.eyeW && n.focusH >= 16 && z.focusW >= 16 && z.focusH <= z.eyeH,
              "focus size: a NaN or 0 density gives a size within the eye, never a cast of a NaN");
        std::string why;
        mv::Geometry b = g;
        const bool okBox = mv::geometry_usable(g, 2.75, 0, &why);
        b.box = 0;
        const bool zeroBox = mv::geometry_usable(b, 2.75, 0, &why);
        b.box = std::nan("");
        const bool nanBox = mv::geometry_usable(b, 2.75, 0, &why);
        b = g;
        b.centre[1][0] = std::numeric_limits<float>::infinity();
        const bool infCentre = mv::geometry_usable(b, 2.75, 0, &why);
        const bool nanScale = mv::geometry_usable(g, std::nan(""), 0, &why);
        check(okBox && !zeroBox && !nanBox && !infCentre && !nanScale,
              "geometry: a box of 0 or NaN, an infinite centre or a NaN density are refused");
        check(mv::colour_rank(DXGI_FORMAT_R11G11B10_FLOAT) > mv::colour_rank(DXGI_FORMAT_R16G16B16A16_FLOAT) &&
                  mv::colour_rank(DXGI_FORMAT_R16G16B16A16_FLOAT) > mv::colour_rank(DXGI_FORMAT_R8G8B8A8_UNORM) &&
                  mv::colour_rank(DXGI_FORMAT_R8G8B8A8_UNORM) > 0 && mv::colour_rank(DXGI_FORMAT_R8_UINT) == 0 &&
                  mv::colour_rank(DXGI_FORMAT_R16G16_FLOAT) == 0 && mv::colour_rank(DXGI_FORMAT_R32_FLOAT) == 0,
              "colour rank: the lit colour formats first; flags, velocity and depth copies never the debug source");
        check(mv::subresource(0, 1, 0, 1, 2) == 1 && mv::subresource(2, 1, 0, 4, 2) == 6 &&
                  mv::subresource(1, 0, 0, 4, 2) == 1,
              "subresource: slice 1's mip m is m + mips (as D3D12 numbers them)");
    }
    mv::focus_size(g, 6.0, 0);  // 2865 wide: past the room
    check(g.capped && g.focusW <= g.eyeW && g.focusH <= g.eyeH,
          "focus size: a density past the room is scaled down and flagged");

    // The remap against the projection itself: a point at eye NDC (x, y) inside eye e's box lands in its focus view at
    // NDC (x - c) / b, and the pixel map takes that focus pixel back to the eye pixel of (x, y).
    g = {};
    g.eyeW = 2000;
    g.eyeH = 1600;
    g.box = 0.25;
    g.boxY = 0.2;
    g.centre[0][0] = 0.1f;
    g.centre[0][1] = -0.05f;
    g.centre[1][0] = -0.08f;
    g.centre[1][1] = 0.12f;
    mv::focus_size(g, 2.0, 0);
    float rows[mv::kRows * 4];
    mv::remap_rows(g, true, rows);
    bool ok = rows[24] == 1.0f;
    for (int e = 0; e < 2; ++e) {
        const double nx = g.centre[e][0] + 0.1, ny = g.centre[e][1] - 0.07, w = 3.0;  // a clip point (w 3)
        const double fx = (nx * w * rows[4 * e] + rows[4 * e + 2] * w) / w,
                     fy = (ny * w * rows[4 * e + 1] + rows[4 * e + 3] * w) / w;
        ok = ok && close_to(fx, (nx - g.centre[e][0]) / g.box, 1e-5) &&
             close_to(fy, (ny - g.centre[e][1]) / g.boxY, 1e-5);
        const D3D12_VIEWPORT v = mv::focus_viewport(g, e);
        const double px = v.TopLeftX + (fx + 1) * v.Width / 2,
                     py = v.TopLeftY + (1 - fy) * v.Height / 2;  // focus pixel
        const float* m = rows + 8 + 8 * e;
        const double ex = m[2] + (px - m[0]) * m[4], ey = m[3] + (py - m[1]) * m[5];
        ok = ok && close_to(ex, e * g.eyeW + (nx + 1) * g.eyeW / 2, 1e-2) && close_to(ey, (1 - ny) * g.eyeH / 2, 1e-2);
    }
    check(
        ok,
        "remap rows: clip remap and pixel map agree with the projection (both eyes, off-centre boxes, row 6 the flag)");
    mv::remap_rows(g, false, rows);
    check(rows[24] == 0.0f, "remap rows: the eye pass's flag 0");
    {  // the eyes made taller and narrower for the focus views' room (quad/focus_room.h): a density of its own each way
        mv::Geometry tall = g;
        tall.eyeW = 1322;
        tall.eyeH = 958;
        tall.box = 0.22;
        tall.boxY = 0.38;
        mv::focus_size(tall, 3.9, 2.55);
        float map[mv::kRows * 4];
        mv::remap_rows(tall, true, map);
        const double right = map[10] + tall.focusW * map[12], bottom = map[11] + tall.focusH * map[13];
        check(!tall.capped && tall.focusW <= tall.eyeW && tall.focusH > 900,
              "focus size: a taller, narrower eye holds the focus view uncut");
        check(close_to(right - map[10], tall.eyeW * tall.box, 1e-2) &&
                  close_to(bottom - map[11], tall.eyeH * tall.boxY, 1e-2),
              "remap rows: its pixel map spans the box each way at that way's own density");
    }

    D3D12_VIEWPORT eyes[2] = {{0, 0, 2000, 1600, 0, 1}, {2000, 0, 2000, 1600, 0, 1}};
    check(mv::stereo_viewports(2, eyes), "viewports: two side by side from the left are a stereo pass");
    D3D12_VIEWPORT shifted[2] = {eyes[0], eyes[1]};
    shifted[1].TopLeftX = 2010;
    check(!mv::stereo_viewports(2, shifted) && !mv::stereo_viewports(1, eyes),
          "viewports: a gap or one viewport is not");
    D3D12_VIEWPORT four[4];
    D3D12_RECT rects[4];
    mv::four_views(g, eyes, four, rects, nullptr);
    check(four[2].TopLeftX == 0 && four[3].TopLeftX == g.focusW && four[3].Width == g.focusW &&
              rects[3].right == LONG(2 * g.focusW) && rects[1].left == 2000,
          "viewports: the focus views follow the eyes, side by side in slice 1");

    // A graphics desc as a stream, copied deep: the input layout and its names point into the copy's own store.
    D3D12_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"INSTANCE_OUTPUT", 0, DXGI_FORMAT_R32_UINT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 2}};
    const uint8_t fakeVs[64] = {'D', 'X', 'B', 'C'};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.VS = {fakeVs, sizeof(fakeVs)};
    pd.InputLayout = {layout, 2};
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R11G11B10_FLOAT;
    pd.SampleDesc.Count = 1;
    const std::vector<uint8_t> stream = mv::stream_of_desc(pd);
    mv::StreamCopy c;
    const bool copied = mv::copy_stream(stream.data(), stream.size(), c);
    D3D12_INPUT_LAYOUT_DESC got{};
    if (copied && c.layoutAt != SIZE_MAX) std::memcpy(&got, c.bytes.data() + c.layoutAt, sizeof(got));
    check(copied && got.NumElements == 2 && got.pInputElementDescs != layout &&
              std::strcmp(got.pInputElementDescs[1].SemanticName, "INSTANCE_OUTPUT") == 0 &&
              got.pInputElementDescs[1].SemanticName != layout[1].SemanticName &&
              got.pInputElementDescs[1].InstanceDataStepRate == 2 && c.vsAt != SIZE_MAX && c.psAt == SIZE_MAX,
          "stream copy: a graphics desc as a stream, its layout and names copied (step rates kept)");
    std::vector<uint8_t> bad = stream;
    const int unknown = 999;
    std::memcpy(bad.data(), &unknown, sizeof(unknown));
    const bool refused = !mv::copy_stream(bad.data(), bad.size(), c);
    check(refused && c.why.find("999") != std::string::npos,
          ("stream copy: an unknown subobject refuses: " + c.why).c_str());
    // A pipeline with a geometry, hull or domain shader gets no twin: VS and PS are all a twinned one runs (so its UAV
    // writes are known from them, focus groups).
    int stagesRefused = 0;
    for (int stage = 0; stage < 3; ++stage) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC sd = pd;
        (stage == 0 ? sd.GS : stage == 1 ? sd.HS : sd.DS) = {fakeVs, sizeof(fakeVs)};
        const std::vector<uint8_t> ss = mv::stream_of_desc(sd);
        mv::StreamCopy sc;
        stagesRefused += !mv::copy_stream(ss.data(), ss.size(), sc) && sc.why == "a stage other than VS / PS" ? 1 : 0;
    }
    mv::StreamCopy vsOnly;
    const bool vsOnlyCopied = mv::copy_stream(stream.data(), stream.size(), vsOnly);
    std::printf("d3d12 multiview gate focus-group stages: GS, HS, DS pipelines refused a twin %d of 3 -> %s\n",
                stagesRefused, stagesRefused == 3 ? "PASS" : "CHECK (a stage past VS / PS copied)");
    std::printf("d3d12 multiview gate focus-group stages control: the VS-only pipeline refused=%d -> %s\n",
                vsOnlyCopied ? 0 : 1, vsOnlyCopied ? "FAIL as it must" : "CHECK");
    check(stagesRefused == 3 && vsOnlyCopied, "stream copy: a GS, HS or DS refuses the twin (VS and PS only)");

    // The coverage gate, as F1a run 4's launch went: twins landing over 20 s (1179 draws waiting, then fewer).
    {
        mv::CoverageGate gate;  // 99.5% for 30 frames
        bool early = false;
        early |= gate.step(0, 0) != mv::CoverageGate::Step::kSame || gate.on;  // a menu: nothing
        early |= gate.step(0, 1179) != mv::CoverageGate::Step::kSame || gate.on;
        early |= gate.step(5000, 26000) != mv::CoverageGate::Step::kSame || gate.on;
        for (int i = 0; i < 29; ++i) early |= gate.step(30000, 100) != mv::CoverageGate::Step::kSame;  // 99.67%
        early |= gate.on || gate.step(0, 0) != mv::CoverageGate::Step::kSame;  // a loading screen: streak kept
        const bool opened = gate.step(30000, 0) == mv::CoverageGate::Step::kOn && gate.on;
        const bool dropped = gate.step(30000, 400) == mv::CoverageGate::Step::kOff && !gate.on;  // 98.7%: new pipelines
        bool reopened = true;
        for (int i = 0; i < 29; ++i) reopened &= gate.step(30000, 0) == mv::CoverageGate::Step::kSame;
        reopened &= gate.step(30000, 0) == mv::CoverageGate::Step::kOn;
        const bool gated = !early && opened && dropped && reopened;
        check(gated,
              "coverage gate: off while twins land, on after 30 covered frames, off when draws wait again, back on");
        std::printf("d3d12 multiview gate F1a coverage: early=%d opened=%d dropped=%d reopened=%d -> %s\n",
                    early ? 1 : 0, opened ? 1 : 0, dropped ? 1 : 0, reopened ? 1 : 0,
                    gated ? "PASS" : "CHECK (see the FAIL lines)");
        // Control: run 4's first frames (no twin for most stereo draws) through a gate of no bar show the focus views
        // at once, half built.
        mv::CoverageGate none;
        none.share = 0;
        none.frames = 1;
        const bool shown = none.step(0, 1179) == mv::CoverageGate::Step::kOn;
        std::printf("d3d12 multiview gate F1a coverage control: no bar, 0 of 1179 draws covered: %s -> %s\n",
                    shown ? "shown" : "held", shown ? "FAIL as it must" : "CHECK (the control didn't fail)");
    }

    // The compositor's rule against a stale focus image (F1b run 6 A2: the focus froze on its last image).
    {
        simqvfr::FreshFocus f;
        using S = simqvfr::FreshFocus::Step;
        const bool freshOk = f.step(0) == S::kCompose && f.step(0) == S::kCompose && f.step(5) == S::kCompose &&
                             f.step(5) == S::kWentStale && f.step(5) == S::kStale && f.step(6) == S::kFreshAgain &&
                             f.step(7) == S::kCompose && f.staleFrames == 2;
        check(freshOk,
              "fresh focus: an unchanged serial composes nothing, a new one composes again; serial 0 as before");
        std::printf("d3d12 multiview gate F1b fresh: stale frames=%llu -> %s\n",
                    static_cast<unsigned long long>(f.staleFrames), freshOk ? "PASS" : "CHECK (see the FAIL lines)");
        // Control: a provider without serials (0, a mod built before them) repeats its image: composed every frame.
        simqvfr::FreshFocus old;
        const bool shown = old.step(0) == S::kCompose && old.step(0) == S::kCompose;
        std::printf("d3d12 multiview gate F1b fresh control: no serial, the same image twice: %s -> %s\n",
                    shown ? "composed" : "held", shown ? "FAIL as it must" : "CHECK (the control didn't fail)");
    }

    // The stale focus image held, faded out and in (f1d13: ACE's settings apply hitched about 1 s with a frame or two
    // without a new focus image, and the runtime showed that eyes-alone frame the whole second). Stale runs of 1, 2, 5
    // and 30 frames, each followed by new images until opaque again.
    {
        using S = simqvfr::FocusHold::Step;
        struct Run {
            int stale;
            std::vector<float> staleOpacity, backOpacity;  // expected per stale frame, then per new frame
        };
        const Run runs[] = {
            {1, {1}, {1}},
            {2, {1, 1}, {1}},
            {5, {1, 1, 0.75f, 0.5f, 0.25f}, {0.5f, 0.75f, 1}},
            {30, {}, {0.25f, 0.5f, 0.75f, 1}},
        };
        // A run through a hold of `hold` and fade of `fade`: whether every frame matched, and the frames that went out
        // with no focus at all (kGone, or an opacity that jumped by more than one fade step).
        auto play = [&](int hold, int fade, const Run& r, int& gone, int& jumps) {
            simqvfr::FocusHold h;
            h.hold = hold;
            h.fade = fade;
            uint64_t serial = 1;
            bool ok = h.step(serial).step == S::kCompose && h.step(++serial).step == S::kCompose;
            float prev = 1;
            const float stepSize = 0.25f;  // a fade over about four frames, whatever the rule under test
            auto see = [&](const simqvfr::FocusHold::Out& o) {
                if (o.step == S::kGone) ++gone;
                if (std::fabs(o.opacity - prev) > stepSize + 1e-4f) ++jumps;
                prev = o.opacity;
            };
            for (int i = 0; i < r.stale; ++i) {
                const simqvfr::FocusHold::Out o = h.step(serial);
                see(o);
                if (r.stale == 30) {  // a long run: held 2, faded over 4, then gone
                    const float want = i < 2 ? 1.0f : i < 6 ? 1.0f - 0.25f * static_cast<float>(i - 1) : 0.0f;
                    ok = ok && close_to(o.opacity, want, 1e-4) && (o.step == S::kGone) == (want == 0.0f);
                } else if (static_cast<size_t>(i) < r.staleOpacity.size()) {
                    ok = ok && close_to(o.opacity, r.staleOpacity[i], 1e-4) && o.step != S::kGone;
                }
            }
            for (size_t i = 0; i < 6; ++i) {
                const simqvfr::FocusHold::Out o = h.step(++serial);
                see(o);
                const float want = i < r.backOpacity.size() ? r.backOpacity[i] : 1.0f;
                ok = ok && close_to(o.opacity, want, 1e-4) && o.step != S::kGone;
                if (i == 0) ok = ok && o.event == simqvfr::FocusHold::Event::kFreshAgain;
            }
            return ok && h.opacity() == 1.0f && h.run == 0 && h.lastRun == static_cast<uint64_t>(r.stale);
        };
        bool all = true;
        int goneShort = 0, jumpsAll = 0;
        for (const Run& r : runs) {
            int gone = 0, jumps = 0;
            const bool runOk = play(2, 4, r, gone, jumps);
            check(runOk, ("focus hold: a stale run of " + std::to_string(r.stale) +
                          " frame(s) held, faded and back to opaque as expected")
                             .c_str());
            all = all && runOk;
            if (r.stale <= 2) goneShort += gone;
            jumpsAll += jumps;
        }
        // Serial 0 (a provider without serials): always composed, opaque.
        simqvfr::FocusHold none;
        const simqvfr::FocusHold::Out z0 = none.step(0), z1 = none.step(0);
        const bool noSerial = z0.step == S::kCompose && z1.step == S::kCompose && z1.opacity == 1.0f;
        check(noSerial, "focus hold: serial 0 always composed, opaque");
        // 0/0: the old rule exactly (FreshFocus): the eyes alone from the first stale frame, the focus back at once.
        simqvfr::FocusHold legacy;
        legacy.hold = 0;
        legacy.fade = 0;
        simqvfr::FreshFocus fresh;
        bool same = true;
        const uint64_t serials[] = {5, 5, 5, 6, 7, 7, 8};
        for (uint64_t s : serials) {
            const simqvfr::FocusHold::Out o = legacy.step(s);
            const simqvfr::FreshFocus::Step f = fresh.step(s);
            const bool freshStale =
                f == simqvfr::FreshFocus::Step::kStale || f == simqvfr::FreshFocus::Step::kWentStale;
            same = same && (o.step == S::kGone) == freshStale && o.opacity == (freshStale ? 0.0f : 1.0f);
        }
        check(same, "focus hold: hold 0 / fade 0 is the old stale rule frame for frame");
        const bool pass = all && noSerial && same && goneShort == 0 && jumpsAll == 0;
        std::printf(
            "d3d12 multiview gate F1d hold: runs=1,2,5,30 short_runs_gone=%d opacity_jumps=%d serial0=%d "
            "legacy=%d -> %s\n",
            goneShort, jumpsAll, noSerial ? 1 : 0, same ? 1 : 0, pass ? "PASS" : "CHECK (see the FAIL lines)");
        // Control: the old rule (0/0) through the same short runs: the focus vanishes at once (an eyes-alone frame that
        // the runtime then shows while the game hitches), and comes back in one jump.
        int gone = 0, jumps = 0;
        for (const Run& r : runs)
            if (r.stale <= 2) play(0, 0, r, gone, jumps);
        const bool vanished = gone > 0 && jumps > 0;
        std::printf(
            "d3d12 multiview gate F1d hold control: hold 0 / fade 0, stale runs of 1 and 2: %d eyes-alone "
            "frame(s), %d jump(s) -> %s\n",
            gone, jumps, vanished ? "FAIL as it must" : "CHECK (the control didn't fail)");
    }

    // The launch verdict (F1a run 3's D launch: 32 s to the first frame, 1084 pipelines).
    check(mv::launch_verdict(5000, 1000, 32000) == mv::LaunchVerdict::kOurs, "launch: ours past a tenth: ours");
    check(mv::launch_verdict(50, 25000, 32000) == mv::LaunchVerdict::kPipelinesCompiled,
          "launch: D3D12's pipeline time past half: compiled");
    check(mv::launch_verdict(50, 1000, 32000) == mv::LaunchVerdict::kGameLoading, "launch: else the game's loading");
}

// ---- the focus views where the compositor places them ----

// How far (in tangents) points of the scene land from where they are, through the service's focus render (its clip
// remap, rows 0/1, and its pixel map back to the eye, rows 2-5) and the compositor's placement of the focus image
// (offset_focus_tangents over each eye's half of the image), both eyes, a grid over each box.
struct Drift {
    double compose = 0, pixelMap = 0;
};
Drift drift_of(const mv::Geometry& g, const float (&tan)[2][4], const float (&offset)[2][2]) {
    Drift d;
    float rows[mv::kRows * 4];
    mv::remap_rows(g, true, rows);
    for (int e = 0; e < 2; ++e) {
        const float (&t)[4] = tan[e];
        float placed[4];
        simqvfr::offset_focus_tangents(t, g.box, g.boxY > 0 ? g.boxY : g.box, offset[e], placed);
        for (int i = 0; i <= 8; ++i)
            for (int j = 0; j <= 8; ++j) {
                // A scene direction inside the composed box, as tangents of the eye.
                const double tx = placed[0] + (placed[1] - placed[0]) * (0.05 + 0.9 * i / 8.0);
                const double ty = placed[3] + (placed[2] - placed[3]) * (0.05 + 0.9 * j / 8.0);
                // The eye's projection, then the focus pass's remap (clip.xy * scale + offset * w, w = 1).
                const double nx = (2 * tx - (t[1] + t[0])) / (t[1] - t[0]),
                             ny = (2 * ty - (t[2] + t[3])) / (t[2] - t[3]);
                const double fx = nx * rows[4 * e] + rows[4 * e + 2], fy = ny * rows[4 * e + 1] + rows[4 * e + 3];
                const double u = (fx + 1) / 2, v = (1 - fy) / 2;  // in the focus view (its half of the image)
                // The compositor: that half over the placed box.
                const double cx = placed[0] + u * (placed[1] - placed[0]), cy = placed[2] - v * (placed[2] - placed[3]);
                d.compose = std::max({d.compose, std::fabs(cx - tx), std::fabs(cy - ty)});
                // The pixel shader's map back: focus pixel -> eye pixel -> the eye's tangents.
                const float* m = rows + 8 + 8 * e;
                const double px = m[0] + u * g.focusW, py = m[1] + v * g.focusH;
                const double ex = m[2] + (px - m[0]) * m[4] - e * g.eyeW, ey = m[3] + (py - m[1]) * m[5];
                const double bx = t[0] + ex / g.eyeW * (t[1] - t[0]), by = t[2] - ey / g.eyeH * (t[2] - t[3]);
                d.pixelMap = std::max({d.pixelMap, std::fabs(bx - tx), std::fabs(by - ty)});
            }
    }
    return d;
}

void placement_checks() {
    // A Pimax Dream Air's eyes as located (canted: asymmetric left/right), a box wider than tall, the gaze off centre
    // and converged (each eye's own offset).
    const float tan[2][4] = {{-1.4335f, 1.0175f, 0.9845f, -0.9845f}, {-1.0175f, 1.4335f, 0.9845f, -0.9845f}};
    const float offset[2][2] = {{0.31f, -0.22f}, {0.24f, -0.22f}};
    mv::Geometry g;
    g.eyeW = 2076;
    g.eyeH = 1667;
    g.box = 0.23;
    g.boxY = 0.20;
    std::memcpy(g.centre, offset, sizeof(offset));
    std::memcpy(g.given, offset, sizeof(offset));
    g.offAxis = true;
    mv::place_off_axis(g, tan);
    mv::focus_size(g, 2.75, 2.75);
    const Drift d = drift_of(g, tan, offset);
    float drawn[2][4], placed[2][4];
    double most = 0;
    for (int e = 0; e < 2; ++e) {
        mv::rendered_tangents(g, e, drawn[e]);
        simqvfr::offset_focus_tangents(tan[e], g.box, g.boxY, offset[e], placed[e]);
        for (int i = 0; i < 4; ++i) most = std::max(most, static_cast<double>(std::fabs(drawn[e][i] - placed[e][i])));
    }
    // 1e-4 tangents: under a tenth of a focus pixel at this density (a focus pixel ~4.5e-4 tangents here).
    const bool aligned = d.compose < 1e-4 && d.pixelMap < 1e-4 && most < 1e-4;
    check(aligned,
          "placement: the focus render lands where the compositor places it (both eyes, off-centre, 23% x 20%)");
    std::printf("d3d12 multiview gate F1a placement: drift compose=%.2e pixel_map=%.2e rect=%.2e (tangents) -> %s\n",
                d.compose, d.pixelMap, most, aligned ? "PASS" : "CHECK (see the FAIL lines)");
    // Control: the centres taken as NDC (run 3 A's placement): each eye off by its axis's NDC.
    mv::Geometry old = g;
    std::memcpy(old.centre, offset, sizeof(offset));
    const Drift o = drift_of(old, tan, offset);
    std::printf("d3d12 multiview gate F1a placement control: centres as NDC, drift compose=%.4f (tangents) -> %s\n",
                o.compose, o.compose > 1e-3 ? "FAIL as it must" : "CHECK (the control didn't fail)");
    // A symmetric eye: its axis is NDC 0, the two readings agree (a mod's NDC centres keep working).
    const float sym[2][4] = {{-1.2f, 1.2f, 1.0f, -1.0f}, {-1.2f, 1.2f, 1.0f, -1.0f}};
    mv::Geometry s = g;
    std::memcpy(s.given, offset, sizeof(offset));
    mv::place_off_axis(s, sym);
    check(s.centre[0][0] == offset[0][0] && s.centre[1][1] == offset[1][1],
          "placement: a symmetric FOV's axis is NDC 0 (off-axis and NDC centres agree)");
}

}  // namespace mv12test
