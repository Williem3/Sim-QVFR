// Assetto Corsa's mod 0.9.7, frame generation's inputs, their pure parts and their draws on WARP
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
        // 1.4 m ahead but 1.0 m to the right: outside the box's side (0.9 m).
        s.px = static_cast<uint32_t>(((1.0 / 1.4) - L) / (R - L) * geo.w);
        s.depth = raw_depth(1.4);
        check(fgen_point(geo, s, x, y, d) && close_to(x, 1.0, 0.01) && fgen_class(geo, s) == FgenClass::World,
              "1.4 m ahead, 1.0 m right: the world");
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
        for (int i = 0; i < 600; ++i)  // the world: the vectors predict 90%, zero vectors 20%
            fgen_fit_add(g.fit, geo, sample(40, 1.0f, i % 10 ? 1.02f : 1.5f, i % 5 ? 1.6f : 1.0f, 4.0f));
        for (int i = 0; i < 100; ++i)  // the cockpit: the vectors predict 95%
            fgen_fit_add(g.fit, geo, sample(0.7, 0.5f, i % 20 ? 0.51f : 0.9f, 0.5f, 0.2f));
        bool pass = false, control = false;
        const std::string line = fgen_gate_vectors(g, pass), cline = fgen_gate_vectors_control(g, control);
        std::printf("    %s\n    %s\n", line.c_str(), cline.c_str());
        check(
            pass &&
                line.find("ac gate fg-vectors: world_fit=90.0 cockpit_fit=95.0 fresh=99.0 views=4 refused=12 ") == 0 &&
                line.find("-> PASS") != std::string::npos,
            "fg-vectors: vectors that fit pass, with their numbers as name=value tokens");
        check(control && cline.find("ac gate fg-vectors control: world_fit=20.0 ") == 0 &&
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
        fgen_gate_vectors_control(same, control);
        check(!control, "control: zero vectors as good: CHECK, not a failure as it must");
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
        const std::string m = fgen_gate_masks(false, "why", pass);
        check(
            pass &&
                m.find(
                    "ac gate fg-masks: ui=0 reactive=0 glass=0 (no UI mask: why; reactive and glass masks not built") ==
                    0,
            "fg-masks: ui=0, the masks not built said in the line");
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
        const uint32_t gx = 16, gy = 12, sx = W / gx, sy = H / gy;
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
                  fgen_pct(withVectors.worldZeroFit, withVectors.worldJudged) < 50 &&
                  fgen_pct(withVectors.moving, withVectors.judged) > 99 && withZero.moving == 0,
              what);
    }
    return test_result();
}
