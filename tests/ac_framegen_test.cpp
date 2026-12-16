// Assetto Corsa's mod 0.9.8, frame generation's inputs, their pure parts and their draws on WARP
// (src/games/ac/mod_fgen_logic.h, mod_fgen_draw.h): the head box's key; cbCamera's convention read from a projection
// stored as the game stores it (and its controls: stored as the helper's, w = z, no projection); the depth terms from
// near and far against the projection's own; the focus view's remap as the helper's postProjection against the twins'
// remap (the pixel the focus view draws an eye point at); the sample-0 depth copy's texels against the multisampled
// depth (only the rects written) and the caller's state unchanged; the luminance copy; the check's grid on a known shift
// (vectors predict, zero vectors don't); the gate's maths with its control (vectors that fit, no motion, zero vectors as
// good), fg-on and fg-masks.
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "games/ac/mod_fgen_draw.h"
#include "games/ac/mod_fgen_logic.h"
#include "games/ac/mod_w2_logic.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;

namespace {

// The game's projection for tangent edges L, R, U, D, near n, far f, stored as cbCamera stores it: floats 4j..4j+3 the
// coefficients of clip output j, a right-handed view (w = -z).
void ac_projection(double L, double R, double U, double D, double n, double f, float (&m)[16]) {
    for (float& x : m)
        x = 0;
    const double A = f / (f - n), B = -n * f / (f - n);
    m[0] = static_cast<float>(2 / (R - L));
    m[2] = static_cast<float>((R + L) / (R - L));
    m[5] = static_cast<float>(2 / (U - D));
    m[6] = static_cast<float>((U + D) / (U - D));
    m[10] = static_cast<float>(-A);
    m[11] = static_cast<float>(B);
    m[14] = -1;
}

void transpose(const float (&a)[16], float (&b)[16]) {
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            b[c * 4 + r] = a[r * 4 + c];
}

std::vector<uint8_t> compile(const char* src, const char* entry, const char* profile) {
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(src, std::strlen(src), "t", nullptr, nullptr, entry, profile, 0, 0, &code, &errors))) {
        if (errors)
            std::printf("%s\n", static_cast<const char*>(errors->GetBufferPointer()));
        return {};
    }
    const auto* b = static_cast<const uint8_t*>(code->GetBufferPointer());
    return {b, b + code->GetBufferSize()};
}

// Per-sample patterns: the depth's sample s at texel q, and the colour's.
constexpr char kFill[] = R"(
float4 VS(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float PsDepth(float4 p : SV_Position, uint s : SV_SampleIndex) : SV_Depth {
    int2 q = int2(p.xy);
    return ((q.x * 13 + q.y * 7) % 97) / 200.0 + s * 0.25;
}
float g(float2 q) { return 0.5 + 0.4 * sin(q.x * 0.7) * cos(q.y * 0.5); }
cbuffer K : register(b0) { float4 shift; };
// 0.9.9: a HUD-like draw over the eye (96 wide): alpha 1 over eye x < 40, 0.5 over 40..60, 0 beyond (by its texture
// coordinate, so a viewport mapped elsewhere draws the same eye pixels).
struct U { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
U VsUv(uint id : SV_VertexID) {
    U o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float4 PsHud(U u) : SV_Target {
    float x = u.uv.x * 96;
    return float4(1, 0.2, 0.8, x < 40 ? 1.0 : x < 60 ? 0.5 : 0.0);
}
float4 PsColour(float4 p : SV_Position, uint s : SV_SampleIndex) : SV_Target {
    float2 q = floor(p.xy) - shift.xy;
    float v = g(q) + s * 3.0;  // (only sample 0 is the pattern)
    return float4(v, v, v, 1);
}
)";

float pattern_depth(uint32_t x, uint32_t y) {
    return static_cast<float>((x * 13 + y * 7) % 97) / 200.0f;
}
float pattern_g(float x, float y) {
    return 0.5f + 0.4f * std::sin(x * 0.7f) * std::cos(y * 0.5f);
}

template <class T>
std::vector<T> read_texture(ID3D11Device* d, ID3D11DeviceContext* c, ID3D11Texture2D* t, uint32_t channels) {
    D3D11_TEXTURE2D_DESC td = {};
    t->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> s;
    std::vector<T> out;
    if (FAILED(d->CreateTexture2D(&td, nullptr, &s)))
        return out;
    c->CopyResource(s.Get(), t);
    D3D11_MAPPED_SUBRESOURCE m = {};
    if (FAILED(c->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return out;
    out.resize(static_cast<size_t>(td.Width) * td.Height * channels);
    for (uint32_t y = 0; y < td.Height; ++y)
        std::memcpy(out.data() + static_cast<size_t>(y) * td.Width * channels,
                    static_cast<const uint8_t*>(m.pData) + y * m.RowPitch, sizeof(T) * td.Width * channels);
    c->Unmap(s.Get(), 0);
    return out;
}

float half_to_float(uint16_t h) {
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? std::ldexp(static_cast<float>(m), -24)
                     : std::ldexp(static_cast<float>(m | 1024), static_cast<int>(e) - 25);
    return s ? -v : v;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    using namespace acmod;
    char what[512];

    // ---- The head box's key ----
    {
        float b[6] = {};
        check(fgen_parse_box("0.9,0.9,1,0.5,1.5,0.6", b) && b[0] == 0.9f && b[4] == 1.5f && b[5] == 0.6f,
              "ac_fg_box: six metres read");
        check(fgen_parse_box(" 1 , 2,3,4,5 ,6", b) && b[1] == 2.0f, "ac_fg_box: spaces around the commas");
        check(!fgen_parse_box("1,2,3,4,5", b) && !fgen_parse_box("1,2,3,4,5,6,7", b) &&
                  !fgen_parse_box("1,2,x,4,5,6", b) && !fgen_parse_box("1,2,-3,4,5,6", b) &&
                  !fgen_parse_box("1,2,3,4,5,60", b),
              "ac_fg_box: five, seven, a word, a negative and 60 m refused");
        bool ok = true;
        const std::string bad = "1,2";
        const FgenSettings s = fgen_settings(1, &bad, &ok);
        check(s.on && !ok && !s.boxGiven && s.box[0] == kFgenBoxDefault[0] && s.box[4] == kFgenBoxDefault[4],
              "a bad ac_fg_box: the default box, said as refused");
        check(!fgen_settings(-1, nullptr).on && !fgen_settings(0, nullptr).on, "ac_framegen unset or 0: off");
    }

    // ---- cbCamera's convention ----
    const double L = -1.2, R = 0.9, U = 1.0, D = -1.1;  // a left eye: its outer side wider
    const float n = 0.05f, f = 15000.0f;
    float proj[16];
    ac_projection(L, R, U, D, n, f, proj);
    {
        const FgenConvention c = fgen_convention(proj);
        std::snprintf(what, sizeof(what),
                      "cbCamera as the game stores it (+72 %.5f for a left eye): column-major %d, forward "
                      "%d",
                      proj[2], c.columnMajor ? 1 : 0, c.forward);
        check(c.known && c.columnMajor && c.forward == -1 && proj[2] < 0, what);
        double terms[2];
        check(fgen_depth_terms(n, f, terms) && close_to(terms[0], c.a, 1e-6) && close_to(terms[1], c.b, 1e-6) &&
                  close_to(terms[0], 15000.0 / (15000.0 - 0.05), 1e-9) &&
                  close_to(terms[1], -0.05 * 15000.0 / (15000.0 - 0.05), 1e-9),
              "the depth terms from near and far are the projection's own (a = f/(f-n), b = -n f/(f-n))");
        float t[16];
        transpose(proj, t);
        const FgenConvention r = fgen_convention(t);
        check(r.known && !r.columnMajor && r.forward == -1 && close_to(r.ox, c.ox, 1e-7) && close_to(r.b, c.b, 1e-6),
              "control: the same projection stored as the helper's: row-major, the same terms");
        float lh[16];
        std::memcpy(lh, proj, sizeof(lh));
        lh[2] = -lh[2];
        lh[6] = -lh[6];
        lh[10] = -lh[10];
        lh[14] = 1;
        const FgenConvention z = fgen_convention(lh);
        check(z.known && z.columnMajor && z.forward == 1 && close_to(z.a, c.a, 1e-6), "control: w = z reads forward 1");
        float none[16] = {};
        check(!fgen_convention(none).known && !fgen_depth_terms(0, 100, terms) && !fgen_depth_terms(10, 5, terms),
              "control: an empty projection, near 0, far below near: not settled");
    }

    // ---- The focus view's remap as postProjection, against the twins' ----
    {
        const float W = 400, H = 320;
        const W2Rect full = {0, 0, W, H}, fr = {97.3f, 61.8f, 140.5f, 112.25f}, fv = {408, 0, 280, 224};
        float abcd[4];
        check(w2_remap(full, fr, abcd), "the twins' remap for a focus box off the eye's centre");
        double m[16];
        fgen_post_projection(abcd, m);
        double worst = 0;
        for (int i = 0; i < 50; ++i) {
            // An eye point in clip space (w not 1), through M (row vectors), to its focus pixel.
            const double w = 0.5 + 0.1 * i, ex = -0.9 + 0.037 * i, ey = 0.8 - 0.031 * i;
            const double clip[4] = {ex * w, ey * w, 0.3 * w, w};
            double out[4] = {};
            for (int j = 0; j < 4; ++j)
                for (int k = 0; k < 4; ++k)
                    out[j] += clip[k] * m[k * 4 + j];
            const double nx = out[0] / out[3], ny = out[1] / out[3];
            const double qx = fv.x + (nx + 1) / 2 * fv.w, qy = fv.y + (1 - ny) / 2 * fv.h;
            float tx, ty;
            w2_eye_to_focus(static_cast<float>((ex + 1) / 2 * W), static_cast<float>((1 - ey) / 2 * H), fr, fv, tx, ty);
            worst = std::fmax(worst, std::fmax(std::fabs(qx - tx), std::fabs(qy - ty)));
            worst = std::fmax(worst, std::fabs(out[2] - clip[2]) + std::fabs(out[3] - clip[3]));
        }
        std::snprintf(what, sizeof(what),
                      "postProjection from the twins' remap puts every eye point on the focus pixel the "
                      "twins draw it at (worst %.2e pixels; z and w untouched)",
                      worst);
        check(worst < 1e-3, what);
    }

    // ---- The gate's maths ----
    FgenGeometry geo;
    geo.w = 400;
    geo.h = 320;
    geo.cam = fgen_convention(proj);
    fgen_depth_terms(n, f, geo.terms);
    std::memcpy(geo.box, kFgenBoxDefault, sizeof(geo.box));
    const auto raw_depth = [&](double metres) { return static_cast<float>(geo.terms[0] + geo.terms[1] / metres); };
    {
        // The pixel straight ahead (ndc 0: tangent 0 lies at (0 - L)/(R - L) of the width).
        FgenSample s;
        s.px = static_cast<uint32_t>((0 - L) / (R - L) * geo.w);
        s.py = static_cast<uint32_t>((U - 0) / (U - D) * geo.h);
        s.depth = raw_depth(0.8);
        double x, y, d;
        check(fgen_point(geo, s, x, y, d) && close_to(d, 0.8, 1e-3) && std::fabs(x) < 0.01 && std::fabs(y) < 0.01,
              "a texel's point from its depth: straight ahead at 0.8 m");
        check(fgen_class(geo, s) == FgenClass::Cockpit, "0.8 m ahead: in the head box (cockpit)");
        s.depth = raw_depth(30);
        check(fgen_class(geo, s) == FgenClass::World, "30 m ahead: the world");
        s.depth = 1.0f;
        check(fgen_class(geo, s) == FgenClass::World, "the sky (depth 1): the world");
        // 1.4 m ahead and 1.0 m to the right: inside the box's side since 0.9.11 (1.45 m: the passenger side is the
        // car's own), outside 0.9.10's (0.9 m).
        s.px = static_cast<uint32_t>(((1.0 / 1.4) - L) / (R - L) * geo.w);
        s.depth = raw_depth(1.4);
        check(fgen_point(geo, s, x, y, d) && close_to(x, 1.0, 0.01) && fgen_class(geo, s) == FgenClass::Cockpit,
              "1.4 m ahead, 1.0 m right: the cockpit with the 0.9.11 box (1.45 m to either side)");
        FgenGeometry before = geo;
        std::memcpy(before.box, kFgenBoxBefore, sizeof(before.box));
        check(fgen_class(before, s) == FgenClass::World, "... the world with 0.9.10's box (0.9 m)");
    }
    const auto sample = [&](double metres, float lNow, float lVec, float lZero, float vx) {
        FgenSample s;
        s.px = 200;
        s.py = 160;
        s.depth = raw_depth(metres);
        s.lNow = lNow;
        s.lVec = lVec;
        s.lZero = lZero;
        s.contrast = 0.5f;
        s.vx = vx;
        s.inside = true;
        return s;
    };
    {
        FgenGate g;
        g.live = true;
        g.frames = 1000;
        g.framesAll = 990;
        g.views = 4;
        g.refused = 12;
        g.fit.reads = 20;
        // The world: judged where the two fetches differ (0.9.9): 480 the vectors predict (zero vectors don't), 60 the
        // other way round; the 60 where both fetch about the same aren't judged.
        for (int i = 0; i < 600; ++i)
            fgen_fit_add(g.fit, geo, sample(40, 1.0f, i % 10 ? 1.02f : 1.5f, i % 5 ? 1.6f : 1.0f, 4.0f));
        for (int i = 0; i < 100; ++i)  // the cockpit: the vectors predict all 95 judged (5 fetch the same: not judged)
            fgen_fit_add(g.fit, geo, sample(0.7, 0.5f, i % 20 ? 0.51f : 0.9f, 0.9f, 2.0f));
        bool pass = false, control = false;
        const std::string line = fgen_gate_vectors(g, pass), cline = fgen_gate_vectors_control(g, control);
        std::printf("    %s\n    %s\n", line.c_str(), cline.c_str());
        check(
            pass &&
                line.find("ac gate fg-vectors: world_fit=88.9 cockpit_fit=100.0 fresh=99.0 views=4 refused=12 "
                          "world_judged=540 cockpit_judged=95 moving=100.0 ") == 0 &&
                line.find(" contrasted=700 -> PASS") != std::string::npos,
            "fg-vectors: vectors that fit pass, with their numbers as name=value tokens");
        check(control && cline.find("ac gate fg-vectors control: world_fit=11.1 ") == 0 &&
                  cline.find("fails as it must at 25 or below and 40 under the vectors'") != std::string::npos &&
                  cline.find("-> FAIL as it must") != std::string::npos,
              "its control: zero vectors fail as they must");
        // Zero vectors as good as the vectors: the control can't tell.
        FgenGate same = g;
        same.fit = FgenFitTally();
        same.fit.reads = 5;
        for (int i = 0; i < 300; ++i)
            fgen_fit_add(same.fit, geo, sample(40, 1.0f, 1.0f, 1.0f, 3.0f));
        for (int i = 0; i < 60; ++i)
            fgen_fit_add(same.fit, geo, sample(0.7, 1.0f, 1.0f, 1.0f, 3.0f));
        const std::string sameLine = fgen_gate_vectors(same, pass), sameControl = fgen_gate_vectors_control(same, control);
        check(!control && !pass && same.fit.worldJudged == 0 && sameLine.find("CHECK (0 world texels judged") != std::string::npos,
              ("fg-vectors gate flat motion: moving vectors where both fetches read the same (flat road, sky): not judged, "
               "too few texels, not a pass; its control CHECK, not a failure as it must: " + sameLine + " / " + sameControl)
                  .c_str());
        // A flat picture (no contrast): too few texels, not a pass.
        FgenGate flatGate = g;
        flatGate.fit = FgenFitTally();
        flatGate.fit.reads = 5;
        for (int i = 0; i < 600; ++i) {
            FgenSample fs = sample(40, 1.0f, 1.02f, 1.6f, 4.0f);
            fs.contrast = 0.01f;
            fgen_fit_add(flatGate.fit, geo, fs);
        }
        const std::string flatLine = fgen_gate_vectors(flatGate, pass);
        check(!pass && flatLine.find("contrasted=0 -> CHECK (0 world texels judged") != std::string::npos,
              ("fg-vectors gate flat picture: too few texels, not a pass: " + flatLine).c_str());
        // The vector the best of its 1 pixel neighbours, or not.
        {
            FgenSample b = sample(40, 1.0f, 1.01f, 1.6f, 4.0f);
            b.nearRead = true;
            b.lNear[0] = 1.3f, b.lNear[1] = 0.7f, b.lNear[2] = 1.2f, b.lNear[3] = 0.8f;
            FgenSample o = b;
            o.lVec = 1.08f;
            o.lNear[1] = 1.0f;  // a pixel to the left fits better: the vector a pixel off
            FgenFitTally vb;
            fgen_fit_add(vb, geo, b);
            fgen_fit_add(vb, geo, o);
            check(fgen_vector_best(b) && !fgen_vector_best(o) && vb.worldNear == 2 && vb.worldVecBest == 1,
                  "vec_best: the vector's own fetch the best of it and its 1 pixel neighbours, or a neighbour better");
        }
        // Standing still: both CHECK, the speed measure named.
        FgenGate still = g;
        still.fit = FgenFitTally();
        still.fit.reads = 5;
        for (int i = 0; i < 300; ++i)
            fgen_fit_add(still.fit, geo, sample(40, 1.0f, 1.0f, 1.0f, 0.1f));
        const std::string sl = fgen_gate_vectors(still, pass), sc = fgen_gate_vectors_control(still, control);
        check(!pass && !control && sl.find("CHECK (no motion to judge (moving=0.0") != std::string::npos &&
                  sc.find("CHECK (no motion to judge: moving=0.0") != std::string::npos,
              "a car standing still: both lines CHECK (no motion to judge), the measure named (moving=)");
        // Not live: CHECK with why.
        FgenGate off;
        off.off = "ac_framegen 0";
        check(fgen_gate_vectors(off, pass).find("CHECK (not live: ac_framegen 0") != std::string::npos && !pass,
              "not live: CHECK, saying why");
        // A judged texel needs contrast and to stay on the eye.
        FgenFitTally t;
        FgenSample flat = sample(40, 1.0f, 1.0f, 1.0f, 3.0f);
        flat.contrast = 0.01f;
        FgenSample off2 = sample(40, 1.0f, 1.0f, 1.0f, 3.0f);
        off2.inside = false;
        fgen_fit_add(t, geo, flat);
        fgen_fit_add(t, geo, off2);
        check(t.judged == 0, "a flat texel and one fetched off the eye aren't judged");
    }
    // ---- 0.9.10: where the vectors miss. A "bonnet": world-classed texels 1.8 m ahead (beyond the box's 1.5 m) at the
    // bottom centre that in fact move with the head alone: the vectors and zero vectors miss there, the head-only
    // vector fits. The map shows the misses in its cells, the depth line in 1-2 m, the misses line fit_as_cockpit high;
    // without the patch, near zero. ----
    {
        const uint32_t gx = 48, gy = 32, sx = geo.w / gx, sy = geo.h / gy;
        const auto grid_sample = [&](uint32_t i, uint32_t j, bool withBonnet) {
            const bool bonnet = withBonnet && j >= 24 && i >= 16 && i < 32;  // cells rows 6-7, columns 4-7
            FgenSample s;
            s.px = sx / 2 + i * sx;
            s.py = sy / 2 + j * sy;
            s.gi = i;
            s.gj = j;
            s.depth = raw_depth(bonnet ? 1.8 : 40);
            s.lNow = 1.0f;
            s.contrast = 0.5f;
            s.vx = 4.0f;
            s.inside = true;
            s.nearRead = true;
            for (float& x : s.lNear) x = 2.0f;
            s.headRead = s.worldRead = true;
            s.lZero = 2.5f;
            if (bonnet) {
                s.lVec = 1.5f;    // the world's vector: missed
                s.lHead = 1.01f;  // the head-only vector: fits
                s.hx = 1.0f;
            } else {
                s.lVec = (i + j * gx) % 50 == 0 ? 0.4f : 1.02f;  // 1 in 50 missed, by none of the alternatives
                s.lHead = 2.5f;
                s.hx = 0.0f;
            }
            s.lWorld = s.lVec;
            s.wx = s.vx;  // (the mod's world vector the helper's: they agree on world texels)
            return s;
        };
        FgenGeometry gg = geo;
        gg.gx = gx;
        gg.gy = gy;
        FgenMap with, without;
        for (uint32_t j = 0; j < gy; ++j)
            for (uint32_t i = 0; i < gx; ++i) {
                fgen_map_add(with, gg, grid_sample(i, j, true));
                fgen_map_add(without, gg, grid_sample(i, j, false));
            }
        // A few cockpit texels 0.7 m ahead the vectors miss and the world's vector fits.
        for (int k = 0; k < 20; ++k) {
            FgenSample s = sample(0.7, 1.0f, 1.6f, 2.5f, 3.0f);
            s.worldRead = s.headRead = true;
            s.lWorld = 1.0f;
            s.lHead = 1.6f;
            s.hx = 3.0f;  // (the head-only vector the helper's on a cockpit texel)
            fgen_map_add(with, geo, s);
        }
        with.reads = without.reads = 3;
        const std::vector<std::string> wl = fgen_map_lines(with, geo.box, false, 7),
                                       nl = fgen_map_lines(without, geo.box, false, 7);
        for (const std::string& l : wl) std::printf("    %s\n", l.c_str());
        const auto find_line = [](const std::vector<std::string>& v, const char* start) {
            for (const std::string& l : v)
                if (l.rfind(start, 0) == 0) return l;
            return std::string();
        };
        check(wl.size() == 1 + 16 + 2 + 2 + 1 && wl[0].find("ac fg-vectors map (session 7): ") == 0 &&
                  wl[0].find("head box left 1.45 right 1.45 down 1.00 up 0.50 front 1.50 back 0.60 m (default") !=
                      std::string::npos,
              "the map's lines: a header with the head box, 8 rows a class, the depth and length bands, the misses");
        const std::string row7 = find_line(wl, "ac fg-vectors map world row 7:"),
                          row3 = find_line(wl, "ac fg-vectors map world row 3:");
        const auto cells = [](const std::string& row) {
            std::vector<std::string> out;
            size_t at = row.find(": ");  // (cells after it, one space apart)
            if (at != std::string::npos) ++at;
            while (at != std::string::npos && at + 1 < row.size()) {
                const size_t next = row.find(' ', at + 1);
                out.push_back(row.substr(at + 1, next == std::string::npos ? std::string::npos : next - at - 1));
                at = next;
            }
            return out;
        };
        const std::vector<std::string> c7 = cells(row7);
        bool bonnetCells = c7.size() == kFgenMapX;
        for (size_t k = 0; bonnetCells && k < c7.size(); ++k)
            bonnetCells = (k >= 4 && k < 8) ? c7[k] == "0/0/100/16" : c7[k].find("/100/") == std::string::npos;
        check(bonnetCells,
              ("the map: the bonnet's cells (row 7, columns 4-7) all missed, the head-only vector fits them: " + row7)
                  .c_str());
        check(row3.find("/0/0/") != std::string::npos && row3.find("/100/") == std::string::npos,
              ("the map: a row of world above it fits, no head-only fit: " + row3).c_str());
        const std::string depthW = find_line(wl, "ac fg-vectors depth world");
        check(depthW.find(" 1-2m=0/0/100/128 ") != std::string::npos && depthW.find(" <1m=- ") != std::string::npos,
              ("the depth line: the bonnet's 128 texels in 1-2 m, missed, fit by the head-only vector: " + depthW)
                  .c_str());
        check(find_line(wl, "ac fg-vectors length world").find(" 4-8px=") != std::string::npos,
              "the length line: the texels' 4 pixel vectors in 4-8 px");
        const std::string mw = find_line(wl, "ac fg-vectors misses:"), mn = find_line(nl, "ac fg-vectors misses:");
        const auto value = [](const std::string& l, const char* key) {
            const size_t at = l.find(key);
            return at == std::string::npos ? -1.0 : std::atof(l.c_str() + at + std::strlen(key));
        };
        std::snprintf(what, sizeof(what),
                      "world_missed_fit_as_cockpit: with the bonnet %.1f (high), without %.1f (near zero); "
                      "cockpit_missed_fit_as_world %.1f; world_vec_agree %.1f, cockpit_head_agree %.1f",
                      value(mw, "world_missed_fit_as_cockpit="), value(mn, "world_missed_fit_as_cockpit="),
                      value(mw, "cockpit_missed_fit_as_world="), value(mw, "world_vec_agree="),
                      value(mw, "cockpit_head_agree="));
        check(value(mw, "world_missed_fit_as_cockpit=") > 75 && value(mn, "world_missed_fit_as_cockpit=") < 5 &&
                  value(mw, "cockpit_missed_fit_as_world=") > 99 && value(mw, "world_vec_agree=") > 99 &&
                  value(mw, "cockpit_head_agree=") > 99,
              what);
        // The control: the gate's own lines don't move with the map (fgen_fit_add's tally as before).
        FgenFitTally t1, t2;
        for (uint32_t j = 0; j < gy; ++j)
            for (uint32_t i = 0; i < gx; ++i) {
                FgenSample a = grid_sample(i, j, true), b = a;
                b.headRead = b.worldRead = false;
                b.lHead = b.lWorld = 0;
                fgen_fit_add(t1, geo, a);
                fgen_fit_add(t2, geo, b);
            }
        check(t1.worldJudged == t2.worldJudged && t1.worldFit == t2.worldFit && t1.worldZeroFit == t2.worldZeroFit &&
                  t1.worldJudged == with.miss[0].missed + (t1.worldFit),
              "the gate's tally the same with or without the alternatives read; the map's world texels the gate's");
    }
    {
        FgenAsks a;
        a.asked = 1000;
        a.generated = 980;
        a.refusedFrames = 30;
        bool pass = false;
        const std::string on = fgen_gate_on(a, true, pass);
        std::printf("    %s\n", on.c_str());
        check(pass && on.find("ac gate fg-on: generated=980 asked=1000 stale=2.0 ") == 0, "fg-on: 2% stale passes");
        a.generated = 900;
        fgen_gate_on(a, true, pass);
        check(!pass, "fg-on: 10% stale: CHECK");
        a = FgenAsks();
        check(fgen_gate_on(a, true, pass).find("frame generation never asked") != std::string::npos && !pass,
              "fg-on: never asked: CHECK, naming the core's key");
        // 0.9.9, the UI mask's states: the HUD's as the probe read them pass; a colour not blended by its alpha, a depth
        // test, a UAV don't.
        FgenUiState hud;
        hud.blendSet = hud.blendEnable = true;
        hud.src = 5;
        hud.dst = 6;
        hud.depthSet = true;
        hud.depthEnable = false;
        std::string why;
        check(fgen_ui_state_ok(hud, why) && why.empty(), "UI mask: the HUD's states (SRC_ALPHA / INV_SRC_ALPHA, no depth)");
        FgenUiState opaque = hud, tested = hud, uav = hud, noDepthState = hud;
        opaque.blendEnable = false;
        tested.depthEnable = true;
        uav.uav = true;
        noDepthState.depthSet = false;  // (the default state tests depth)
        check(!fgen_ui_state_ok(opaque, why) && why.find("isn't blended by its own alpha") != std::string::npos &&
                  !fgen_ui_state_ok(tested, why) && why.find("depth or stencil tested") != std::string::npos &&
                  !fgen_ui_state_ok(uav, why) && why.find("UAV") != std::string::npos &&
                  !fgen_ui_state_ok(noDepthState, why),
              "UI mask: an opaque draw, a depth-tested one, one with a UAV, the default depth state: not redrawn, why said");
        // The gate: off, no HUD, a mask that agrees, one that doesn't, frames missed; the control.
        FgenUiGate off;
        off.off = "ac_fg_ui_mask 0 (ini only)";
        const std::string mo = fgen_gate_masks(off, pass);
        check(pass && mo.find("ac gate fg-masks: ui=0 ui_frames=0 ui_missed=0 ") == 0 &&
                  mo.find("reactive=0 glass=0 (no UI mask: ac_fg_ui_mask 0 (ini only); reactive and glass masks not "
                          "built") != std::string::npos,
              ("fg-masks: off, why said, PASS: " + mo).c_str());
        FgenUiGate none;
        none.on = true;
        const std::string mn = fgen_gate_masks(none, pass);
        bool control = true;
        const std::string mnc = fgen_gate_masks_control(none, control);
        check(pass && mn.find("no HUD drawn this session") != std::string::npos && !control &&
                  mnc.find("CHECK (no UI mask this session") != std::string::npos,
              ("fg-masks: a session without a HUD says so and passes; its control CHECK: " + mn + " / " + mnc).c_str());
        FgenUiGate ui;
        ui.on = ui.learned = true;
        ui.frames = 1000;
        ui.made = 990;
        ui.missed = 10;
        ui.t.reads = 10;
        for (int i = 0; i < 15000; ++i) {  // 8% UI, all of it drawn over the picture; the focus view's alike
            FgenUiSample x;
            const bool in = i % 100 < 8;
            x.cover = in ? 1.0f : 0.0f;
            x.diff = in ? 0.3f : 0.0f;
            x.mag = 0.6f;
            x.coverFocus = x.coverEyeAt = in ? 1.0f : 0.0f;
            fgen_ui_add(ui.t, x);
        }
        const std::string mu = fgen_gate_masks(ui, pass), muc = fgen_gate_masks_control(ui, control);
        std::printf("    %s\n    %s\n", mu.c_str(), muc.c_str());
        check(pass && mu.find("ac gate fg-masks: ui=1 ui_frames=990 ui_missed=10 ui_cover=8.00 ui_cover_focus=8.00 "
                              "ui_agree=100.0 ui_focus_agree=100.0 ui_judged=1200 reactive=0 glass=0") == 0 &&
                  control && muc.find("-> FAIL as it must") != std::string::npos,
              "fg-masks: a mask that agrees with the picture passes, its control (taken as empty) fails as it must");
        FgenUiGate bad = ui;
        bad.t = FgenUiTally();
        bad.t.reads = 10;
        for (int i = 0; i < 15000; ++i) {  // the mask off by a block: half its UI where the picture didn't change
            FgenUiSample x;
            x.cover = i % 100 < 8 ? 1.0f : 0.0f;
            x.diff = i % 100 >= 4 && i % 100 < 12 ? 0.3f : 0.0f;
            x.mag = 0.6f;
            fgen_ui_add(bad.t, x);
        }
        bad.missed = 100;
        const std::string mb = fgen_gate_masks(bad, pass);
        check(!pass && mb.find("ui_agree below 70") != std::string::npos &&
                  mb.find("the HUD not recognised in 10.0% of frames") != std::string::npos,
              ("fg-masks: a mask off the picture and frames missed: CHECK, both said: " + mb).c_str());
    }

    // ---- The draws on WARP ----
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> c;
    check(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                      nullptr, &c)),
          "a WARP device");
    if (!device)
        return test_result();
    const UINT W = 96, H = 64, RW = 160;  // the widened target: the eye 96 wide, the room to 160
    FgenDraw draw;
    check(draw.tools(device.Get()) && draw.can_check(), "the depth copy's, the luminance's and the check's shaders");
    const auto vs = compile(kFill, "VS", "vs_5_0"), pd = compile(kFill, "PsDepth", "ps_5_0"),
               pc = compile(kFill, "PsColour", "ps_5_0");
    ComPtr<ID3D11VertexShader> fillVs;
    ComPtr<ID3D11PixelShader> fillDepth, fillColour;
    ComPtr<ID3D11Texture2D> msDepth, msColour, copy, luma;
    ComPtr<ID3D11DepthStencilView> dsv;
    ComPtr<ID3D11RenderTargetView> colourRtv, copyRtv, lumaRtv;
    ComPtr<ID3D11ShaderResourceView> depthSrv, colourSrv, lumaSrv;
    ComPtr<ID3D11DepthStencilState> always;
    ComPtr<ID3D11Buffer> shiftCb;
    {
        D3D11_TEXTURE2D_DESC td = {RW,
                                   H,
                                   1,
                                   1,
                                   DXGI_FORMAT_R32_TYPELESS,
                                   {4, 0},
                                   D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE,
                                   0,
                                   0};
        bool ok = !vs.empty() && !pd.empty() && !pc.empty() &&
                  SUCCEEDED(device->CreateVertexShader(vs.data(), vs.size(), nullptr, &fillVs)) &&
                  SUCCEEDED(device->CreatePixelShader(pd.data(), pd.size(), nullptr, &fillDepth)) &&
                  SUCCEEDED(device->CreatePixelShader(pc.data(), pc.size(), nullptr, &fillColour)) &&
                  SUCCEEDED(device->CreateTexture2D(&td, nullptr, &msDepth));
        D3D11_DEPTH_STENCIL_VIEW_DESC dd = {};
        dd.Format = DXGI_FORMAT_D32_FLOAT;
        dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = DXGI_FORMAT_R32_FLOAT;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
        ok = ok && SUCCEEDED(device->CreateDepthStencilView(msDepth.Get(), &dd, &dsv)) &&
             SUCCEEDED(device->CreateShaderResourceView(msDepth.Get(), &sd, &depthSrv));
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ok = ok && SUCCEEDED(device->CreateTexture2D(&td, nullptr, &msColour)) &&
             SUCCEEDED(device->CreateRenderTargetView(msColour.Get(), nullptr, &colourRtv)) &&
             SUCCEEDED(device->CreateShaderResourceView(msColour.Get(), nullptr, &colourSrv));
        D3D11_TEXTURE2D_DESC cd = {RW,
                                   H,
                                   1,
                                   1,
                                   DXGI_FORMAT_R32_FLOAT,
                                   {1, 0},
                                   D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                                   0,
                                   0};
        ok = ok && SUCCEEDED(device->CreateTexture2D(&cd, nullptr, &copy)) &&
             SUCCEEDED(device->CreateRenderTargetView(copy.Get(), nullptr, &copyRtv));
        cd.Width = W;
        cd.Format = DXGI_FORMAT_R16_FLOAT;
        ok = ok && SUCCEEDED(device->CreateTexture2D(&cd, nullptr, &luma)) &&
             SUCCEEDED(device->CreateRenderTargetView(luma.Get(), nullptr, &lumaRtv)) &&
             SUCCEEDED(device->CreateShaderResourceView(luma.Get(), nullptr, &lumaSrv));
        D3D11_DEPTH_STENCIL_DESC ds = {};
        ds.DepthEnable = TRUE;
        ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        ds.DepthFunc = D3D11_COMPARISON_ALWAYS;
        const D3D11_BUFFER_DESC bd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        ok = ok && SUCCEEDED(device->CreateDepthStencilState(&ds, &always)) &&
             SUCCEEDED(device->CreateBuffer(&bd, nullptr, &shiftCb));
        check(ok, "the test's multisampled depth and colour, the copy targets");
        if (!ok)
            return test_result();
    }
    // The game's frame: every sample its own depth and colour (sample 0 the pattern), the colour shifted by (3, -2).
    const auto fill = [&](float sx, float sy) {
        const float shift[4] = {sx, sy, 0, 0};
        c->UpdateSubresource(shiftCb.Get(), 0, nullptr, shift, 0, 0);
        ID3D11RenderTargetView* r = colourRtv.Get();
        c->OMSetRenderTargets(1, &r, dsv.Get());
        c->OMSetDepthStencilState(always.Get(), 0);
        c->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
        c->RSSetState(nullptr);
        const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(RW), static_cast<float>(H), 0, 1};
        c->RSSetViewports(1, &vp);
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->VSSetShader(fillVs.Get(), nullptr, 0);
        c->PSSetShader(fillDepth.Get(), nullptr, 0);
        c->Draw(3, 0);
        c->PSSetShader(fillColour.Get(), nullptr, 0);
        c->PSSetConstantBuffers(0, 1, shiftCb.GetAddressOf());
        c->OMSetRenderTargets(1, &r, nullptr);  // (the colour alone: the depth keeps its pattern)
        c->Draw(3, 0);
        c->OMSetRenderTargets(0, nullptr, nullptr);
    };
    fill(3, -2);
    // The caller's state the copy must put back: a game's pass bound (its target, viewports, blend, shaders).
    ComPtr<ID3D11BlendState> blend;
    ComPtr<ID3D11RasterizerState> raster;
    ComPtr<ID3D11Predicate> predicate;
    {
        D3D11_BLEND_DESC bd = {};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = 0x7;
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_FRONT;
        rd.ScissorEnable = TRUE;
        const D3D11_QUERY_DESC qd = {D3D11_QUERY_OCCLUSION_PREDICATE, 0};
        check(SUCCEEDED(device->CreateBlendState(&bd, &blend)) &&
                  SUCCEEDED(device->CreateRasterizerState(&rd, &raster)) &&
                  SUCCEEDED(device->CreatePredicate(&qd, &predicate)),
              "the caller's states");
    }
    const float factor[4] = {0.1f, 0.2f, 0.3f, 0.4f};
    const D3D11_VIEWPORT gameVp[2] = {{1, 2, 50, 40, 0.1f, 0.9f}, {60, 0, 30, 20, 0, 1}};
    const D3D11_RECT gameScissor = {3, 4, 50, 60};
    const auto bind_game = [&]() {
        ID3D11RenderTargetView* r = lumaRtv.Get();
        c->OMSetRenderTargets(1, &r, nullptr);
        c->OMSetBlendState(blend.Get(), factor, 0x0f0f0f0fu);
        c->RSSetState(raster.Get());
        c->RSSetViewports(2, gameVp);
        c->RSSetScissorRects(1, &gameScissor);
        c->VSSetShader(fillVs.Get(), nullptr, 0);
        c->PSSetShader(fillColour.Get(), nullptr, 0);
        c->PSSetShaderResources(0, 1,
                                lumaSrv.GetAddressOf());  // (unbound by the target above: nulls it, as a game's would)
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_LINELIST);
        c->SetPredication(predicate.Get(), TRUE);
    };
    const auto state_same = [&]() {
        ID3D11RenderTargetView* r = nullptr;
        c->OMGetRenderTargets(1, &r, nullptr);
        ID3D11BlendState* b = nullptr;
        float fa[4] = {};
        UINT mask = 0;
        c->OMGetBlendState(&b, fa, &mask);
        ID3D11RasterizerState* rs = nullptr;
        c->RSGetState(&rs);
        D3D11_VIEWPORT vps[4] = {};
        UINT nv = 4;
        c->RSGetViewports(&nv, vps);
        D3D11_RECT sc[4] = {};
        UINT ns = 4;
        c->RSGetScissorRects(&ns, sc);
        ID3D11VertexShader* v = nullptr;
        c->VSGetShader(&v, nullptr, nullptr);
        ID3D11PixelShader* p = nullptr;
        c->PSGetShader(&p, nullptr, nullptr);
        D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
        c->IAGetPrimitiveTopology(&topo);
        ID3D11Predicate* pr = nullptr;
        BOOL pv = FALSE;
        c->GetPredication(&pr, &pv);
        const bool same = r == lumaRtv.Get() && b == blend.Get() && std::memcmp(fa, factor, sizeof(fa)) == 0 &&
                          mask == 0x0f0f0f0fu && rs == raster.Get() && nv == 2 &&
                          std::memcmp(vps, gameVp, sizeof(gameVp)) == 0 && ns == 1 && sc[0].left == 3 &&
                          sc[0].bottom == 60 && v == fillVs.Get() && p == fillColour.Get() &&
                          topo == D3D11_PRIMITIVE_TOPOLOGY_LINELIST && pr == predicate.Get() && pv == TRUE;
        for (IUnknown* u : std::initializer_list<IUnknown*>{r, b, rs, v, p, pr})
            if (u)
                u->Release();
        return same;
    };
    // The depth copy: the eye's rect and a focus rect in the room; everything else left as cleared (-1).
    {
        const float clearTo[4] = {-1, -1, -1, -1};
        c->ClearRenderTargetView(copyRtv.Get(), clearTo);
        bind_game();
        const int32_t rects[2][4] = {{0, 0, static_cast<int32_t>(W), static_cast<int32_t>(H)}, {104, 0, 40, 32}};
        const bool drew = draw.depth_copy(c.Get(), depthSrv.Get(), copyRtv.Get(), rects, 2);
        check(drew && state_same(),
              "the depth copy drew, and the caller's state is as it was (targets, blend, rasterizer, "
              "two viewports, scissor, shaders, topology, the predicate)");
        c->SetPredication(nullptr, FALSE);
        const std::vector<float> px = read_texture<float>(device.Get(), c.Get(), copy.Get(), 1);
        size_t wrong = 0, written = 0, outside = 0;
        for (uint32_t y = 0; y < H && !px.empty(); ++y)
            for (uint32_t x = 0; x < RW; ++x) {
                const bool in = (x < W) || (x >= 104 && x < 144 && y < 32);
                const float v = px[static_cast<size_t>(y) * RW + x];
                if (in) {
                    ++written;
                    wrong += std::fabs(v - pattern_depth(x, y)) > 1e-6f;
                } else {
                    outside += v != -1.0f;
                }
            }
        std::snprintf(what, sizeof(what),
                      "the depth copy: sample 0 texel for texel over both rects (%zu of %zu wrong), "
                      "nothing written outside them (%zu)",
                      wrong, written, outside);
        check(!px.empty() && written == W * H + 40 * 32 && wrong == 0 && outside == 0, what);
    }
    // The luminance copy (sample 0 only) and the check's grid on the shift (3, -2): a point now at p was at p - (3, -2).
    {
        const int32_t eye[4] = {0, 0, static_cast<int32_t>(W), static_cast<int32_t>(H)};
        fill(0, 0);  // the frame before: unshifted
        bind_game();
        check(draw.luma_copy(c.Get(), colourSrv.Get(), lumaRtv.Get(), eye) && state_same(),
              "the luminance copy drew, the caller's state as it was");
        c->SetPredication(nullptr, FALSE);
        c->OMSetRenderTargets(0, nullptr, nullptr);
        const std::vector<uint16_t> lp = read_texture<uint16_t>(device.Get(), c.Get(), luma.Get(), 1);
        double worst = 0;
        for (uint32_t y = 0; y < H && !lp.empty(); ++y)
            for (uint32_t x = 0; x < W; ++x)
                worst = std::fmax(worst, std::fabs(half_to_float(lp[static_cast<size_t>(y) * W + x]) -
                                                   pattern_g(static_cast<float>(x), static_cast<float>(y))));
        std::snprintf(what, sizeof(what), "the luminance copy is sample 0's (worst %.4f)", worst);
        check(!lp.empty() && worst < 2e-3, what);
        fill(3, -2);  // this frame
        // The vectors (-3, +2) everywhere, the depth a far wall.
        ComPtr<ID3D11Texture2D> motion, depth;
        ComPtr<ID3D11ShaderResourceView> motionSrv, depthSrv2, zeroSrv;
        ComPtr<ID3D11Texture2D> zero;
        std::vector<float> mv(static_cast<size_t>(W) * H * 2), dv(static_cast<size_t>(W) * H, 0.99999f),
            zv(static_cast<size_t>(W) * H * 2, 0.0f);
        for (size_t i = 0; i < mv.size(); i += 2) {
            mv[i] = -3;
            mv[i + 1] = 2;
        }
        D3D11_TEXTURE2D_DESC td = {
            W, H, 1, 1, DXGI_FORMAT_R32G32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
        D3D11_SUBRESOURCE_DATA m0 = {mv.data(), W * 8, 0}, z0 = {zv.data(), W * 8, 0}, d0 = {dv.data(), W * 4, 0};
        bool ok = SUCCEEDED(device->CreateTexture2D(&td, &m0, &motion)) &&
                  SUCCEEDED(device->CreateTexture2D(&td, &z0, &zero));
        td.Format = DXGI_FORMAT_R32_FLOAT;
        ok = ok && SUCCEEDED(device->CreateTexture2D(&td, &d0, &depth)) &&
             SUCCEEDED(device->CreateShaderResourceView(motion.Get(), nullptr, &motionSrv)) &&
             SUCCEEDED(device->CreateShaderResourceView(zero.Get(), nullptr, &zeroSrv)) &&
             SUCCEEDED(device->CreateShaderResourceView(depth.Get(), nullptr, &depthSrv2));
        check(ok, "the check's vectors and depth");
        const uint32_t gx = 48, gy = 32, sx = W / gx, sy = H / gy;
        const auto run = [&](ID3D11ShaderResourceView* vectors, FgenFitTally& t) {
            ID3D11Texture2D* staging = draw.fit(c.Get(), colourSrv.Get(), lumaSrv.Get(), vectors, depthSrv2.Get(), gx,
                                                gy, sx / 2, sy / 2, sx, sy, W, H);
            std::vector<FgenSample> s;
            const bool read = FgenDraw::read(c.Get(), staging, gx, gy, sx / 2, sy / 2, sx, sy, s, true);
            FgenGeometry g96 = geo;
            g96.w = W;
            g96.h = H;
            for (const FgenSample& x : s)
                fgen_fit_add(t, g96, x);
            return read && s.size() == static_cast<size_t>(gx) * gy;
        };
        FgenFitTally withVectors, withZero;
        const bool r1 = run(motionSrv.Get(), withVectors), r2 = run(zeroSrv.Get(), withZero);
        std::snprintf(what, sizeof(what),
                      "the check's grid on a known shift: %llu texels judged, the vectors fit %.1f%%, "
                      "zero vectors (the frame before's own texel) %.1f%%; with zero vectors fed in "
                      "both fetches are the same texel (%.1f%%)",
                      static_cast<unsigned long long>(withVectors.judged),
                      fgen_pct(withVectors.worldFit, withVectors.worldJudged),
                      fgen_pct(withVectors.worldZeroFit, withVectors.worldJudged),
                      fgen_pct(withZero.worldFit, withZero.worldJudged));
        check(r1 && r2 && withVectors.judged >= 100 && fgen_pct(withVectors.worldFit, withVectors.worldJudged) > 97 &&
                  fgen_pct(withVectors.worldZeroFit, withVectors.worldJudged) < 5 &&
                  fgen_pct(withVectors.moving, withVectors.judged) > 99 && withZero.moving == 0 &&
                  withZero.worldJudged == 0,
              what);
        // Through the gate: the known shift passes, its control (zero vectors) fails by a wide margin, the vector the best
        // of its 1 pixel neighbours on nearly every judged texel.
        FgenGate kg;
        kg.live = true;
        kg.frames = kg.framesAll = 10;
        kg.views = 4;
        kg.fit = withVectors;
        kg.fit.reads = 1;
        kg.fit.cockpitJudged = kg.fit.cockpitFit = kFgenCockpitMin;  // (no cockpit in this picture)
        kg.fit.cockpitNear = kg.fit.cockpitVecBest = kFgenCockpitMin;
        bool kpass = false, kcontrol = false;
        const std::string kl = fgen_gate_vectors(kg, kpass), kc = fgen_gate_vectors_control(kg, kcontrol);
        std::printf("    %s\n    %s\n", kl.c_str(), kc.c_str());
        check(kpass && kcontrol && withVectors.worldJudged >= kFgenWorldMin &&
                  fgen_pct(withVectors.worldVecBest, withVectors.worldNear) > 90,
              ("fg-vectors gate known shift: PASS, control FAIL as it must: " + kl + " / " + kc).c_str());
        // 0.9.12, the same shift with the upscaler's jitter: the frame before drawn at J0, this frame at J1 (the image
        // moved by each), the vectors still (-3, +2) (they carry no jitter). With the jitters' difference taken out of
        // the fetch the fit is the unjittered one's; without it (0.9.11) it drops; zero vectors still fail.
        {
            const float j0[2] = {0.40f, -0.30f}, j1[2] = {-0.35f, 0.45f};
            const float shift[2] = {j0[0] - j1[0], j0[1] - j1[1]};
            fill(j0[0], j0[1]);
            c->OMSetRenderTargets(0, nullptr, nullptr);
            draw.luma_copy(c.Get(), colourSrv.Get(), lumaRtv.Get(), eye);
            c->OMSetRenderTargets(0, nullptr, nullptr);
            fill(3 + j1[0], -2 + j1[1]);
            const auto runJ = [&](ID3D11ShaderResourceView* vectors, const float* sh, FgenFitTally& t) {
                ID3D11Texture2D* staging = draw.fit(c.Get(), colourSrv.Get(), lumaSrv.Get(), vectors, depthSrv2.Get(),
                                                    gx, gy, sx / 2, sy / 2, sx, sy, W, H, nullptr, nullptr, sh);
                std::vector<FgenSample> s;
                const bool read = FgenDraw::read(c.Get(), staging, gx, gy, sx / 2, sy / 2, sx, sy, s, true);
                FgenGeometry g96 = geo;
                g96.w = W;
                g96.h = H;
                for (const FgenSample& x : s) fgen_fit_add(t, g96, x);
                return read && s.size() == static_cast<size_t>(gx) * gy;
            };
            FgenFitTally taken, ignored, zeroTaken;
            const bool ra = runJ(motionSrv.Get(), shift, taken), rb = runJ(motionSrv.Get(), nullptr, ignored),
                       rc = runJ(zeroSrv.Get(), shift, zeroTaken);
            const double fitTaken = fgen_pct(taken.worldFit, taken.worldJudged),
                         fitIgnored = fgen_pct(ignored.worldFit, ignored.worldJudged),
                         fitPlain = fgen_pct(withVectors.worldFit, withVectors.worldJudged);
            FgenGate jg;
            jg.live = true;
            jg.frames = jg.framesAll = 10;
            jg.views = 4;
            jg.fit = taken;
            jg.fit.reads = 1;
            jg.fit.cockpitJudged = jg.fit.cockpitFit = kFgenCockpitMin;
            jg.fit.cockpitNear = jg.fit.cockpitVecBest = kFgenCockpitMin;
            bool jpass = false, jcontrol = false;
            const std::string jl = fgen_gate_vectors(jg, jpass), jc = fgen_gate_vectors_control(jg, jcontrol);
            std::printf("    jittered: %s\n    jittered: %s\n", jl.c_str(), jc.c_str());
            std::snprintf(what, sizeof(what),
                          "the known shift drawn with jitters (%.2f,%.2f then %.2f,%.2f): the vectors fit %.1f%% with "
                          "the jitters' difference taken out (unjittered %.1f%%), %.1f%% without (0.9.11's fetch); "
                          "zero vectors %.1f%% (%llu, %llu, %llu texels judged)",
                          j0[0], j0[1], j1[0], j1[1], fitTaken, fitPlain, fitIgnored,
                          fgen_pct(zeroTaken.worldFit, zeroTaken.worldJudged),
                          static_cast<unsigned long long>(taken.worldJudged),
                          static_cast<unsigned long long>(ignored.worldJudged),
                          static_cast<unsigned long long>(zeroTaken.worldJudged));
            check(ra && rb && rc && taken.worldJudged >= 100 && fitTaken >= fitPlain - 2.0 &&
                      fitIgnored < fitTaken - 5.0 && jpass && jcontrol,
                  what);
            // (the frames as the checks below expect them: the frame before unshifted, this one at (3, -2))
            fill(0, 0);
            c->OMSetRenderTargets(0, nullptr, nullptr);
            draw.luma_copy(c.Get(), colourSrv.Get(), lumaRtv.Get(), eye);
            c->OMSetRenderTargets(0, nullptr, nullptr);
            fill(3, -2);
        }
        // 0.9.10, the misses' alternatives on the same shift (a point now at p was at p + (-3, 2)): the head-only vector
        // (the vectors minus the frame generation ones) and the world's (two cameras, the depth a plane d metres ahead).
        {
            const auto texture2 = [&](float vx, float vy, ComPtr<ID3D11ShaderResourceView>& srv) {
                std::vector<float> v(static_cast<size_t>(W) * H * 2);
                for (size_t i = 0; i < v.size(); i += 2) {
                    v[i] = vx;
                    v[i + 1] = vy;
                }
                D3D11_TEXTURE2D_DESC d2 = {
                    W, H, 1, 1, DXGI_FORMAT_R32G32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE,
                    0, 0};
                const D3D11_SUBRESOURCE_DATA init = {v.data(), W * 8, 0};
                ComPtr<ID3D11Texture2D> t;
                return SUCCEEDED(device->CreateTexture2D(&d2, &init, &t)) &&
                       SUCCEEDED(device->CreateShaderResourceView(t.Get(), nullptr, &srv));
            };
            const auto depth_at = [&](double metres, ComPtr<ID3D11ShaderResourceView>& srv) {
                std::vector<float> v(static_cast<size_t>(W) * H, raw_depth(metres));
                D3D11_TEXTURE2D_DESC d1 = {
                    W, H, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
                const D3D11_SUBRESOURCE_DATA init = {v.data(), W * 4, 0};
                ComPtr<ID3D11Texture2D> t;
                return SUCCEEDED(device->CreateTexture2D(&d1, &init, &t)) &&
                       SUCCEEDED(device->CreateShaderResourceView(t.Get(), nullptr, &srv));
            };
            // cbCamera as the game stores it (view +0, projection +64, each float4 one output's coefficients) for the eye
            // at (px, py, 0) looking down -z.
            const auto camera = [&](float px, float py, ComPtr<ID3D11Buffer>& b) {
                float cam[80] = {};
                cam[0] = 1, cam[3] = -px;
                cam[5] = 1, cam[7] = -py;
                cam[10] = 1;
                cam[15] = 1;
                std::memcpy(cam + 16, proj, sizeof(proj));
                const D3D11_BUFFER_DESC bd = {320, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
                const D3D11_SUBRESOURCE_DATA init = {cam, 0, 0};
                return SUCCEEDED(device->CreateBuffer(&bd, &init, &b));
            };
            const double sxp = 2.0 / (R - L), syp = 2.0 / (U - D);
            // The camera before, moved so a point d metres ahead was 3 pixels left and 2 lower: right and up by these.
            const auto moved = [&](double d, ComPtr<ID3D11Buffer>& b) {
                return camera(static_cast<float>(3 * d / (W / 2.0 * sxp)), static_cast<float>(2 * d / (H / 2.0 * syp)),
                              b);
            };
            ComPtr<ID3D11ShaderResourceView> wrong, right, at2, at08;
            ComPtr<ID3D11Buffer> camNow, before2, before08;
            const bool made = texture2(-6, 4, wrong) && texture2(-3, 2, right) && depth_at(2.0, at2) &&
                              depth_at(0.8, at08) && camera(0, 0, camNow) && moved(2.0, before2) &&
                              moved(0.8, before08);
            check(made, "the alternatives' inputs: vectors, depths, cameras");
            FgenGeometry g96 = geo;
            g96.w = W;
            g96.h = H;
            g96.gx = gx;
            g96.gy = gy;
            const auto run_alt = [&](ID3D11ShaderResourceView* vectors, ID3D11ShaderResourceView* d,
                                     ID3D11ShaderResourceView* framegen, ID3D11Buffer* before, FgenMap& m,
                                     std::vector<FgenSample>& s) {
                FgenDraw::FitAlt alt;
                alt.framegen = framegen;
                alt.camera = camNow.Get();
                alt.cameraBefore = before;
                alt.terms[0] = geo.terms[0];
                alt.terms[1] = geo.terms[1];
                alt.columnMajor = true;
                bind_game();
                ID3D11Texture2D* staging = draw.fit(c.Get(), colourSrv.Get(), lumaSrv.Get(), vectors, d, gx, gy, sx / 2,
                                                    sy / 2, sx, sy, W, H, nullptr, &alt);
                const bool same = state_same();
                c->SetPredication(nullptr, FALSE);
                const bool read = FgenDraw::read(c.Get(), staging, gx, gy, sx / 2, sy / 2, sx, sy, s, true);
                for (const FgenSample& x : s) fgen_map_add(m, g96, x);
                return same && read && s.size() == static_cast<size_t>(gx) * gy;
            };
            // 1. A world plane at 2 m, the vectors wrong (-6, 4), the frame generation ones (-3, 2): the head-only
            //    vector the true one (-3, 2) and fits where the vectors miss.
            FgenMap m1;
            std::vector<FgenSample> s1;
            const bool r1a = made && run_alt(wrong.Get(), at2.Get(), wrong.Get(), before2.Get(), m1, s1);
            FgenMap m1b;
            std::vector<FgenSample> s1b;
            const bool rh = made && run_alt(wrong.Get(), at2.Get(), right.Get(), before2.Get(), m1b, s1b);
            double hErr = 0, wErr = 0;
            size_t hRead = 0;
            for (const FgenSample& x : s1b)
                if (x.headRead) {
                    ++hRead;
                    hErr = std::fmax(hErr, std::fmax(std::fabs(x.hx - (-3.0)), std::fabs(x.hy - 2.0)));
                }
            for (const FgenSample& x : s1b)
                if (x.worldRead) wErr = std::fmax(wErr, std::fmax(std::fabs(x.wx - (-3.0)), std::fabs(x.wy - 2.0)));
            const FgenMissTally& t1 = m1b.miss[0];
            std::snprintf(what, sizeof(what),
                          "ac_framegen gate fg-alt head: head-only vector (-3, 2) on %zu texels (worst %.4f px), the "
                          "world's from the cameras (worst %.4f px); world missed %llu, fit_as_cockpit %.1f%%; the "
                          "caller's state put back -> %s",
                          hRead, hErr, wErr, static_cast<unsigned long long>(t1.missed),
                          fgen_pct(t1.altFit, t1.altRead),
                          rh && hRead > 1000 && hErr < 1e-3 && wErr < 0.05 && t1.missed > 500 &&
                                  fgen_pct(t1.altFit, t1.altRead) > 97
                              ? "PASS"
                              : "CHECK");
            check(std::string(what).find("-> PASS") != std::string::npos, what);
            // Its control: frame generation vectors equal to the vectors (the head taken as still): the head-only
            // vector is zero and fits nothing the vectors missed.
            const FgenMissTally& t0 = m1.miss[0];
            std::snprintf(what, sizeof(what),
                          "ac_framegen gate fg-alt head control: the head-only vector zero: fit_as_cockpit %.1f%% of "
                          "%llu misses (the pattern matching by chance; fails as it must at %.0f or below) -> %s",
                          fgen_pct(t0.altFit, t0.altRead), static_cast<unsigned long long>(t0.missed), kFgenControlMax,
                          r1a && t0.missed > 500 && fgen_pct(t0.altFit, t0.altRead) <= kFgenControlMax
                              ? "FAIL as it must"
                              : "CHECK");
            check(std::string(what).find("FAIL as it must") != std::string::npos, what);
            // 2. The vectors right: the world's vector agrees with them on world texels.
            FgenMap m2;
            std::vector<FgenSample> s2;
            const bool r2a = made && run_alt(right.Get(), at2.Get(), right.Get(), before2.Get(), m2, s2);
            std::snprintf(what, sizeof(what),
                          "the world's vector against the vectors on world texels: world_vec_agree %.1f%% of %llu",
                          fgen_pct(m2.miss[0].agree, m2.miss[0].agreeRead),
                          static_cast<unsigned long long>(m2.miss[0].agreeRead));
            check(r2a && m2.miss[0].agreeRead > 500 && fgen_pct(m2.miss[0].agree, m2.miss[0].agreeRead) > 99, what);
            // 3. A plane 0.8 m ahead (mostly in the head box: cockpit), the vectors wrong, the cameras moved so the world's
            //    vector is (-3, 2): it fits the cockpit texels the vectors missed.
            FgenMap m3;
            std::vector<FgenSample> s3;
            const bool r3 = made && run_alt(wrong.Get(), at08.Get(), wrong.Get(), before08.Get(), m3, s3);
            const FgenMissTally& t3 = m3.miss[1];
            std::snprintf(what, sizeof(what),
                          "ac_framegen gate fg-alt world: a cockpit plane at 0.8 m: cockpit missed %llu, "
                          "fit_as_world %.1f%% -> %s",
                          static_cast<unsigned long long>(t3.missed), fgen_pct(t3.altFit, t3.altRead),
                          r3 && t3.missed > 500 && fgen_pct(t3.altFit, t3.altRead) > 97 ? "PASS" : "CHECK");
            check(std::string(what).find("-> PASS") != std::string::npos, what);
            // No alternatives handed over: nothing read, the samples as before.
            FgenMap m4;
            std::vector<FgenSample> s4;
            bind_game();
            ID3D11Texture2D* st = draw.fit(c.Get(), colourSrv.Get(), lumaSrv.Get(), wrong.Get(), at2.Get(), gx, gy,
                                           sx / 2, sy / 2, sx, sy, W, H);
            c->SetPredication(nullptr, FALSE);
            FgenDraw::read(c.Get(), st, gx, gy, sx / 2, sy / 2, sx, sy, s4, true);
            size_t anyRead = 0;
            for (const FgenSample& x : s4) anyRead += x.headRead || x.worldRead;
            check(s4.size() == static_cast<size_t>(gx) * gy && anyRead == 0,
                  "no alternatives handed over: none read (the check as 0.9.9's)");
        }
        // A flat picture: nothing to judge, too few texels.
        {
            const float grey[4] = {0.5f, 0.5f, 0.5f, 1};
            c->ClearRenderTargetView(colourRtv.Get(), grey);
            fill(0, 0);
            c->ClearRenderTargetView(colourRtv.Get(), grey);
            c->OMSetRenderTargets(0, nullptr, nullptr);
            const int32_t eye2[4] = {0, 0, static_cast<int32_t>(W), static_cast<int32_t>(H)};
            draw.luma_copy(c.Get(), colourSrv.Get(), lumaRtv.Get(), eye2);
            c->OMSetRenderTargets(0, nullptr, nullptr);
            FgenFitTally flat;
            run(motionSrv.Get(), flat);
            FgenGate fg = kg;
            fg.fit = flat;
            fg.fit.reads = 1;
            bool fpass = true;
            const std::string fl = fgen_gate_vectors(fg, fpass);
            check(!fpass && flat.worldJudged == 0 && fl.find("CHECK (0 world texels judged") != std::string::npos,
                  ("fg-vectors gate flat picture on WARP: too few texels, not a pass: " + fl).c_str());
        }
    }
    // ---- 0.9.9: the UI mask's draws on WARP: the redraw into an A8 coverage (the eye's pass, then a focus pass mapped
    // onto a viewport in the room), the compose into an R8 mask (1 - coverage), the caller's state put back ----
    {
        check(draw.ui_tools(device.Get()) && draw.ui_can_check(), "the UI mask's shaders");
        const auto hp = compile(kFill, "PsHud", "ps_5_0"), hv = compile(kFill, "VsUv", "vs_5_0");
        ComPtr<ID3D11PixelShader> hudPs;
        ComPtr<ID3D11VertexShader> hudVs;
        ComPtr<ID3D11Texture2D> cov, maskTex;
        ComPtr<ID3D11RenderTargetView> covRtv, maskRtv;
        ComPtr<ID3D11ShaderResourceView> covSrv;
        ComPtr<ID3D11RasterizerState> scissorOn;
        const DXGI_FORMAT cf = FgenDraw::ui_coverage_format(device.Get());
        D3D11_TEXTURE2D_DESC td = {RW, H, 1, 1, cf, {1, 0}, D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.ScissorEnable = TRUE;
        rd.DepthClipEnable = TRUE;
        bool ok = !hp.empty() && SUCCEEDED(device->CreatePixelShader(hp.data(), hp.size(), nullptr, &hudPs)) &&
                  !hv.empty() && SUCCEEDED(device->CreateVertexShader(hv.data(), hv.size(), nullptr, &hudVs)) &&
                  SUCCEEDED(device->CreateTexture2D(&td, nullptr, &cov)) &&
                  SUCCEEDED(device->CreateRenderTargetView(cov.Get(), nullptr, &covRtv)) &&
                  SUCCEEDED(device->CreateShaderResourceView(cov.Get(), nullptr, &covSrv)) &&
                  SUCCEEDED(device->CreateRasterizerState(&rd, &scissorOn));
        td.Width = 200;
        td.Height = 64;
        td.Format = DXGI_FORMAT_R8_UNORM;
        ok = ok && SUCCEEDED(device->CreateTexture2D(&td, nullptr, &maskTex)) &&
             SUCCEEDED(device->CreateRenderTargetView(maskTex.Get(), nullptr, &maskRtv));
        check(ok, "the UI mask test's targets");
        // The game's pass: its target, its blend, its HUD shader; the focus pass: the eye's x 0..48 onto 104..200 of the
        // room (twice the density), scissored there.
        bind_game();
        c->SetPredication(nullptr, FALSE);  // (an occlusion predicate never begun: its draws may be skipped)
        c->PSSetShader(hudPs.Get(), nullptr, 0);
        c->VSSetShader(hudVs.Get(), nullptr, 0);
        c->RSSetState(nullptr);  // (the caller's culls front faces: the HUD's pass doesn't)
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const D3D11_VIEWPORT eyeVp = {0, 0, static_cast<float>(W), static_cast<float>(H), 0, 1};
        c->RSSetViewports(1, &eyeVp);
        SqvfrDrawCall call = {};
        call.size = sizeof(call);
        call.entry = SQVFR_D3D11_DRAW;
        call.count = 3;
        FgenDraw::UiFocus focus;
        focus.viewport = {64, 0, 2.0f * W, 2.0f * H, 0, 1};  // (eye x 20..44 onto 104..152)
        focus.scissor = {104, 0, 152, 64};
        focus.raster = scissorOn.Get();
        D3D11_VIEWPORT gameVps[2] = {};
        UINT nGame = 2;
        c->RSGetViewports(&nGame, gameVps);
        const bool drew = draw.ui_redraw(c.Get(), call, covRtv.Get(), true, &focus);
        D3D11_VIEWPORT afterVps[2] = {};
        UINT nAfter = 2;
        c->RSGetViewports(&nAfter, afterVps);
        ID3D11PixelShader* psAfter = nullptr;
        c->PSGetShader(&psAfter, nullptr, nullptr);
        const bool sameState = nAfter == nGame && std::memcmp(afterVps, gameVps, sizeof(D3D11_VIEWPORT) * nGame) == 0 &&
                               psAfter == hudPs.Get();
        if (psAfter)
            psAfter->Release();
        ID3D11VertexShader* vsAfter = nullptr;
        c->VSGetShader(&vsAfter, nullptr, nullptr);
        const bool vsSame = vsAfter == hudVs.Get();
        if (vsAfter)
            vsAfter->Release();
        c->PSSetShader(fillColour.Get(), nullptr, 0);
        c->VSSetShader(fillVs.Get(), nullptr, 0);
        c->RSSetState(raster.Get());
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_LINELIST);
        c->RSSetViewports(2, gameVp);
        c->SetPredication(predicate.Get(), TRUE);
        check(drew && sameState && vsSame && state_same(), "UI redraw: drew, the caller's state as it was");
        c->SetPredication(nullptr, FALSE);
        c->OMSetRenderTargets(0, nullptr, nullptr);
        const std::vector<uint8_t> cp =
            read_texture<uint8_t>(device.Get(), c.Get(), cov.Get(), cf == DXGI_FORMAT_A8_UNORM ? 1 : 4);
        const auto covAt = [&](uint32_t x, uint32_t y) {
            const size_t i = static_cast<size_t>(y) * RW + x;
            return cf == DXGI_FORMAT_A8_UNORM ? cp[i] : cp[i * 4 + 3];
        };
        std::snprintf(what, sizeof(what),
                      "UI redraw: coverage eye x=10 %u, x=50 %u, x=80 %u; focus x=110 "
                      "(eye 23) %u, x=150 (eye 43) %u, x=156 (outside its scissor) %u",
                      cp.empty() ? 999u : covAt(10, 5), cp.empty() ? 999u : covAt(50, 5), cp.empty() ? 999u : covAt(80, 5),
                      cp.empty() ? 999u : covAt(110, 5), cp.empty() ? 999u : covAt(150, 5),
                      cp.empty() ? 999u : covAt(156, 5));
        check(!cp.empty() && covAt(10, 5) == 255 && covAt(50, 5) >= 127 && covAt(50, 5) <= 128 && covAt(80, 5) == 0 &&
                  covAt(110, 5) == 255 && covAt(150, 5) >= 127 && covAt(150, 5) <= 128 && covAt(156, 5) == 0,
              what);
        // The mask: R8 200x64, the eye's coverage (0, 0, 96 x 64) into 0..96 and the focus view's (104, 0, 48 x 64)
        // into 120..168; the rest 1 (no UI).
        FgenDraw::UiRegion regions[2];
        regions[0].coverage = regions[1].coverage = covSrv.Get();
        const float d0[4] = {0, 0, static_cast<float>(W), static_cast<float>(H)}, s0[4] = {0, 0, static_cast<float>(W),
                                                                                       static_cast<float>(H)};
        const float d1[4] = {120, 0, 48, 64}, s1[4] = {104, 0, 48, 64};
        std::memcpy(regions[0].dst, d0, sizeof(d0));
        std::memcpy(regions[0].src, s0, sizeof(s0));
        std::memcpy(regions[1].dst, d1, sizeof(d1));
        std::memcpy(regions[1].src, s1, sizeof(s1));
        bind_game();
        const bool composed = draw.ui_compose(c.Get(), maskRtv.Get(), regions, 2);
        check(composed && state_same(), "UI compose: drew, the caller's state as it was");
        c->SetPredication(nullptr, FALSE);
        c->OMSetRenderTargets(0, nullptr, nullptr);
        const std::vector<uint8_t> mp = read_texture<uint8_t>(device.Get(), c.Get(), maskTex.Get(), 1);
        const auto maskAt = [&](uint32_t x, uint32_t y) { return mp[static_cast<size_t>(y) * 200 + x]; };
        std::snprintf(what, sizeof(what),
                      "UI compose: 1 - coverage laid out as asked: eye x=10 %u, x=50 %u, x=80 %u, focus x=126 (eye 23) "
                      "%u, x=166 %u, outside x=100 %u, x=190 %u",
                      mp.empty() ? 999u : maskAt(10, 5), mp.empty() ? 999u : maskAt(50, 5),
                      mp.empty() ? 999u : maskAt(80, 5), mp.empty() ? 999u : maskAt(126, 5),
                      mp.empty() ? 999u : maskAt(166, 5), mp.empty() ? 999u : maskAt(100, 5),
                      mp.empty() ? 999u : maskAt(190, 5));
        check(!mp.empty() && maskAt(10, 5) == 0 && maskAt(50, 5) >= 127 && maskAt(50, 5) <= 128 &&
                  maskAt(80, 5) == 255 && maskAt(126, 5) == 0 && maskAt(166, 5) >= 127 && maskAt(166, 5) <= 128 &&
                  maskAt(100, 5) == 255 && maskAt(190, 5) == 255,
              what);
    }
    return test_result();
}
