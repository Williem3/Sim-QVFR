// Replay of the D3D12 paced warp's dumps (framegen_paced_dump: a game frame's eyes, views and settings) on a WARP device.
// SQVFR_PACED_DUMP_DIR names a folder of framegen-paced-dump-<frame> folders (a game's logs folder) or one of them;
// without it the test skips. No game's pictures are part of the repository: the folder stays on the machine it was
// written on. For each two game frames in a row (the second's "before" the first's time), one eye: the shown draw of the
// dump's mode (interpolate: frame N moved back half a step, Picture Perfect's frame before kept; extrapolate: moved on
// half), and a draw a whole step against the game's own frame there (interpolate: N moved back to N-1; extrapolate: N-1
// moved on to N): its error against that frame's colour beside the error of showing the frame unmoved. The control:
// the same draw with the vectors turned round is further off. Each frame's draws come after its frame before's prepare,
// as in the engine (the colour check's tone). framegen_paced_d3d12_dark: the shown picture outside the two real frames
// around it, on against off (no worse over the eye nor in the box); control: off further off in the box in a pair at
// least. SQVFR_PACED_DUMP_OUT (a folder)
// keeps each draw's picture and its outer push map as raw texels; SQVFR_PACED_DUMP_BOX "x0 y0 x1 y1" (eye px) a region
// measured apart (without one the dark rung says CHECK, not run); SQVFR_PACED_DUMP_EYE 0 or 1 (0); SQVFR_PACED_DUMP_VIEW
// srgb or unorm (the dump's "view" line, else sRGB as ACE's chains); SQVFR_PACED_DUMP_DARK "floor,least;..." the colour
// check's settings swept (printed). Without dumps it returns ctest's skip code. (recon: framegen/paced-d3d12-thin)
//
// Ported from AMS2 QVFR (src/proxy_smoke/framegen_warp_smoke.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#include <windows.h>
#include <d3d11_1.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "framegen_paced_d3d12_warp_both.h"
#include "test_util.h"

namespace {

namespace fs = std::filesystem;
w12::Warp replayWarp;
constexpr const char* kReplayName = "framegen_paced_d3d12_dump";
// The eye's view as the game's chain has it: the dump's "view" line, else SQVFR_PACED_DUMP_VIEW (srgb, unorm), else sRGB
// (ACE's eye chains: `swapchain ... format 29`). The dump's bytes are the chain's own, read and drawn through it.
DXGI_FORMAT viewOverride = DXGI_FORMAT_UNKNOWN;
constexpr int kSkipped = 77;   // (ctest's SKIP_RETURN_CODE for this test: no dumps given)
constexpr int kEdge = 8;       // eye px left out at each edge
constexpr float kOff = 16.0f;  // luma (0-255) off: a pixel that differs

// One eye of a dump, as the warp's inputs.
struct DumpEye {
    EyeData e;
    TexData reactive[2];  // outer, focus (none written for the focus view: empty)
    bool ok = false;
};
struct Dump {
    uint64_t frame = 0;
    fs::path dir;
    bool interpolate = false;
    float fraction = 0.5f;
    int thin = 2, sharp = 1, view = 0;
    std::map<std::string, std::vector<float>> numbers;  // "eye0 tan" -> its numbers
    std::map<std::string, std::vector<std::string>> words;
};

std::vector<uint8_t> file_bytes(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

bool read_dump(const fs::path& dir, Dump& d) {
    std::ifstream f(dir / "inputs.txt");
    if (!f) return false;
    d.dir = dir;
    d.frame =
        std::strtoull(dir.filename().string().substr(std::string("framegen-paced-dump-").size()).c_str(), nullptr, 10);
    std::string line;
    while (std::getline(f, line)) {
        std::istringstream in(line);
        std::vector<std::string> w;
        for (std::string s; in >> s;) w.push_back(s);
        if (w.empty()) continue;
        if (w[0] == "mode" && w.size() > 1) d.interpolate = w[1] == "interpolate";
        if (w[0] == "fraction" && w.size() > 1) d.fraction = std::strtof(w[1].c_str(), nullptr);
        if (w[0] == "thin" && w.size() > 1) d.thin = std::atoi(w[1].c_str());
        if (w[0] == "sharp" && w.size() > 1) d.sharp = std::atoi(w[1].c_str());
        if (w[0] == "view" && w.size() > 1) d.view = std::atoi(w[1].c_str());
        if (w[0].rfind("eye", 0) != 0) continue;
        // (a key is the leading words up to the first number: "eye0 outer depthTerms", "eye0 before pose")
        size_t k = 1;
        while (k < w.size() && !(std::isdigit((unsigned char)w[k][0]) || w[k][0] == '-' || w[k][0] == '.')) ++k;
        std::string key = w[0];
        for (size_t i = 1; i < k; ++i) key += " " + w[i];
        if (w[1] == "at") key = w[0] + " at";  // "eye0 at X Y slice S size W H feather F time T before B focus 0"
        std::vector<float> n;
        std::vector<std::string> rest;
        for (size_t i = w[1] == "at" ? 2 : k; i < w.size(); ++i) {
            rest.push_back(w[i]);
            n.push_back(std::strtof(w[i].c_str(), nullptr));
        }
        d.numbers[key] = n;
        d.words[key] = rest;
    }
    return d.numbers.count("eye0 at") > 0;
}

// "eye0 at" words: X Y slice S size W H feather F time T before B focus 0
int64_t at_word(const Dump& d, int eye, const char* name) {
    const auto& w = d.words.at("eye" + std::to_string(eye) + " at");
    for (size_t i = 0; i + 1 < w.size(); ++i)
        if (w[i] == name) return std::strtoll(w[i + 1].c_str(), nullptr, 10);
    return 0;
}
template <size_t N>
bool copy_numbers(const Dump& d, const std::string& key, float (&to)[N]) {
    const auto it = d.numbers.find(key);
    if (it == d.numbers.end() || it->second.size() < N) return false;
    for (size_t i = 0; i < N; ++i) to[i] = it->second[i];
    return true;
}
TexData load_tex(const fs::path& p, uint32_t w, uint32_t h, DXGI_FORMAT f, uint32_t texelBytes) {
    TexData t{w, h, 1, texelBytes, f, file_bytes(p)};
    if (t.bytes.size() != (size_t)w * h * texelBytes) t.bytes.clear();
    return t;
}
bool load_view(const Dump& d, int eye, const char* which, ViewData& v, TexData& reactive) {
    const std::string k = "eye" + std::to_string(eye) + " " + which;
    float size[2], terms[2], unit[2];
    if (!copy_numbers(d, k + " size", size) || !copy_numbers(d, k + " depthTerms", terms) ||
        !copy_numbers(d, k + " unit", unit))
        return false;
    v.w = (uint32_t)size[0], v.h = (uint32_t)size[1];
    std::memcpy(v.depthTerms, terms, sizeof(terms));
    std::memcpy(v.unit, unit, sizeof(unit));
    copy_numbers(d, k + " jitter", v.jitter);
    copy_numbers(d, k + " tan", v.tan);
    copy_numbers(d, k + " prevTan", v.prevTan);
    copy_numbers(d, k + " turn", v.turn);
    copy_numbers(d, k + " prevTurn", v.prevTurn);
    float head[1] = {1};
    copy_numbers(d, k + " headInVectors", head);
    v.headInVectors = head[0] != 0;
    const std::string f = "eye" + std::to_string(eye) + "_" + which;
    v.motion = load_tex(d.dir / (f + "_vectors.bin"), v.w, v.h, DXGI_FORMAT_R16G16_FLOAT, 4);
    v.depth = load_tex(d.dir / (f + "_depth.bin"), v.w, v.h, DXGI_FORMAT_R32_FLOAT, 4);
    if (fs::exists(d.dir / (f + "_reactive.bin")))
        reactive = load_tex(d.dir / (f + "_reactive.bin"), v.w, v.h, DXGI_FORMAT_R8_UNORM, 1);
    return !v.motion.bytes.empty() && !v.depth.bytes.empty();
}
DumpEye load_eye(const Dump& d, int eye) {
    DumpEye de;
    EyeData& e = de.e;
    const std::string k = "eye" + std::to_string(eye);
    e.w = (uint32_t)at_word(d, eye, "size");
    {
        const auto& w = d.words.at(k + " at");  // (size W H: H follows W)
        for (size_t i = 0; i + 2 < w.size(); ++i)
            if (w[i] == "size") e.h = (uint32_t)std::strtoul(w[i + 2].c_str(), nullptr, 10);
        for (size_t i = 0; i + 1 < w.size(); ++i)
            if (w[i] == "feather") e.feather = std::strtof(w[i + 1].c_str(), nullptr);
    }
    e.time = at_word(d, eye, "time");
    e.beforeTime = at_word(d, eye, "before");
    e.hasFocus = at_word(d, eye, "focus") != 0;
    copy_numbers(d, k + " tan", e.tan);
    copy_numbers(d, k + " pose", e.pose.q);
    copy_numbers(d, k + " position", e.pose.p);
    copy_numbers(d, k + " before pose", e.before.q);
    copy_numbers(d, k + " before position", e.before.p);
    e.view = viewOverride != DXGI_FORMAT_UNKNOWN ? viewOverride
             : d.view                            ? (DXGI_FORMAT)d.view
                                                 : DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    e.colour = load_tex(d.dir / (k + "_colour.bin"), e.w, e.h, e.view, 4);
    e.target = tex_of(e.w, e.h, e.view, std::vector<uint32_t>{});
    de.ok = !e.colour.bytes.empty() && load_view(d, eye, "outer", e.outer, de.reactive[0]);
    if (de.ok && e.hasFocus) de.ok = load_view(d, eye, "focus", e.focus, de.reactive[1]);
    return de;
}

// The vectors turned round (the control).
TexData turned_round(const TexData& t) {
    TexData r = t;
    for (size_t i = 1; i < r.bytes.size(); i += 2) r.bytes[i] ^= 0x80;  // (each half's sign bit)
    return r;
}

struct Drawn {
    bool ok = false;
    std::vector<uint8_t> px;    // RGBA8
    std::vector<uint8_t> push;  // the outer push map (R16G16F)
    uint32_t pushW = 0, pushH = 0;
    double ms = 0;
};
// Eye `n` drawn at `fraction`, the frame before it (`prev`, null: none) prepared first as the engine does (its tone for
// the colour check; kept when `keep`: Picture Perfect's frame before).
Drawn draw(const DumpEye& n, const DumpEye* prev, bool keep, float fraction, bool turnRound = false) {
    Drawn d;
    const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    replayWarp.keep_before(keep && prev);
    ComPtr<ID3D12Resource> beforeColour;
    if (prev) {
        w12::EyeSource bs = eye12_of(prev->e);
        beforeColour =
            tex12(prev->e.colour, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
        bs.colour = beforeColour.Get();
        const uint64_t v = run12([&](ID3D12GraphicsCommandList* l) { replayWarp.prepare(l, 0, bs, prev->e.view); });
        replayWarp.submitted(f12.Get(), v);
    }
    w12::EyeSource s = eye12_of(n.e);
    ComPtr<ID3D12Resource> colour =
        tex12(n.e.colour, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    s.colour = colour.Get();
    ComPtr<ID3D12Resource> res[6];
    const auto view = [&](const ViewData& v, const TexData& reactive, w12::ViewSource& to, int at) {
        res[at] = tex12(turnRound ? turned_round(v.motion) : v.motion, D3D12_RESOURCE_FLAG_NONE, rest);
        res[at + 1] = tex12(v.depth, D3D12_RESOURCE_FLAG_NONE, rest);
        to.motion = res[at].Get();
        to.depth = res[at + 1].Get();
        if (!reactive.bytes.empty()) {
            res[at + 2] = tex12(reactive, D3D12_RESOURCE_FLAG_NONE, rest);
            to.reactive = res[at + 2].Get();
            to.reactiveBits = 0xff;  // (ACE's: any of its flags held, focus_ngx::kAceReactiveBits)
        }
    };
    view(n.e.outer, n.reactive[0], s.outer, 0);
    if (n.e.hasFocus) view(n.e.focus, n.reactive[1], s.focus, 3);
    {  // (a frame's prepare before its draws, as the engine: its tone for the colour check)
        const uint64_t v = run12([&](ID3D12GraphicsCommandList* l) { replayWarp.prepare(l, 0, s, n.e.view); });
        replayWarp.submitted(f12.Get(), v);
    }
    ComPtr<ID3D12Resource> target =
        tex12(n.e.target, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const auto from = std::chrono::steady_clock::now();
    const uint64_t value =
        run12([&](ID3D12GraphicsCommandList* l) { d.ok = replayWarp.draw(l, 0, s, target.Get(), n.e.view, fraction); });
    d.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
    replayWarp.submitted(f12.Get(), value);
    d.px = read12(target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 0, 4);
    w12::MapView m;
    if (replayWarp.map_for_tests(w12::MapKind::Push, 0, m) && m.texture) {
        d.push = read12(m.texture, m.state, 0, 4);
        d.pushW = m.w, d.pushH = m.h;
    }
    return d;
}

float luma8(const uint8_t* p) {
    return 0.2126f * p[0] + 0.7152f * p[1] + 0.0722f * p[2];
}
struct Box {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
};
struct Error {
    double mean = 0;
    int off = 0, n = 0;
};
Error error_of(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, uint32_t w, uint32_t h, const Box& box) {
    Error r;
    if (a.size() < (size_t)w * h * 4 || b.size() < (size_t)w * h * 4) return r;
    for (int y = std::max(box.y0, kEdge); y < std::min<int>(box.y1, (int)h - kEdge); ++y)
        for (int x = std::max(box.x0, kEdge); x < std::min<int>(box.x1, (int)w - kEdge); ++x) {
            const size_t i = ((size_t)y * w + x) * 4;
            const float d = std::fabs(luma8(&a[i]) - luma8(&b[i]));
            r.mean += d;
            r.off += d > kOff;
            ++r.n;
        }
    if (r.n) r.mean /= r.n;
    return r;
}
// How far the drawn picture lies outside the two real frames around it, pixel by pixel (luma, 0-255): a picture in
// between that keeps what both show (a shadow kept in place) lies inside.
Error outside_of(const std::vector<uint8_t>& o, const std::vector<uint8_t>& a, const std::vector<uint8_t>& b,
                 uint32_t w, uint32_t h, const Box& box) {
    Error r;
    if (o.size() < (size_t)w * h * 4 || a.size() < (size_t)w * h * 4 || b.size() < (size_t)w * h * 4) return r;
    for (int y = std::max(box.y0, kEdge); y < std::min<int>(box.y1, (int)h - kEdge); ++y)
        for (int x = std::max(box.x0, kEdge); x < std::min<int>(box.x1, (int)w - kEdge); ++x) {
            const size_t i = ((size_t)y * w + x) * 4;
            const float lo = std::min(luma8(&a[i]), luma8(&b[i])), hi = std::max(luma8(&a[i]), luma8(&b[i]));
            const float l = luma8(&o[i]), d = std::max(0.0f, std::max(lo - l, l - hi));
            r.mean += d;
            r.off += d > kOff / 4;
            ++r.n;
        }
    if (r.n) r.mean /= r.n;
    return r;
}
std::string text_of(const Error& e) {
    char t[96];
    std::snprintf(t, sizeof(t), "%.2f (%.2f%% off)", e.mean, e.n ? 100.0 * e.off / e.n : 0.0);
    return t;
}
void keep(const char* out, const std::string& name, const std::vector<uint8_t>& bytes) {
    if (!out || bytes.empty()) return;
    std::ofstream f(fs::path(out) / name, std::ios::binary);
    f.write(reinterpret_cast<const char*>(bytes.data()), (std::streamsize)bytes.size());
}

// The settings to sweep (SQVFR_PACED_DUMP_DARK "floor,least;floor,least"): the colour check's, printed per pair.
std::vector<std::pair<float, float>> sweep;
int darkPairs = 0, darkBetter = 0;  // (pairs with a box; those where the dark check held more than off)

// Dumps z (null: none), a, b, three game frames in a row (b's "before" a's time).
void replay(const Dump* z, const Dump& a, const Dump& b, int eye, const char* out, const Box* box) {
    const DumpEye ea = load_eye(a, eye), eb = load_eye(b, eye);
    const DumpEye ez = z ? load_eye(*z, eye) : DumpEye{};
    char what[900];
    const std::string name = std::to_string(b.frame) + "_eye" + std::to_string(eye);
    if (!ea.ok || !eb.ok) {
        std::snprintf(what, sizeof(what), "%s gate %s: inputs complete -> CHECK (a file missing or of another size)",
                      kReplayName, name.c_str());
        check(false, what);
        return;
    }
    replayWarp.use_sharp(b.sharp != 0);
    w12::set_thin_parts_for_tests(b.thin);
    const uint32_t w = eb.e.w, h = eb.e.h;
    const Box whole{0, 0, (int)w, (int)h};
    // Interpolate: b moved back (Picture Perfect, a kept); extrapolate: a moved on (z before it, when dumped).
    const bool pp = b.interpolate;
    const DumpEye& from = pp ? eb : ea;
    const DumpEye* prev = pp ? &ea : (ez.ok ? &ez : nullptr);
    const DumpEye& truth = pp ? ea : eb;
    const float half = pp ? -0.5f : 0.5f, step = pp ? -1.0f : 1.0f;
    const auto drawn = [&](float fraction, bool dark, bool turnRound = false) {
        w12::set_dark(dark);
        return draw(from, prev, pp, fraction, turnRound);
    };
    const Drawn shown = drawn(half, true), shownOff = drawn(half, false);
    keep(out, name + (pp ? "_interpolate" : "_extrapolate") + ".rgba", shown.px);
    keep(out, name + (pp ? "_interpolate" : "_extrapolate") + "_dark_off.rgba", shownOff.px);
    keep(out, name + "_push.rg16f", shown.push);
    const Drawn whole1 = drawn(step, true), turned = drawn(step, true, true);
    keep(out, name + "_step.rgba", whole1.px);
    if (out) keep(out, name + "_step_dark_off.rgba", drawn(step, false).px);  // (to compare the held pixels offline)
    const int errors = debug_errors();
    const std::vector<uint8_t>&ca = ea.e.colour.bytes, &cb = eb.e.colour.bytes;
    const Error eWarp = error_of(whole1.px, truth.e.colour.bytes, w, h, whole),
                eStill = error_of(from.e.colour.bytes, truth.e.colour.bytes, w, h, whole),
                eTurned = error_of(turned.px, truth.e.colour.bytes, w, h, whole),
                oOn = outside_of(shown.px, ca, cb, w, h, whole), oOff = outside_of(shownOff.px, ca, cb, w, h, whole);
    std::string inBox;
    Error boxOn, boxOff;
    if (box) {
        const Error bw = error_of(whole1.px, truth.e.colour.bytes, w, h, *box),
                    bs = error_of(from.e.colour.bytes, truth.e.colour.bytes, w, h, *box);
        boxOn = outside_of(shown.px, ca, cb, w, h, *box), boxOff = outside_of(shownOff.px, ca, cb, w, h, *box);
        char t[300];
        std::snprintf(t, sizeof(t), "; in x %d-%d y %d-%d: warp %s, unmoved %s", box->x0, box->x1, box->y0, box->y1,
                      text_of(bw).c_str(), text_of(bs).c_str());
        inBox = t;
    }
    // (a scene that stands, its frames apart by under half a luma step: the warp no further off than unmoved)
    const bool standing = eStill.mean < 0.5;
    const bool ok = shown.ok && whole1.ok && errors == 0 &&
                    (standing ? eWarp.mean <= eStill.mean + 0.01 : eWarp.mean < eStill.mean);
    std::snprintf(
        what, sizeof(what),
        "%s gate %s: %s%s a whole step against the game's frame: luma off warp %s, unmoved %s%s; WARP ms %.0f "
        "debug_errors=%d -> %s",
        kReplayName, name.c_str(), pp ? "interpolate" : "extrapolate",
        pp || prev ? "" : " (no frame before dumped: no colour check)", text_of(eWarp).c_str(), text_of(eStill).c_str(),
        inBox.c_str(), shown.ms, errors, ok ? "PASS" : "CHECK");
    check(ok, what);
    std::snprintf(what, sizeof(what), "%s gate %s control: the vectors turned round: luma off %s -> %s", kReplayName,
                  name.c_str(), text_of(eTurned).c_str(),
                  turned.ok && eTurned.mean > eWarp.mean ? "FAIL as it must" : "CHECK (no worse turned round)");
    check(turned.ok && eTurned.mean > eWarp.mean, what);
    // framegen_paced_d3d12_dark: the shown picture outside the two real frames, on against off; the gate: no worse
    // over the eye nor in the box. Where off is further off in the box it counts towards the dumps' own rung (main).
    // (a pair the colour check runs on, with something off in the box: the fix must take some of it away)
    const bool real = (pp || prev) && box && boxOff.mean > 0.05;
    const bool darkOk = oOn.mean <= oOff.mean + 0.005 &&
                        (!box || (real ? boxOn.mean < boxOff.mean - 0.02 : boxOn.mean <= boxOff.mean + 0.005));
    std::string boxText;
    if (box) boxText = ", in the box " + text_of(boxOn) + " (off " + text_of(boxOff) + ")";
    std::snprintf(what, sizeof(what),
                  "%s gate %s dark: the shown picture outside the two real frames, luma: on %s (off %s)%s%s -> %s",
                  kReplayName, name.c_str(), text_of(oOn).c_str(), text_of(oOff).c_str(), boxText.c_str(),
                  real         ? " (a real pair: less in the box required)"
                  : pp || prev ? " (nothing off in the box: not worse required)"
                               : " (no frame before dumped: no colour check either way)",
                  darkOk ? "PASS" : "CHECK");
    check(darkOk, what);
    if (box) {
        ++darkPairs;
        darkBetter += boxOff.mean > boxOn.mean + 0.02;
    }
    if (box) {  // (diagnostics: the check as b0241d87 had it, its values as the view hands them, 0.005 and 0.004)
        w12::set_dark(true);
        w12::set_dark_for_tests(0.005f, 0.004f);
        w12::set_dark_encode_off_for_tests(true);
        const Drawn d = draw(from, prev, pp, half);
        w12::set_dark_encode_off_for_tests(false);
        w12::set_dark_for_tests(-1, -1);
        printf("%s %s: as b0241d87 (not encoded, floor 0.005, least 0.004): in the box %s\n", kReplayName, name.c_str(),
               text_of(outside_of(d.px, ca, cb, w, h, *box)).c_str());
        keep(out, name + "_b0241d87.rgba", d.px);
    }
    for (const auto& [floor, least] : sweep) {  // (diagnostics: the colour check's settings, the shown picture)
        w12::set_dark_for_tests(floor, least);
        const Drawn d = draw(from, prev, pp, half);
        w12::set_dark_for_tests(-1, -1);
        printf("%s sweep %s: floor %.4f least %.4f: outside the real frames %s%s%s\n", kReplayName, name.c_str(), floor,
               least, text_of(outside_of(d.px, ca, cb, w, h, whole)).c_str(), box ? ", in the box " : "",
               box ? text_of(outside_of(d.px, ca, cb, w, h, *box)).c_str() : "");
    }
    w12::set_dark(false);
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    const char* dir = std::getenv("SQVFR_PACED_DUMP_DIR");
    if (!dir || !*dir) {
        printf("%s: skipped (SQVFR_PACED_DUMP_DIR names no folder of framegen-paced-dump-<frame> folders)\n",
               kReplayName);
        return kSkipped;
    }
    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d11,
                                 nullptr, &c11)) ||
        FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))) ||
        FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12)))) {
        check(false, "WARP devices");
        return test_result();
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    d12->CreateCommandQueue(&qd, IID_PPV_ARGS(&q12));
    d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f12));
    d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a12));
    d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a12.Get(), nullptr, IID_PPV_ARGS(&l12));
    l12->Close();
    fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    check(replayWarp.ready(d12.Get()), "the D3D12 warp's shaders and pipeline made");
    const char* out = std::getenv("SQVFR_PACED_DUMP_OUT");
    const char* boxText = std::getenv("SQVFR_PACED_DUMP_BOX");
    const char* eyeText = std::getenv("SQVFR_PACED_DUMP_EYE");
    if (const char* v = std::getenv("SQVFR_PACED_DUMP_VIEW"))
        viewOverride = std::strcmp(v, "unorm") == 0  ? DXGI_FORMAT_R8G8B8A8_UNORM
                       : std::strcmp(v, "srgb") == 0 ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
                                                     : DXGI_FORMAT_UNKNOWN;
    Box box;
    const bool hasBox =
        boxText && std::sscanf(boxText, "%d %d %d %d", &box.x0, &box.y0, &box.x1, &box.y1) == 4 && box.x1 > box.x0;
    const int eye = eyeText && std::atoi(eyeText) == 1 ? 1 : 0;
    std::vector<Dump> dumps;
    const fs::path root(dir);
    std::error_code ec;
    const auto take = [&](const fs::path& p) {
        Dump d;
        if (p.filename().string().rfind("framegen-paced-dump-", 0) == 0 && read_dump(p, d)) dumps.push_back(d);
    };
    take(root);
    for (const auto& entry : fs::directory_iterator(root, ec))
        if (entry.is_directory()) take(entry.path());
    std::sort(dumps.begin(), dumps.end(), [](const Dump& x, const Dump& y) { return x.frame < y.frame; });
    printf(" %zu dump(s) in %s, the eye read through %s\n", dumps.size(), dir,
           viewOverride == DXGI_FORMAT_R8G8B8A8_UNORM ? "a gamma UNORM view (SQVFR_PACED_DUMP_VIEW)"
           : viewOverride != DXGI_FORMAT_UNKNOWN      ? "an sRGB view (SQVFR_PACED_DUMP_VIEW)"
                                                      : "the dump's view, else sRGB (ACE's chains)");
    if (const char* sw = std::getenv("SQVFR_PACED_DUMP_DARK")) {
        std::istringstream in(sw);
        for (std::string item; std::getline(in, item, ';');) {
            float f = 0, l = 0;
            if (std::sscanf(item.c_str(), "%f,%f", &f, &l) == 2) sweep.push_back({f, l});
        }
    }
    const auto in_row = [](const Dump& x, const Dump& y) {
        return y.frame == x.frame + 1 && at_word(y, 0, "before") == at_word(x, 0, "time");
    };
    int pairs = 0;
    for (size_t i = 1; i < dumps.size(); ++i) {
        const Dump &a = dumps[i - 1], &b = dumps[i];
        if (!in_row(a, b)) continue;  // (in a row only)
        const Dump* z = i >= 2 && in_row(dumps[i - 2], a) ? &dumps[i - 2] : nullptr;
        replay(z, a, b, eye, out, hasBox ? &box : nullptr);
        ++pairs;
    }
    char what[200];
    std::snprintf(what, sizeof(what), "%s gate pairs: two game frames in a row %d -> %s", kReplayName, pairs,
                  pairs > 0 ? "PASS" : "CHECK (none: each dump alone)");
    check(pairs > 0, what);
    if (hasBox) {  // (the dark check's control over the dumps: off further off in the box in at least one pair)
        std::snprintf(what, sizeof(what),
                      "%s gate dark control: the switch off further off in the box in %d of %d pairs -> %s",
                      kReplayName, darkBetter, darkPairs, darkBetter > 0 ? "FAIL as it must" : "CHECK (no worse off)");
        check(darkBetter > 0, what);
    } else {  // (without a box the dark rung can't tell on from off: said, not passed)
        std::snprintf(what, sizeof(what), "%s gate dark control not run: no SQVFR_PACED_DUMP_BOX -> CHECK",
                      kReplayName);
        check(false, what);
    }
    return test_result();
}
