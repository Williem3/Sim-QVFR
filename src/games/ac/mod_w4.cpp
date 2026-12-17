// Assetto Corsa's mod: W4 (mod_w4_logic.h), the focus picture by the game's own post-processing replayed on the focus
// view. Built with the SDK alone.
//
// The frame, on the game's render thread (each eye's post, after each of its draws: draw_call_after):
//  - a draw whose pixel shader is one of the chain's (by its identity, the service's hash; 0.8.0: or by its structure,
//    w4_match; the game's ResolveSubresource of the eye's scene colour before the post seeds the resolve): recorded (its shader, its
//    constant buffers copied, its samplers and shader resources, the slot its input sits in: the output of the pass
//    before; the resolve's: the eye's multisampled scene colour);
//  - after the eye's tone pass: a 2x2 probe draw of the game's own vertex shader and vertices (its interpolants over
//    the eye), then on W0's deferred context, executed with the game's state restored: the resolve's pixel-position
//    twin over the room (the focus view), the brightness pass, the YEBIS input pass and the tone pass, each the game's
//    pixel shader with its recorded state, at the focus view's size, reading the pass before's output; the tone pass's
//    glare, exposure and dither read where the eye reads them (W4's vertex shader gives each interpolant its value at the
//    eye position of each focus pixel, the scene input's the focus picture's own UV). On W3's compare frames the same
//    chain once more over the focus rectangle of the eye's OWN scene at the eye's density (the replay check);
//  - after the eye's final: its probe, then the final pass (its fades) into the eye's W4 focus picture;
//  - xrEndFrame (w2_atlas): each view's focus picture is W4's when its eye's replay ran this frame (else W3's transfer),
//    W3's compares judge it, the replay check against the eye's final, ac_save's failing pairs.
#include "mod_w0.h"

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "mod.hpp"
#include "mod_multi_view.hpp"

namespace acmod {

namespace {

template <class T> void drop(T*& p) {
    if (p)
        p->Release();
    p = nullptr;
}

double w4_ms_since(const LARGE_INTEGER& from) {
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    return static_cast<double>(now.QuadPart - from.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

constexpr uint32_t kW4PixelSlot = 9;    // the pixel twins' constant buffer (mod_main.cpp's kPixelRemapSlot)
constexpr uint64_t kW4SaveFailMax = 3;  // failing compares whose pictures ac_save saves a session
constexpr int32_t kW4Margin = 16;       // the measure's margin round the rectangle (as W3's)
constexpr uint64_t kW4WarmUp = 10;      // a session's first frames: a fall-back there isn't said (the tracker learning)

// W4's own shaders. The vertex shaders' outputs as the game's vertex shaders lay theirs out (one register a semantic,
// float4 so none shares a register): VsPosUv for a pixel shader reading SV_Position then TEXCOORD0 (the resolve, the
// brightness pass), VsTex for TEXCOORD0..4 then SV_Position (YEBIS's: its input pass, tone pass, final). VsTex gives
// each TEXCOORD the focus picture's own UV (M.x 0) or the value the game's vertex shader gives it at the eye position of
// each focus pixel (M.x 1: the probe's affine maps, three texels each), the scene input's (M.y) the focus picture's UV.
// The probes read the game's vertex shader's outputs as it writes them (TEXCOORD0..n-1 at registers 0..n-1, two floats
// each: five interpolation modes keep the compiler from packing two into one register).
constexpr char kW4Shaders[] = R"(
cbuffer V : register(b0) {
    float4 F;  // the part of the eye drawn: eye UV x0, y0, width, height
    float4 M;  // x: 1 the probe's maps; y: the scene input's TEXCOORD (-1 none)
};
Texture2D<float4> P0 : register(t0);
Texture2D<float4> P1 : register(t1);
Texture2D<float4> P2 : register(t2);
void Corner(uint id, out float4 pos, out float2 uv) {
    uv = float2((id << 1) & 2, id & 2);
    pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
struct PosUv { float4 pos : SV_Position; float4 uv : TEXCOORD0; };
PosUv VsPosUv(uint id : SV_VertexID) {
    PosUv o;
    float2 uv;
    Corner(id, o.pos, uv);
    o.uv = float4(uv, 0, 0);
    return o;
}
float4 Map(Texture2D<float4> P, float2 e) {
    float4 a = P.Load(int3(0, 0, 0)), b = P.Load(int3(1, 0, 0)), c = P.Load(int3(0, 1, 0));
    float2 s = (e - 0.25) / 0.5;
    return a + (b - a) * s.x + (c - a) * s.y;
}
struct Tex5 {
    float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3; float4 t4 : TEXCOORD4;
    float4 pos : SV_Position;
};
Tex5 VsTex(uint id : SV_VertexID) {
    Tex5 o;
    float2 uv;
    Corner(id, o.pos, uv);
    float2 t[5] = {uv, uv, uv, uv, uv};
    if (M.x > 0.5) {
        float2 e = F.xy + uv * F.zw;
        float4 a = Map(P0, e), b = Map(P1, e), c = Map(P2, e);
        t[0] = a.xy; t[1] = a.zw; t[2] = b.xy; t[3] = b.zw; t[4] = c.xy;
    }
    int k = (int)round(M.y);
    [unroll] for (int i = 0; i < 5; ++i)
        if (i == k)
            t[i] = uv;
    o.t0 = float4(t[0], 0, 0); o.t1 = float4(t[1], 0, 0); o.t2 = float4(t[2], 0, 0); o.t3 = float4(t[3], 0, 0);
    o.t4 = float4(t[4], 0, 0);
    return o;
}
struct ProbeOut { float4 a : SV_Target0; float4 b : SV_Target1; float4 c : SV_Target2; };
ProbeOut Probe5(linear float2 t0 : TEXCOORD0, noperspective float2 t1 : TEXCOORD1, centroid float2 t2 : TEXCOORD2,
                noperspective centroid float2 t3 : TEXCOORD3, sample float2 t4 : TEXCOORD4) {
    ProbeOut o;
    o.a = float4(t0, t1); o.b = float4(t2, t3); o.c = float4(t4, 0, 0);
    return o;
}
ProbeOut Probe4(linear float2 t0 : TEXCOORD0, noperspective float2 t1 : TEXCOORD1, centroid float2 t2 : TEXCOORD2,
                noperspective centroid float2 t3 : TEXCOORD3) {
    ProbeOut o;
    o.a = float4(t0, t1); o.b = float4(t2, t3); o.c = 0;
    return o;
}
Texture2D<float4> src : register(t0);
float4 Copy(float4 p : SV_Position) : SV_Target { return src.Load(int3(p.xy, 0)); }
// 0.9.13: a replayed pass's screen-space side input over the part of the eye drawn (F), resampled to the replay's size.
SamplerState cropLin : register(s0);
float4 Crop(float4 p : SV_Position, float4 uv : TEXCOORD0) : SV_Target { return src.SampleLevel(cropLin, F.xy + uv.xy * F.zw, 0); }
// 0.8.0: the resolve the game did with ResolveSubresource (a box average of the samples, as W0 does it for the eye's
// part), over the focus view: the target's pixel p averages the samples of the eye's widened multisampled scene colour at
// p + F.xy (the room's focus viewport; the eye's own pixels for the check).
Texture2DMS<float4> msIn : register(t4);
float4 BoxResolve(float4 p : SV_Position) : SV_Target {
    uint w, h, n;
    msIn.GetDimensions(w, h, n);
    int2 q = int2(p.xy + F.xy);
    float4 s = 0;
    for (uint i = 0; i < n; ++i)
        s += msIn.Load(q, i);
    return s / max(n, 1);
}
)";

bool w4_compile(const char* entry, const char* profile, ID3DBlob** out) {
    ID3DBlob* errors = nullptr;
    const HRESULT hr = D3DCompile(kW4Shaders, sizeof(kW4Shaders) - 1, "ac_w4", nullptr, nullptr, entry, profile, 0, 0,
                                  out, &errors);
    drop(errors);
    return SUCCEEDED(hr) && *out;
}

// The 8-bit families' UNORM view (bytes as stored); else the format as it is.
DXGI_FORMAT w4_unorm(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
        default: return f;
    }
}

bool w4_8bit(DXGI_FORMAT f) { return w4_unorm(f) == DXGI_FORMAT_R8G8B8A8_UNORM || w4_unorm(f) == DXGI_FORMAT_B8G8R8A8_UNORM; }

void* resource_of(ID3D11View* v) {
    if (!v)
        return nullptr;
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    if (r)
        r->Release();  // compared only
    return r;
}

}  // namespace

// ---- Settings, the session ----

void W0::configure_w4(const W4Settings& settings) {
    w4Settings_ = settings;
    w4Shaders_ = w4_default_shaders();
    w4ShadersWhy_.clear();
    w4ShadersBad_ = !w4_parse_shaders(settings.shaders, w4Shaders_, &w4ShadersWhy_);
}

void W0::w4_set_live(int on) {
    if (on >= 0)
        w4Live_.store(on != 0);
}

void W0::w4_session_start() {
    w4c_ = w4Since_ = W4Counts();
    w4Judge_ = w4Check_ = W3Compares();
    w4SavedFails_ = 0;
    w4Said_.clear();
    w4Splits_.clear();
    w4ChainText_.clear();
    w4ChainSaid_ = false;
    w4ProbeSaid_[0] = w4ProbeSaid_[1] = false;
    w4ChainEye_ = -1;
    w4ChainFrame_ = UINT64_MAX;
    w4Latest_ = -1;
    w4Reasons_ = W4Reasons();
    w4Proof_ = W4Proof();
    w4LayoutSaid_.clear();
    for (int e = 0; e < 2; ++e) {
        w4ToneDone_[e] = false;
        w4Done_[e] = w4CheckDone_[e] = UINT64_MAX;
        w4Hw_[e] = W4HwResolve();
        w4Why_[e].clear();
        w4WhyFrame_[e] = UINT64_MAX;
        w4DoneSig_[e] = 0;
        w4DoneKnown_[e] = true;
        w4DoneExtras_[e] = false;
        w4DoneHw_[e] = false;
    }
    if (!w4Settings_.on)
        return;
    std::string table;
    for (const W4Shader& s : w4Shaders_)
        table += printf_string("%s%s %s", table.empty() ? "" : ", ", w4_role_name(s.role), w4_name_of(s.hash).c_str());
    log(printf_string(
        "W4 on (ac_w4 1, session %u%s): the focus picture by the game's own post replayed on the focus view: each eye's "
        "post passes recognised by their pixel shaders (%s%s), each replayed at the focus view's size with the constants it "
        "had at the eye's draw, the tone pass reading the eye's own glare, exposure and dither where the eye reads them "
        "(its interpolants probed from the game's own vertex shader), the final with the game's fades; W3's compares "
        "judge it, the replay on the eye's own scene checks it on the compare frames%s; %s; a game ResolveSubresource of "
        "the eye's scene colour before its post taken as the resolve (W4's box average, as the game's); an eye whose "
        "chain can't be replayed takes W3's transfer that frame (each reason counted, its first frame said)",
        sessions_, w4Live_.load() ? "" : ", off live now", table.c_str(),
        w4ShadersBad_ ? printf_string("; ac_w4_shaders refused: %s, the game's kept", w4ShadersWhy_.c_str()).c_str()
                      : (w4Settings_.shaders.empty() ? "" : "; from ac_w4_shaders"),
        settings_.save ? "; ac_save 1: a failing compare's pictures saved (3 a session at most)" : "",
        w4Settings_.structure
            ? printf_string(
                  "passes whose shader isn't a known one recognised by their structure (ac_w4_structure 1: the "
                  "resolve reads the eye's multisampled scene colour with ld2dms into a float target; then each "
                  "full-screen pass of the eye's size reading the chain's latest output: brightness, input, the "
                  "tone pass into 8 bits, the final into the eye's final; up to %d extra per-pixel passes "
                  "between the input and the tone pass replayed in order), such a chain shown only once a "
                  "replay check proves it",
                  kW4MaxExtra)
                  .c_str()
            : "the known shaders only (ac_w4_structure 0)"));
    if (!w2Settings_.on)
        log("W4 (session): ac_w2 is 0: W4 replays the post on W2's focus view, so it is off this session");
}

void W0::w4_drop_pass(W4Pass& p) {
    drop(p.ps);
    drop(p.twin);
    for (ID3D11SamplerState*& s : p.samplers)
        drop(s);
    for (ID3D11ShaderResourceView*& v : p.srvs)
        drop(v);
}

void W0::w4_drop_passes() {
    for (W4Pass& p : w4Pass_) {
        w4_drop_pass(p);
        p = W4Pass();
    }
    w4Chain_ = W4ChainSeen();
}

// The tone pass reads extra pass `from` (-1: the input pass): the extra passes off its path dropped (side passes), the
// rest moved to the first slots in order, their constant buffers' snapshots with them.
void W0::w4_prune_extras(int from) {
    int keep[kW4MaxExtra];
    const int n = w4_extra_path(w4Chain_, from, keep);
    if (n == w4Chain_.extras)
        return;
    for (int k = 0; k < w4Chain_.extras; ++k)
        if (std::find(keep, keep + n, k) == keep + n) {
            w4_drop_pass(w4Pass_[kW4Roles + k]);
            w4Pass_[kW4Roles + k] = W4Pass();
        }
    const int eye = w4ChainEye_;
    const uint32_t snapped = eye >= 0 && eye <= 1 ? w4SnapMask_[eye] : 0;
    uint32_t kept = snapped & ((1u << kW4Roles) - 1);
    for (int i = 0; i < n; ++i) {
        if (keep[i] != i) {  // (keep[i] > i: slot i's pass was dropped)
            std::swap(w4Pass_[kW4Roles + i], w4Pass_[kW4Roles + keep[i]]);
            std::swap(w4Cb_[kW4Roles + i], w4Cb_[kW4Roles + keep[i]]);
            std::swap(w4CbBytes_[kW4Roles + i], w4CbBytes_[kW4Roles + keep[i]]);
            if (eye >= 0 && eye <= 1) std::swap(w4Snap_[eye][kW4Roles + i], w4Snap_[eye][kW4Roles + keep[i]]);
        }
        kept |= (snapped >> (kW4Roles + keep[i]) & 1u) << (kW4Roles + i);
    }
    if (eye >= 0 && eye <= 1) w4SnapMask_[eye] = kept;
    w4_keep_extras(w4Chain_, keep, n);
}

void W0::w4_release() {
    w4_drop_passes();
    for (auto& row : w4Cb_)
        for (ID3D11Buffer*& b : row)
            drop(b);
    std::memset(w4CbBytes_, 0, sizeof(w4CbBytes_));
    const auto img = [](W4Img& i) {
        for (ID3D11ShaderResourceView*& v : i.srv)
            drop(v);
        drop(i.rtv);
        drop(i.tex);
        i = W4Img();
    };
    for (W4Img& i : w4Img_)
        img(i);
    for (W4Img& i : w4ChkImg_)
        img(i);
    for (int e = 0; e < 2; ++e) {
        img(w4Final_[e]);
        img(w4ChkFinal_[e]);
    }
    w4_drop_snaps();
    for (int p = 0; p < 2; ++p)
        for (int k = 0; k < 3; ++k) {
            drop(w4ProbeSrv_[p][k]);
            drop(w4ProbeRtv_[p][k]);
            drop(w4Probe_[p][k]);
        }
    drop(w4VsPosUv_);
    drop(w4VsTex_);
    drop(w4Probe5Ps_);
    drop(w4Probe4Ps_);
    drop(w4CopyPs_);
    drop(w4BoxPs_);
    drop(w4CropPs_);
    for (auto& c : w4Crops_) img(c.second);
    w4Crops_.clear();
    w4CropSaid_.clear();
    drop(w4MsSrv_);
    w4MsSrvFor_ = nullptr;
    w4MsSrvFormat_ = DXGI_FORMAT_UNKNOWN;
    drop(w4VsCb_);
    drop(w4RemapCb_);
    drop(w4Raster_);
    w4ToolsTried_ = w4ToolsOk_ = false;
    for (W3Read& r : w3Reads_) {  // (the saves' copies: W3's reads drop the rest)
        drop(r.saveA);
        drop(r.saveB);
    }
}

void W0::w4_session_end() {
    if (!w4Settings_.on || !w2Settings_.on)
        return;
    if (w4c_.views && settings_.checks) {
        bool pass = false;
        log(w4_verdict(w4_tally(), pass) + " [at the session's end]");
    }
}

void W0::w4_frame_begin() {
    w4_drop_passes();
    w4ChainEye_ = -1;
    w4ChainFrame_ = UINT64_MAX;
    w4ToneDone_[0] = w4ToneDone_[1] = false;
    w4EyeChain_[0] = w4EyeChain_[1] = W4ChainSeen();
    if (w4Settings_.on && w2Settings_.on)
        ++w4c_.frames, ++w4Since_.frames;
}

// ---- The tools ----

bool W0::w4_tools() {
    if (w4ToolsTried_)
        return w4ToolsOk_;
    w4ToolsTried_ = true;
    if (!device_ || !make_check_tools() || !w2_tools())
        return false;
    ID3DBlob *posUv = nullptr, *tex = nullptr, *p5 = nullptr, *p4 = nullptr, *copy = nullptr, *box = nullptr,
             *crop = nullptr;
    bool ok = w4_compile("VsPosUv", "vs_5_0", &posUv) && w4_compile("VsTex", "vs_5_0", &tex) &&
              w4_compile("Probe5", "ps_5_0", &p5) && w4_compile("Probe4", "ps_5_0", &p4) &&
              w4_compile("Copy", "ps_5_0", &copy) && w4_compile("BoxResolve", "ps_5_0", &box) &&
              w4_compile("Crop", "ps_5_0", &crop);
    ok = ok &&
         SUCCEEDED(
             device_->CreateVertexShader(posUv->GetBufferPointer(), posUv->GetBufferSize(), nullptr, &w4VsPosUv_)) &&
         SUCCEEDED(device_->CreateVertexShader(tex->GetBufferPointer(), tex->GetBufferSize(), nullptr, &w4VsTex_)) &&
         SUCCEEDED(device_->CreatePixelShader(p5->GetBufferPointer(), p5->GetBufferSize(), nullptr, &w4Probe5Ps_)) &&
         SUCCEEDED(device_->CreatePixelShader(p4->GetBufferPointer(), p4->GetBufferSize(), nullptr, &w4Probe4Ps_)) &&
         SUCCEEDED(device_->CreatePixelShader(copy->GetBufferPointer(), copy->GetBufferSize(), nullptr, &w4CopyPs_)) &&
         SUCCEEDED(device_->CreatePixelShader(box->GetBufferPointer(), box->GetBufferSize(), nullptr, &w4BoxPs_)) &&
         SUCCEEDED(device_->CreatePixelShader(crop->GetBufferPointer(), crop->GetBufferSize(), nullptr, &w4CropPs_));
    for (ID3DBlob* b : {posUv, tex, p5, p4, copy, box, crop})
        if (b)
            b->Release();
    if (ok) {
        const D3D11_BUFFER_DESC vd = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        const D3D11_BUFFER_DESC rd = {sizeof(sqvfr::MultiViewPixelRemap), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0,
                                      0, 0};
        D3D11_RASTERIZER_DESC rs = {};
        rs.FillMode = D3D11_FILL_SOLID;
        rs.CullMode = D3D11_CULL_NONE;
        rs.DepthClipEnable = TRUE;
        ok = SUCCEEDED(device_->CreateBuffer(&vd, nullptr, &w4VsCb_)) &&
             SUCCEEDED(device_->CreateBuffer(&rd, nullptr, &w4RemapCb_)) &&
             SUCCEEDED(device_->CreateRasterizerState(&rs, &w4Raster_));
        for (int p = 0; p < 2 && ok; ++p)
            for (int k = 0; k < 3 && ok; ++k) {
                const D3D11_TEXTURE2D_DESC td = {2, 2, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                                 D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
                ok = SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &w4Probe_[p][k])) &&
                     SUCCEEDED(device_->CreateRenderTargetView(w4Probe_[p][k], nullptr, &w4ProbeRtv_[p][k])) &&
                     SUCCEEDED(device_->CreateShaderResourceView(w4Probe_[p][k], nullptr, &w4ProbeSrv_[p][k]));
            }
    }
    w4ToolsOk_ = ok;
    if (!ok)
        log("W4: its shaders or buffers couldn't be made: the focus picture by W3's transfer");
    return ok;
}

bool W0::w4_image(W4Img& img, uint32_t w, uint32_t h, DXGI_FORMAT format, DXGI_FORMAT rtvFormat) {
    if (img.tex && img.w == w && img.h == h && img.format == format && img.rtvFormat == rtvFormat)
        return true;
    for (ID3D11ShaderResourceView*& v : img.srv)
        drop(v);
    drop(img.rtv);
    drop(img.tex);
    img = W4Img();
    if (!w || !h || format == DXGI_FORMAT_UNKNOWN)
        return false;
    D3D11_TEXTURE2D_DESC td = {w, h, 1, 1, format, {1, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    D3D11_RENDER_TARGET_VIEW_DESC rd = {};
    rd.Format = rtvFormat;
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &img.tex)) ||
        FAILED(device_->CreateRenderTargetView(img.tex, rtvFormat == DXGI_FORMAT_UNKNOWN ? nullptr : &rd, &img.rtv))) {
        drop(img.rtv);
        drop(img.tex);
        return false;
    }
    img.w = w;
    img.h = h;
    img.format = format;
    img.rtvFormat = rtvFormat;
    return true;
}

ID3D11ShaderResourceView* W0::w4_view(W4Img& img, DXGI_FORMAT format) {
    if (!img.tex)
        return nullptr;
    for (int i = 0; i < 2; ++i)
        if (img.srv[i] && img.srvFormat[i] == format)
            return img.srv[i];
    const int slot = img.srv[0] ? 1 : 0;  // (a third format replaces the second)
    drop(img.srv[slot]);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = format;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    if (FAILED(device_->CreateShaderResourceView(img.tex, format == DXGI_FORMAT_UNKNOWN ? nullptr : &sd, &img.srv[slot]))) {
        img.srv[slot] = nullptr;
        return nullptr;
    }
    img.srvFormat[slot] = format;
    return img.srv[slot];
}

// ---- The passes ----

void W0::on_draw_call_after(void* c, const SqvfrDrawCall* call) {
    if (fgOn_)
        fg_draw(static_cast<ID3D11DeviceContext*>(c), call);  // (0.9.5: the frame generation probe, log only)
    if (jitterOn_)
        jitter_draw(static_cast<ID3D11DeviceContext*>(c));  // (0.9.6: the jitter-follow probe, log only)
    if (w5Pending_.on)  // W5: the second view of a scene draw the backend couldn't double
        w5_redraw(static_cast<ID3D11DeviceContext*>(c), call);
    if (uiHudDraw_)  // 0.9.9: the HUD's draw again into the UI mask's coverage
        fgen_ui_redraw(static_cast<ID3D11DeviceContext*>(c), call);
    if (carsFrame_)  // 0.9.11: the cars census (ac_fg_probe, log only)
        cars_draw(static_cast<ID3D11DeviceContext*>(c), call);
    w4_draw_after(static_cast<ID3D11DeviceContext*>(c), call);
    // The eye's resolve through the upscaler, before the post's next draw reads it (0.9.12: after W4 recorded the draw,
    // so the focus view's colour can be the game's resolve replayed whatever W4 makes of the rest of the chain).
    if (upStarted_) up_post_draw(static_cast<ID3D11DeviceContext*>(c));
}

void W0::w4_draw_after(ID3D11DeviceContext* c, const SqvfrDrawCall* call) {
    if (!w4Settings_.on || !w2Settings_.on || !device_ || !w4Live_.load(std::memory_order_relaxed))
        return;
    if (tracker_.phase() != Phase::Post)
        return;
    const int e = tracker_.eye();
    if (e < 0 || e > 1 || w1OffFrame_ || !w2Frame_[e].valid || !sceneWide_.widened || !w2Snap_[e].done ||
        w2Snap_[e].frame != current_)
        return;
    ID3D11DeviceContext* context = c;
    // (0.9.7: timed only with ac_checks: a player's launch has no timers per draw)
    const bool timed = settings_.checks;
    LARGE_INTEGER t0 = {};
    if (timed)
        QueryPerformanceCounter(&t0);
    if (w4ChainEye_ != e || w4ChainFrame_ != current_)
        w4_chain_reset(e);
    const uint32_t order = w4PostDraws_++;
    ID3D11PixelShader* ps = nullptr;
    context->PSGetShader(&ps, nullptr, nullptr);
    if (ps) {
        const PsInfo& info = ps_info(ps);
        // The known shaders first (no state read); else, with ac_w4_structure, the pass's structure (w4_match).
        int role = info.identified ? w4_role_of(w4Shaders_, info.hash) : -1;
        W4By by = role >= 0 ? W4By::Hash : W4By::None;
        const int latest = w4Latest_ >= kW4Roles ? kW4Extra : w4Latest_;
        // A known shader whose role is taken may be an extra pass (YEBIS's input copy after an extra effect).
        const bool knownTaken = role >= 0 && w4Chain_.seen[role];
        const bool extraPlace = latest == static_cast<int>(W4Role::Input) || latest == kW4Extra;
        // (a known tone pass after extra passes: which output it reads, for the path kept)
        const bool knownTone = role == static_cast<int>(W4Role::Tone) && !knownTaken && w4Chain_.extras > 0;
        int from = -1;
        if (knownTaken)
            role = -1;
        if (((role < 0 && (by == W4By::None || extraPlace)) || knownTone) && w4Settings_.structure &&
            !w4Chain_.seen[static_cast<int>(W4Role::Final)]) {  // (the chain complete: no state read after it)
            W4DrawFacts d;
            if (w4_facts(context, info, e, d)) {
                const W4Match m = w4_match(w4Chain_, latest, d, w4Shaders_, true);
                role = m.role;
                by = m.by;
                from = m.from;
                if (!m.miss.empty() && w4Chain_.miss.empty())
                    w4Chain_.miss = m.miss;
            }
        }
        if (role == kW4Extra && w4Chain_.extras < kW4MaxExtra) {
            const int k = w4Chain_.extras, slot = kW4Roles + k;
            w4Chain_.extraParent[k] = from;
            w4_record(context, slot, W4Role::Count, e, ps, info);  // (its layout: w4_pass_layout)
            w4Pass_[slot].by = W4By::Structure;
            w4Chain_.extraHash[k] = info.identified ? info.hash : reinterpret_cast<uintptr_t>(ps);
            w4Chain_.extraOrder[k] = static_cast<int>(order);
            w4Chain_.extraLayout[k] = w4Pass_[slot].layout;
            w4Chain_.extras = k + 1;
            w4Latest_ = slot;
            w4EyeChain_[e] = w4Chain_;
            w4_snap(context, e, slot);
        } else if (role >= 0 && role < kW4Roles && !w4Chain_.seen[role]) {
            if (role == static_cast<int>(W4Role::Tone) && w4Chain_.extras > 0)
                w4_prune_extras(from);
            w4_record(context, role, static_cast<W4Role>(role), e, ps, info);
            w4Pass_[role].by = by;
            w4Chain_.by[role] = by;
            w4Chain_.hash[role] = info.identified ? info.hash : reinterpret_cast<uintptr_t>(ps);
            w4Chain_.order[role] = static_cast<int>(order);
            w4Latest_ = role;
            w4EyeChain_[e] = w4Chain_;
            w4_snap(context, e, role);
            if (role == static_cast<int>(W4Role::Tone))
                w4_after_tone(context, e, call);
            else if (role == static_cast<int>(W4Role::Final))
                w4_after_final(context, e, call);
        }
        ps->Release();
    }
    const double ms = (timed ? w4_ms_since(t0) : 0.0);
    w4c_.cpuMs += ms;
    w4Since_.cpuMs += ms;
}

// An eye's post starts (its first draw seen this frame): the chain dropped; a ResolveSubresource of the eye's scene colour
// this frame (before the post) seeds the resolve.
void W0::w4_chain_reset(int e) {
    w4_drop_passes();
    w4ChainEye_ = e;
    w4ChainFrame_ = current_;
    w4PostDraws_ = 0;
    w4SnapMask_[e] = 0;
    w4Latest_ = -1;
    w4EyeChain_[e] = W4ChainSeen();
    if (resolve_w4_seed(e))
        return;  // (0.9.18, phase j: the game's resolve draw done in its ResolveSubresource's place)
    const W4HwResolve& h = w4Hw_[e];
    if (h.frame != current_ || !h.dst)
        return;
    const int r = static_cast<int>(W4Role::Resolve);
    W4Pass& p = w4Pass_[r];
    p = W4Pass();
    p.seen = true;
    p.eye = e;
    p.frame = current_;
    p.box = true;
    p.by = W4By::HardwareResolve;
    p.inputSlot = 4;  // (W4's box resolve reads the multisampled scene colour at t4)
    p.target = h.dst;
    p.targetFormat = h.texFormat;
    p.rtvFormat = h.format;
    w4Chain_.seen[r] = true;
    w4Chain_.order[r] = -1;
    w4Chain_.linked[r] = h.format != DXGI_FORMAT_UNKNOWN && h.texFormat != DXGI_FORMAT_UNKNOWN;
    w4Chain_.by[r] = W4By::HardwareResolve;
    w4Chain_.hash[r] = 0;
    w4Latest_ = r;
    w4EyeChain_[e] = w4Chain_;
}

// The game's ResolveSubresource of the eye's widened scene colour (W0 replaced it with its own resolve of the eye's part).
void W0::w4_note_resolve(void* dst, uint32_t format) {
    if (!w4Settings_.on || !w2Settings_.on || !dst)
        return;
    const int e = tracker_.eye();
    if (e < 0 || e > 1)
        return;
    W4HwResolve& h = w4Hw_[e];
    h.frame = current_;
    h.dst = dst;
    h.format = static_cast<DXGI_FORMAT>(format);
    h.texFormat = DXGI_FORMAT_UNKNOWN;
    auto* r = static_cast<ID3D11Resource*>(dst);
    ID3D11Texture2D* t = nullptr;
    if (SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t) {
        D3D11_TEXTURE2D_DESC td = {};
        t->GetDesc(&td);
        if (td.SampleDesc.Count == 1)
            h.texFormat = td.Format;
        t->Release();
    }
}

namespace {
W4Target w4_target_kind(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32_FLOAT:
        case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_R32_FLOAT: return W4Target::Float;
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return W4Target::Unorm8;
        default: return W4Target::Other;
    }
}
}  // namespace

// What w4_match needs of the draw just made: false when the draw has no render target (nothing to recognise).
bool W0::w4_facts(ID3D11DeviceContext* context, const PsInfo& info, int e, W4DrawFacts& d) {
    ID3D11RenderTargetView* rtv = nullptr;
    context->OMGetRenderTargets(1, &rtv, nullptr);
    if (!rtv)
        return false;
    D3D11_RENDER_TARGET_VIEW_DESC rd = {};
    rtv->GetDesc(&rd);
    ID3D11Resource* res = nullptr;
    rtv->GetResource(&res);
    rtv->Release();
    D3D11_TEXTURE2D_DESC td = {};
    ID3D11Texture2D* t = nullptr;
    if (res && SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t) {
        t->GetDesc(&td);
        t->Release();
    }
    void* target = res;
    drop(res);
    if (!td.Width)
        return false;
    d.psKnown = info.identified;
    d.psHash = info.hash;
    d.facts = info.facts;
    d.hasPosTwin = info.posTwin != nullptr;
    const uint32_t W = offeredW_.load(), H = offeredH_.load();
    d.targetEyeSize = td.Width == W && td.Height == H;
    d.targetSingle = td.SampleDesc.Count == 1;
    d.target = w4_target_kind(rd.Format != DXGI_FORMAT_UNKNOWN ? rd.Format : td.Format);
    d.eyeFinalKnown = w2FinalOf_[e] != nullptr;
    d.targetIsEyeFinal = d.eyeFinalKnown && target == w2FinalOf_[e];
    D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT nv = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetViewports(&nv, vps);
    d.fullScreen = nv == 1 && vps[0].TopLeftX == 0 && vps[0].TopLeftY == 0 &&
                   vps[0].Width == static_cast<float>(td.Width) && vps[0].Height == static_cast<float>(td.Height);
    // The quick ones first: a pass that can't be a link reads no shader resource here.
    if (!d.targetEyeSize || !d.targetSingle || !d.fullScreen)
        return true;
    const void* latest = w4Latest_ >= 0 ? w4Pass_[w4Latest_].target : nullptr;
    // After the input pass the chain's open outputs: the input pass's and each extra pass's (the most recent one read).
    const bool open = w4Latest_ == static_cast<int>(W4Role::Input) || w4Latest_ >= kW4Roles;
    const void* inputOut = w4Pass_[static_cast<int>(W4Role::Input)].target;
    ID3D11ShaderResourceView* srvs[16] = {};
    context->PSGetShaderResources(0, 16, srvs);
    for (int s = 0; s < 16; ++s) {
        if (!srvs[s])
            continue;
        const bool declared = !info.resourcesKnown || (info.declared[s / 32] >> (s % 32) & 1u);
        ID3D11Resource* r = nullptr;
        srvs[s]->GetResource(&r);
        if (declared && r) {
            if (r == sceneResource_ && d.sceneMsSlot < 0)
                d.sceneMsSlot = s;
            if (open) {
                int node = inputOut && r == inputOut ? -1 : -2;
                for (int j = 0; j < w4Chain_.extras && j < kW4MaxExtra; ++j)
                    if (r == w4Pass_[kW4Roles + j].target)
                        node = j;
                if (node > -2 && (d.chainSlot < 0 || node > d.chainNode)) {
                    d.chainSlot = s;
                    d.chainNode = node;
                }
            } else if (latest && r == latest && d.chainSlot < 0) {
                d.chainSlot = s;
            }
        }
        drop(r);
        drop(srvs[s]);
    }
    return true;
}

void W0::w4_record(ID3D11DeviceContext* context, int slot, W4Role role, int eye, ID3D11PixelShader* ps,
                   const PsInfo& info) {
    const int r = slot;  // (the cb snapshots and the pass by slot)
    const int extra = slot >= kW4Roles ? slot - kW4Roles : -1;
    W4Pass& p = w4Pass_[r];
    p = W4Pass();  // (dropped at the eye's start)
    p.seen = true;
    p.eye = eye;
    p.frame = current_;
    p.ps = ps;
    ps->AddRef();
    // Its layout (used by an extra pass, and an input by structure with extras): by the game's vertex shader where it is
    // the resolve's or the brightness pass's, else by the pixel shader's facts.
    ID3D11VertexShader* vs = nullptr;
    context->VSGetShader(&vs, nullptr, nullptr);
    if (vs) {
        const VsInfo& vi = vs_info(vs);
        p.vs = vi.identified ? vi.hash : reinterpret_cast<uintptr_t>(vs);
        vs->Release();
    }
    const W4Pass& resolve = w4Pass_[static_cast<int>(W4Role::Resolve)];
    const W4Pass& bright = w4Pass_[static_cast<int>(W4Role::Brightness)];
    const bool later = r != static_cast<int>(W4Role::Resolve) && r != static_cast<int>(W4Role::Brightness);
    bool byVs = false;
    p.layout = w4_pass_layout(info.facts, p.vs, later && resolve.seen && !resolve.box ? resolve.vs : 0,
                              later && bright.seen ? bright.vs : 0, &byVs);
    const bool asked = extra >= 0 || role == W4Role::Input;
    const std::string said =
        printf_string("%p/%llx", static_cast<const void*>(ps), static_cast<unsigned long long>(p.vs));
    if (asked && byVs && p.layout != w4_extra_layout(info.facts) &&
        std::find(w4LayoutSaid_.begin(), w4LayoutSaid_.end(), said) == w4LayoutSaid_.end() &&
        w4LayoutSaid_.size() < 16) {
        w4LayoutSaid_.push_back(said);
        log(printf_string(
            "W4 layout (session %u, frame %llu): the pass of pixel shader %s (%s) replayed with %s: its "
            "vertex shader %s is the chain's %s pass's (that layout fixed), not %s by its pixel shader's "
            "facts",
            sessions_, static_cast<unsigned long long>(current_), w4_name_of(info.hash).c_str(),
            extra >= 0 ? "an extra pass" : "the input pass", w4_layout_name(p.layout), w4_name_of(p.vs).c_str(),
            p.vs == resolve.vs ? "resolve" : "brightness", w4_layout_name(w4_extra_layout(info.facts))));
    }
    if (role == W4Role::Resolve && info.posTwin) {
        p.twin = info.posTwin;
        p.twin->AddRef();
    }
    // The constant buffers, copied now (the game maps them again for its next draws). One bound with an offset into a
    // larger buffer (ID3D11DeviceContext1) isn't replayed.
    ID3D11Buffer* cbs[14] = {};
    context->PSGetConstantBuffers(0, 14, cbs);
    bool offsets = false;
    ID3D11DeviceContext1* c1 = nullptr;
    if (SUCCEEDED(context->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1))) && c1) {
        ID3D11Buffer* again[14] = {};
        UINT first[14] = {}, num[14] = {};
        c1->PSGetConstantBuffers1(0, 14, again, first, num);
        for (int s = 0; s < 14; ++s) {
            if (again[s]) {
                D3D11_BUFFER_DESC d = {};
                again[s]->GetDesc(&d);
                offsets = offsets || first[s] != 0 || (num[s] && num[s] * 16 < d.ByteWidth);
            }
            drop(again[s]);
        }
        c1->Release();
    }
    for (int s = 0; s < 14; ++s) {
        if (!cbs[s])
            continue;
        D3D11_BUFFER_DESC d = {};
        cbs[s]->GetDesc(&d);
        if (!w4Cb_[r][s] || w4CbBytes_[r][s] != d.ByteWidth) {
            drop(w4Cb_[r][s]);
            const D3D11_BUFFER_DESC kd = {d.ByteWidth, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
            if (FAILED(device_->CreateBuffer(&kd, nullptr, &w4Cb_[r][s])))
                w4Cb_[r][s] = nullptr;
            w4CbBytes_[r][s] = w4Cb_[r][s] ? d.ByteWidth : 0;
        }
        if (w4Cb_[r][s]) {
            context->CopyResource(w4Cb_[r][s], cbs[s]);
            p.cb[s] = w4Cb_[r][s];
        } else {
            offsets = true;  // (not replayable without it)
        }
        drop(cbs[s]);
    }
    context->PSGetSamplers(0, 16, p.samplers);
    context->PSGetShaderResources(0, 16, p.srvs);
    // Its input: the eye's multisampled scene colour (the resolve), else the output of the closest role before it seen;
    // an extra pass's and the tone pass's after extra passes: the extra pass before it.
    void* expect = nullptr;
    const int closest = extra >= 0 ? static_cast<int>(W4Role::Tone) : r;
    if (role == W4Role::Resolve)
        expect = sceneResource_;
    else if (extra >= 0 && w4Chain_.extraParent[extra] >= 0)
        expect = w4Pass_[kW4Roles + w4Chain_.extraParent[extra]].target;
    else if (role == W4Role::Tone && w4Chain_.extras > 0)
        expect = w4Pass_[kW4Roles + w4Chain_.extras - 1].target;
    else
        for (int b = closest - 1; b >= 0 && !expect; --b)
            if (w4Chain_.seen[b])
                expect = w4Pass_[b].target;
    for (int s = 0; s < 16 && expect; ++s)
        if (p.srvs[s] && resource_of(p.srvs[s]) == expect) {
            p.inputSlot = s;
            D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
            p.srvs[s]->GetDesc(&sd);
            p.inputView = sd.Format;
            break;
        }
    ID3D11RenderTargetView* rtv = nullptr;
    context->OMGetRenderTargets(1, &rtv, nullptr);
    if (rtv) {
        D3D11_RENDER_TARGET_VIEW_DESC rd = {};
        rtv->GetDesc(&rd);
        p.rtvFormat = rd.Format;
        ID3D11Resource* res = nullptr;
        rtv->GetResource(&res);
        p.target = res;
        ID3D11Texture2D* t = nullptr;
        if (res && SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t) {
            D3D11_TEXTURE2D_DESC td = {};
            t->GetDesc(&td);
            p.targetFormat = td.Format;
            t->Release();
        }
        drop(res);
        rtv->Release();
    }
    if (extra >= 0) {
        w4Chain_.extraLinked[extra] = p.inputSlot >= 0 && !offsets && p.target;
        return;
    }
    w4Chain_.seen[r] = true;
    w4Chain_.linked[r] = p.inputSlot >= 0 && !offsets && p.target && (role != W4Role::Resolve || p.twin);
}

int W0::w4_replay_order(int (&slots)[kW4Roles + kW4MaxExtra]) const {
    int n = 0;
    for (int r = 0; r <= static_cast<int>(W4Role::Tone); ++r) {
        if (r == static_cast<int>(W4Role::Tone))
            for (int k = 0; k < w4Chain_.extras && k < kW4MaxExtra; ++k)
                slots[n++] = kW4Roles + k;
        if (w4Pass_[r].seen)
            slots[n++] = r;
    }
    return n;
}

// A 2x2 draw of the game's draw again (its vertex shader, vertices, topology as bound: right after its draw) with W4's
// probe pixel shader into three RGBA32F targets: the game's interpolants at eye UV (0.25 | 0.75, 0.25 | 0.75).
bool W0::w4_probe(ID3D11DeviceContext* context, int which, const SqvfrDrawCall* call, uint32_t texcoords) {
    if (!call || call->size < offsetof(SqvfrDrawCall, entry) + sizeof(call->entry))
        return false;
    const int32_t entry = call->entry;
    if (entry != SQVFR_D3D11_DRAW && entry != SQVFR_D3D11_DRAW_INDEXED && entry != SQVFR_D3D11_DRAW_INSTANCED &&
        entry != SQVFR_D3D11_DRAW_INDEXED_INSTANCED)
        return false;
    ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
    ID3D11UnorderedAccessView* uavs[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};
    context->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, D3D11_PS_CS_UAV_REGISTER_COUNT, uavs);
    bool hasUav = false;
    for (ID3D11UnorderedAccessView*& u : uavs) {
        hasUav = hasUav || u;
        drop(u);
    }
    bool drawn = false;
    if (!hasUav) {
        D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
        UINT nvp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        context->RSGetViewports(&nvp, vps);
        D3D11_RECT sc[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
        UINT nsc = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        context->RSGetScissorRects(&nsc, sc);
        ID3D11PixelShader* ps = nullptr;
        ID3D11ClassInstance* inst[16] = {};
        UINT ni = 16;
        context->PSGetShader(&ps, inst, &ni);
        ID3D11BlendState* blend = nullptr;
        float factor[4] = {};
        UINT mask = 0;
        context->OMGetBlendState(&blend, factor, &mask);
        context->OMSetRenderTargets(3, w4ProbeRtv_[which], nullptr);
        const D3D11_VIEWPORT v = {0, 0, 2, 2, 0, 1};
        context->RSSetViewports(1, &v);
        const D3D11_RECT r = {0, 0, 2, 2};
        context->RSSetScissorRects(1, &r);
        context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context->PSSetShader(texcoords >= 5 ? w4Probe5Ps_ : w4Probe4Ps_, nullptr, 0);
        switch (entry) {
            case SQVFR_D3D11_DRAW: context->Draw(call->count, call->start); break;
            case SQVFR_D3D11_DRAW_INDEXED: context->DrawIndexed(call->count, call->start, call->baseVertex); break;
            case SQVFR_D3D11_DRAW_INSTANCED:
                context->DrawInstanced(call->count, call->instances, call->start, call->startInstance);
                break;
            default:
                context->DrawIndexedInstanced(call->count, call->instances, call->start, call->baseVertex,
                                              call->startInstance);
                break;
        }
        drawn = true;
        context->PSSetShader(ps, inst, ni);
        context->OMSetBlendState(blend, factor, mask);
        context->RSSetViewports(nvp, vps);
        context->RSSetScissorRects(nsc, sc);
        context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);  // the game's, as they were
        drop(ps);
        for (UINT i = 0; i < ni && i < 16; ++i)
            drop(inst[i]);
        drop(blend);
    }
    for (ID3D11RenderTargetView*& rt : rtvs)
        drop(rt);
    drop(dsv);
    return drawn;
}

// 0.9.13: pass `p`'s screen-space side inputs (each bound texture but its input: single-sampled, 2D, at least kW4CropMinW
// wide, of the eye's shape within 1%) drawn over the part of the eye `geo` replays, at its size, into crops of the mod's
// (keyed by the replay's output and the slot); `crops[s]` their views, null where none. Said once per shader and slot.
void W0::w4_crop_sides(const W4Pass& p, const W4Geometry& geo, const void* key,
                       ID3D11ShaderResourceView* (&crops)[16]) {
    const double W = offeredW_.load(), H = offeredH_.load();
    if (!w4CropPs_ || !w2Sampler_ || !(W > 0) || !(H > 0)) return;
    ID3D11DeviceContext* d = deferred_;
    for (int s = 0; s < 16; ++s) {
        ID3D11ShaderResourceView* v = p.srvs[s];
        if (!v || s == p.inputSlot) continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        v->GetDesc(&sd);
        if (sd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) continue;
        ID3D11Resource* r = nullptr;
        v->GetResource(&r);
        ID3D11Texture2D* t = nullptr;
        D3D11_TEXTURE2D_DESC td = {};
        if (r && SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t) {
            t->GetDesc(&td);
            t->Release();
        }
        // (a widened texture answers its asked size: the eye's part is that share of the real one)
        const Widened wide = widened_of(r);
        drop(r);
        const float sx = wide.widened && wide.w ? static_cast<float>(wide.askedW) / wide.w : 1.0f,
                    sy = wide.widened && wide.h ? static_cast<float>(wide.askedH) / wide.h : 1.0f;
        if (td.SampleDesc.Count != 1 || td.Width < kW4CropMinW || !td.Height ||
            std::fabs(static_cast<double>(td.Width) / td.Height - W / H) > 0.01 * (W / H))
            continue;
        W4Img& c = w4Crops_[std::make_pair(key, s)];
        if (!w4_image(c, geo.w, geo.h, sd.Format, sd.Format)) continue;
        const float vcb[8] = {geo.eyeUv[0] * sx, geo.eyeUv[1] * sy, geo.eyeUv[2] * sx, geo.eyeUv[3] * sy, 0, -1, 0, 0};
        d->UpdateSubresource(w4VsCb_, 0, nullptr, vcb, 0, 0);
        d->IASetInputLayout(nullptr);
        d->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        d->VSSetShader(w4VsPosUv_, nullptr, 0);
        d->VSSetConstantBuffers(0, 1, &w4VsCb_);
        d->RSSetState(w4Raster_);
        const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(geo.w), static_cast<float>(geo.h), 0, 1};
        d->RSSetViewports(1, &vp);
        d->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        d->OMSetDepthStencilState(nullptr, 0);
        d->PSSetShader(w4CropPs_, nullptr, 0);
        d->PSSetConstantBuffers(0, 1, &w4VsCb_);
        d->PSSetSamplers(0, 1, &w2Sampler_);
        d->PSSetShaderResources(0, 1, &v);
        d->OMSetRenderTargets(1, &c.rtv, nullptr);
        d->Draw(3, 0);
        ID3D11ShaderResourceView* none = nullptr;
        d->PSSetShaderResources(0, 1, &none);
        d->OMSetRenderTargets(0, nullptr, nullptr);
        crops[s] = w4_view(c, sd.Format);
        const std::string said = printf_string("%p/%d", static_cast<const void*>(p.ps), s);
        if (crops[s] && std::find(w4CropSaid_.begin(), w4CropSaid_.end(), said) == w4CropSaid_.end() &&
            w4CropSaid_.size() < 16) {
            w4CropSaid_.push_back(said);
            log(printf_string(
                "W4 (session %u, frame %llu): the pass of pixel shader %s reads a screen-space side input "
                "at t%d (%ux%u %s, the eye's shape): replayed with it over the part of the eye drawn "
                "(cropped to %.4f,%.4f %.4fx%.4f of it, resampled to %ux%u), not the whole eye squeezed into "
                "the focus picture",
                sessions_, static_cast<unsigned long long>(current_), w4_name_of(p.ps ? ps_info(p.ps).hash : 0).c_str(),
                s, td.Width, td.Height, format_name(sd.Format).c_str(), geo.eyeUv[0], geo.eyeUv[1], geo.eyeUv[2],
                geo.eyeUv[3], geo.w, geo.h));
        }
    }
}

bool W0::w4_replay(W4Role role, const W4Pass& p, const W4Geometry& geo, W4Img* in, W4Img& out, int probe) {
    // (an extra pass: role W4Role::Count, its layout from its pixel shader's facts)
    W4RoleFacts f = role == W4Role::Count ? w4_extra_facts(p.layout) : w4_role_facts(role);
    // With extra passes the input slot may hold another setup's effect (one after the brightness pass): an input pass
    // found by structure takes its own layout too. Without them, as before.
    if (role == W4Role::Input) f.layout = w4_input_layout(p.by, w4Chain_.extras, p.layout);
    const bool box = role == W4Role::Resolve && p.box;
    // 0.9.11: the resolve's image in its typed format when the upscaler reads it (the service takes typed colour only).
    const DXGI_FORMAT texFormat =
        role == W4Role::Resolve && w4TypedResolve_ && p.rtvFormat != DXGI_FORMAT_UNKNOWN ? p.rtvFormat : p.targetFormat;
    if (!p.seen || (!p.ps && !box) || (role == W4Role::Resolve && !p.twin && !box) || p.inputSlot < 0 ||
        !w4_image(out, geo.w, geo.h, texFormat, p.rtvFormat))
        return false;
    if (box) {
        // The game's ResolveSubresource as W4's box average over the focus view (W0 resolved the eye's part alike).
        if (!w4BoxPs_ || !sceneResource_)
            return false;
        if (!w4MsSrv_ || w4MsSrvFor_ != sceneResource_ || w4MsSrvFormat_ != p.rtvFormat) {
            drop(w4MsSrv_);
            D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
            sd.Format = p.rtvFormat;
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
            if (FAILED(device_->CreateShaderResourceView(static_cast<ID3D11Resource*>(sceneResource_), &sd, &w4MsSrv_)))
                w4MsSrv_ = nullptr;
            w4MsSrvFor_ = sceneResource_;
            w4MsSrvFormat_ = p.rtvFormat;
        }
        if (!w4MsSrv_)
            return false;
        ID3D11DeviceContext* d = deferred_;
        const float vcb[8] = {geo.msOffset[0], geo.msOffset[1], 0, 0, 0, -1, 0, 0};
        d->UpdateSubresource(w4VsCb_, 0, nullptr, vcb, 0, 0);
        d->IASetInputLayout(nullptr);
        d->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        d->VSSetShader(w4VsPosUv_, nullptr, 0);
        d->RSSetState(w4Raster_);
        const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(geo.w), static_cast<float>(geo.h), 0, 1};
        d->RSSetViewports(1, &vp);
        d->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        d->OMSetDepthStencilState(nullptr, 0);
        d->PSSetShader(w4BoxPs_, nullptr, 0);
        d->PSSetConstantBuffers(0, 1, &w4VsCb_);
        ID3D11ShaderResourceView* srvs[5] = {nullptr, nullptr, nullptr, nullptr, w4MsSrv_};
        d->PSSetShaderResources(0, 5, srvs);
        d->OMSetRenderTargets(1, &out.rtv, nullptr);
        d->Draw(3, 0);
        ID3D11ShaderResourceView* none[5] = {};
        d->PSSetShaderResources(0, 5, none);
        d->OMSetRenderTargets(0, nullptr, nullptr);
        return true;
    }
    ID3D11ShaderResourceView* input = nullptr;
    if (role != W4Role::Resolve) {
        // (0.9.12: the upscaled focus colour is FP16 whatever the game's resolve target is: read in its own format)
        const bool upscaled =
            in == &upFocusOut_[0] || in == &upFocusOut_[1] || in == &upEyeChk_[0] || in == &upEyeChk_[1];
        input = in ? w4_view(*in, upscaled ? in->format : p.inputView) : nullptr;
        if (!input)
            return false;
    }
    ID3D11DeviceContext* d = deferred_;
    // 0.9.13: a pass before the tone pass (whose side inputs the probe maps) reading another screen-space texture of the
    // eye's shape at its own UV or pixel: given that texture over the part of the eye drawn, not the whole eye squeezed.
    ID3D11ShaderResourceView* crops[16] = {};
    if ((role == W4Role::Brightness || role == W4Role::Input || role == W4Role::Count) && !w4SideWhole_)
        w4_crop_sides(p, geo, &out, crops);
    const float vcb[8] = {geo.eyeUv[0], geo.eyeUv[1], geo.eyeUv[2], geo.eyeUv[3], probe >= 0 ? 1.0f : 0.0f,
                          static_cast<float>(f.sceneTexcoord), 0, 0};
    d->UpdateSubresource(w4VsCb_, 0, nullptr, vcb, 0, 0);
    d->IASetInputLayout(nullptr);
    d->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    d->VSSetShader(f.layout == W4Layout::PosUv ? w4VsPosUv_ : w4VsTex_, nullptr, 0);
    d->VSSetConstantBuffers(0, 1, &w4VsCb_);
    ID3D11ShaderResourceView* probes[3] = {};
    if (probe >= 0)
        for (int k = 0; k < 3; ++k)
            probes[k] = w4ProbeSrv_[probe][k];
    d->VSSetShaderResources(0, 3, probes);
    d->RSSetState(w4Raster_);
    const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(geo.w), static_cast<float>(geo.h), 0, 1};
    d->RSSetViewports(1, &vp);
    d->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    d->OMSetDepthStencilState(nullptr, 0);
    d->PSSetShader(role == W4Role::Resolve ? p.twin : p.ps, nullptr, 0);
    ID3D11Buffer* cbs[14];
    std::memcpy(cbs, p.cb, sizeof(cbs));
    if (role == W4Role::Resolve) {
        // The resolve's pixel-position twin: the target's pixel p loads the multisampled texel at p + the offset (the
        // room's focus viewport; the eye's own pixels for the check).
        sqvfr::MultiViewPixelRemap remap;
        remap.area[0].rect[0] = 0;
        remap.area[0].rect[1] = 0;
        remap.area[0].rect[2] = static_cast<float>(geo.w);
        remap.area[0].rect[3] = static_cast<float>(geo.h);
        remap.area[0].scaleOffset[0] = remap.area[0].scaleOffset[1] = 1;
        remap.area[0].scaleOffset[2] = geo.msOffset[0];
        remap.area[0].scaleOffset[3] = geo.msOffset[1];
        d->UpdateSubresource(w4RemapCb_, 0, nullptr, &remap, 0, 0);
        cbs[kW4PixelSlot] = w4RemapCb_;
    }
    d->PSSetConstantBuffers(0, 14, cbs);
    d->PSSetSamplers(0, 16, p.samplers);
    ID3D11ShaderResourceView* srvs[16];
    std::memcpy(srvs, p.srvs, sizeof(srvs));
    if (role != W4Role::Resolve)
        srvs[p.inputSlot] = input;
    for (int s = 0; s < 16; ++s)
        if (crops[s]) srvs[s] = crops[s];
    d->PSSetShaderResources(0, 16, srvs);
    d->OMSetRenderTargets(1, &out.rtv, nullptr);
    d->Draw(3, 0);
    ID3D11ShaderResourceView* none[16] = {};
    d->PSSetShaderResources(0, 16, none);
    d->VSSetShaderResources(0, 3, none);
    d->OMSetRenderTargets(0, nullptr, nullptr);
    return true;
}

// Eye `eye`'s replay stopped this frame: why (counted and said at the atlas, w4_compose).
void W0::w4_fall_back(int eye, const std::string& why) {
    if (eye < 0 || eye > 1)
        return;
    w4Why_[eye] = why;
    w4WhyFrame_[eye] = current_;
}

void W0::w4_after_tone(ID3D11DeviceContext* context, int e, const SqvfrDrawCall* call) {
    std::string why;
    if (!w4_chain_ok(w4Chain_, W4Role::Tone, &why)) {
        w4_fall_back(e, why);
        return;
    }
    if (!w4_tools()) {
        w4_fall_back(e, "W4's shaders or buffers couldn't be made");
        return;
    }
    const W2Eye& g = w2Frame_[e];
    const float W = static_cast<float>(offeredW_.load()), H = static_cast<float>(offeredH_.load());
    W4Geometry geo;
    geo.eyeUv[0] = g.f.x / W;
    geo.eyeUv[1] = g.f.y / H;
    geo.eyeUv[2] = g.f.w / W;
    geo.eyeUv[3] = g.f.h / H;
    geo.w = g.fw;
    geo.h = g.fh;
    geo.msOffset[0] = g.fv.x;
    geo.msOffset[1] = g.fv.y;
    w1_stamp(context, 10 + 4 * e);
    if (!w4_probe(context, 0, call, w4_role_facts(W4Role::Tone).texcoords)) {
        w4_fall_back(e, printf_string("the tone pass's probe couldn't be drawn (its draw entry %d, or UAVs bound)",
                                      call ? call->entry : -1));
        return;
    }
    bool ok = true;
    W4Img* in = nullptr;
    // 0.9.12: with the upscaler on for this eye's focus view, the resolve's output is the focus colour upscaled at the
    // eye's resolve (up_focus_frame: the same image W3's transfer reads); the rest of the replay reads it.
    const bool up = up_focus_wanted(e);
    std::string upWhy;
    int slots[kW4Roles + kW4MaxExtra];
    const int n = w4_replay_order(slots);
    const auto role_of = [](int s) { return s < kW4Roles ? static_cast<W4Role>(s) : W4Role::Count; };
    const int tone = static_cast<int>(W4Role::Tone);
    for (int i = 0; i < n && ok; ++i) {
        const int r = slots[i];
        if (up && r == static_cast<int>(W4Role::Resolve)) {
            ok = up_focus_ready(e, current_);
            if (!ok) upWhy = "the focus view's upscaled colour wasn't made this frame (its eye's resolve not seen)";
            in = &upFocusOut_[e];
            continue;
        }
        ok = w4_replay(role_of(r), w4Pass_[r], geo, in, w4Img_[r], r == tone ? 0 : -1);
        in = &w4Img_[r];
    }
    // The check on W3's compare frames: the same chain over the focus rectangle of the eye's own scene, at its density.
    bool check = ok && (g.compare || g.proof) && g.fitOk;
    if (check) {
        W4Geometry cg;
        cg.eyeUv[0] = static_cast<float>(g.fit[0]) / W;
        cg.eyeUv[1] = static_cast<float>(g.fit[1]) / H;
        cg.eyeUv[2] = static_cast<float>(g.fit[2]) / W;
        cg.eyeUv[3] = static_cast<float>(g.fit[3]) / H;
        cg.w = g.fit[2];
        cg.h = g.fit[3];
        cg.msOffset[0] = static_cast<float>(g.fit[0]);
        cg.msOffset[1] = static_cast<float>(g.fit[1]);
        w4CheckGeo_[e] = cg;
        in = nullptr;
        // 0.9.13: with the eye upscaled in place this frame, the post read that image, not the game's resolve: the
        // check starts from the same (like with like), the resolve's twin not replayed.
        const bool upEye =
            upEyeChkFrame_[e] == current_ && upEyeChk_[e].tex && upEyeChk_[e].w == cg.w && upEyeChk_[e].h == cg.h;
        w4CheckUpEye_[e] = upEye;
        for (int i = 0; i < n && check; ++i) {
            const int r = slots[i];
            if (upEye && r == static_cast<int>(W4Role::Resolve)) {
                in = &upEyeChk_[e];
                continue;
            }
            check = w4_replay(role_of(r), w4Pass_[r], cg, in, w4ChkImg_[r], r == tone ? 0 : -1);
            in = &w4ChkImg_[r];
        }
    }
    ID3D11CommandList* list = nullptr;
    if (SUCCEEDED(deferred_->FinishCommandList(FALSE, &list)) && list) {
        context->ExecuteCommandList(list, TRUE);
        list->Release();
    } else {
        ok = check = false;
    }
    w1_stamp(context, 11 + 4 * e);
    w4ToneDone_[e] = ok;
    w4CheckDone_[e] = check ? UINT64_MAX - 1 : UINT64_MAX;  // (the final finishes it)
    if (!ok)
        w4_fall_back(e, !upWhy.empty()
                            ? upWhy
                            : "a pass of the chain couldn't be replayed (a format or a view of W4's couldn't "
                              "be made)");
}

void W0::w4_after_final(ID3D11DeviceContext* context, int e, const SqvfrDrawCall* call) {
    if (!w4ToneDone_[e])
        return;  // (said at the tone pass)
    w4ToneDone_[e] = false;
    std::string why;
    if (!w4_chain_ok(w4Chain_, W4Role::Final, &why)) {
        w4_fall_back(e, why);
        return;
    }
    const W4Pass& p = w4Pass_[static_cast<int>(W4Role::Final)];
    if (!w4_8bit(p.targetFormat)) {
        w4_fall_back(e, printf_string("the eye's final is format %u (W4 hands 8-bit RGBA and BGRA)",
                                      static_cast<unsigned>(p.targetFormat)));
        return;
    }
    const W2Eye& g = w2Frame_[e];
    const float W = static_cast<float>(offeredW_.load()), H = static_cast<float>(offeredH_.load());
    W4Geometry geo;
    geo.eyeUv[0] = g.f.x / W;
    geo.eyeUv[1] = g.f.y / H;
    geo.eyeUv[2] = g.f.w / W;
    geo.eyeUv[3] = g.f.h / H;
    geo.w = g.fw;
    geo.h = g.fh;
    w1_stamp(context, 12 + 4 * e);
    if (!w4_probe(context, 1, call, w4_role_facts(W4Role::Final).texcoords)) {
        w4_fall_back(e, printf_string("the final's probe couldn't be drawn (its draw entry %d, or UAVs bound)",
                                      call ? call->entry : -1));
        return;
    }
    const W4Role before = W4Role::Tone;
    const bool ok = w4_replay(W4Role::Final, p, geo, &w4Img_[static_cast<int>(before)], w4Final_[e], 1);
    const bool check = ok && w4CheckDone_[e] == UINT64_MAX - 1 &&
                       w4_replay(W4Role::Final, p, w4CheckGeo_[e], &w4ChkImg_[static_cast<int>(before)], w4ChkFinal_[e], 1);
    if (check && w4SnapMask_[e]) w4_pass_measures(e);
    ID3D11CommandList* list = nullptr;
    const bool ran = SUCCEEDED(deferred_->FinishCommandList(FALSE, &list)) && list;
    if (ran) {
        context->ExecuteCommandList(list, TRUE);
        list->Release();
    }
    w1_stamp(context, 13 + 4 * e);
    if (!ok || !ran) {
        w4_fall_back(e, "the final couldn't be replayed (a format or a view of W4's couldn't be made)");
        return;
    }
    w4Done_[e] = current_;
    w4DoneW_[e] = geo.w;
    w4DoneH_[e] = geo.h;
    w4CheckDone_[e] = check ? current_ : UINT64_MAX;
    const uint64_t sig = w4_chain_signature(w4Chain_);
    w4DoneSig_[e] = sig;
    w4DoneKnown_[e] = w4_chain_known(w4Chain_);
    w4DoneExtras_[e] = w4Chain_.extras > 0;
    w4DoneHw_[e] = w4Chain_.by[static_cast<int>(W4Role::Resolve)] == W4By::HardwareResolve;
    // Each distinct chain said once (the first one, the hardware resolve's, one found by structure), at most 8.
    const std::string sigKey = printf_string("chain %016llx", static_cast<unsigned long long>(sig));
    if (std::find(w4Said_.begin(), w4Said_.end(), sigKey) == w4Said_.end() && w4Said_.size() < 24) {
        w4Said_.push_back(sigKey);
        std::string chain;
        for (int r = 0; r < kW4Roles; ++r) {
            if (r == static_cast<int>(W4Role::Tone))  // the extra passes before the tone pass
                for (int k = 0; k < w4Chain_.extras && k < kW4MaxExtra; ++k) {
                    const W4Pass& x = w4Pass_[kW4Roles + k];
                    chain += printf_string("%sextra %s %s (input t%d, %s layout)", chain.empty() ? "" : " -> ",
                                           w4_name_of(w4Chain_.extraHash[k]).c_str(), w4_by_name(x.by), x.inputSlot,
                                           w4_layout_name(x.layout));
                }
            const W4Pass& q = w4Pass_[r];
            if (!q.seen)
                continue;
            const std::string name = q.box ? std::string("the game's ResolveSubresource")
                                           : w4_name_of(w4Chain_.hash[r]) + " " + w4_by_name(q.by);
            // (0.9.14: the input pass's layout too: another setup's effect may take its place)
            const std::string layout =
                r == static_cast<int>(W4Role::Input)
                    ? printf_string(", %s layout", w4_layout_name(w4_input_layout(q.by, w4Chain_.extras, q.layout)))
                    : std::string();
            chain += printf_string("%s%s %s (input t%d%s)", chain.empty() ? "" : " -> ",
                                   w4_role_name(static_cast<W4Role>(r)), name.c_str(), q.inputSlot, layout.c_str());
        }
        if (!w4ChainSaid_)
            w4ChainText_ = chain;
        w4ChainSaid_ = true;
        log(printf_string("W4 chain (session %u, frame %llu, eye %d, %016llx): %s; each pass's input the output of the one "
                          "before (the resolve's the eye's widened multisampled scene colour, replayed by its pixel-position "
                          "twin over the room, or W4's box average where the game resolved it with ResolveSubresource); the "
                          "focus view %ux%u over the eye's %.1f,%.1f %.1fx%.1f; %s",
                          sessions_, static_cast<unsigned long long>(current_), e, static_cast<unsigned long long>(sig),
                          chain.c_str(), geo.w, geo.h, g.f.x, g.f.y, g.f.w, g.f.h,
                          w4DoneKnown_[e] ? "shown at once (known shaders)"
                                          : "a pass found by STRUCTURE: shown once a replay check (the next compare frame) "
                                            "proves it, W3's transfer until then"));
    }
}

// ---- 0.9.14: the pass check (recon: ac/pure-exposure) ----
//
// A chain found by structure whose replay check fails says only that the replayed post differs from the eye's; which pass
// differs first is what a fix needs. On the replay check's frames of such a chain (not proven, its check counted:
// W4Proof::wants), each pass's own output is copied over the check's rectangle right after its draw (before a later pass
// can overwrite its target), and measured against the check replay's image of that pass with W3's measure (HDR targets
// tone mapped). Log only; the copies dropped once their measures are read.

bool W0::w4_pass_check_on(int e) const {
    if (e < 0 || e > 1 || !w3Settings_.on || w4DoneKnown_[e] || w4Done_[e] == UINT64_MAX || w4Done_[e] + 60 < current_)
        return false;
    const W2Eye& g = w2Frame_[e];
    return (g.compare || g.proof) && g.fitOk && g.fit[2] >= 16 && g.fit[3] >= 16 &&
           w4Proof_.wants(w4DoneSig_[e], current_);
}

void W0::w4_snap(ID3D11DeviceContext* context, int e, int slot) {
    if (!w4_pass_check_on(e) || slot < 0 || slot >= kW4Roles + kW4MaxExtra) return;
    const W4Pass& p = w4Pass_[slot];
    if (!p.target || p.targetFormat == DXGI_FORMAT_UNKNOWN || p.rtvFormat == DXGI_FORMAT_UNKNOWN) return;
    auto* res = static_cast<ID3D11Resource*>(p.target);
    ID3D11Texture2D* t = nullptr;
    D3D11_TEXTURE2D_DESC td = {};
    if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t) {
        t->GetDesc(&td);
        t->Release();
    }
    const W2Eye& g = w2Frame_[e];
    if (td.SampleDesc.Count != 1 || !w4_image(w4Snap_[e][slot], g.fit[2], g.fit[3], p.targetFormat, p.rtvFormat))
        return;
    const D3D11_BOX box = {g.fit[0], g.fit[1], 0, g.fit[0] + g.fit[2], g.fit[1] + g.fit[3], 1};
    context->CopySubresourceRegion(w4Snap_[e][slot].tex, 0, 0, 0, 0, res, 0, &box);
    w4SnapMask_[e] |= 1u << slot;
}

namespace {
// The format W3's measure reads a W4 image in: the 8-bit families' stored bytes, else the typed format it was drawn in.
DXGI_FORMAT w4_measure_format(DXGI_FORMAT format, DXGI_FORMAT rtvFormat) {
    return w4_8bit(format) ? w4_unorm(format) : rtvFormat != DXGI_FORMAT_UNKNOWN ? rtvFormat : format;
}
}  // namespace

// Records each copied pass's measure (A its copy, B the check replay's image) on the deferred context, after the check
// replay of the final (the view is filled in at the atlas: w4_check_measure).
void W0::w4_pass_measures(int e) {
    if (!w4_pass_check_on(e)) return;
    const W2Eye& g = w2Frame_[e];
    int order[kW4Roles + kW4MaxExtra], slots[kW4Roles + kW4MaxExtra + 1];
    int n = w4_replay_order(order);
    std::copy(order, order + n, slots);
    slots[n++] = static_cast<int>(W4Role::Final);
    W2Eye cg = g;
    cg.f = {static_cast<float>(g.fit[0]), static_cast<float>(g.fit[1]), static_cast<float>(g.fit[2]),
            static_cast<float>(g.fit[3])};
    cg.fw = g.fit[2];
    cg.fh = g.fit[3];
    const int32_t x = static_cast<int32_t>(g.fit[0]), y = static_cast<int32_t>(g.fit[1]);
    const int32_t w = static_cast<int32_t>(g.fit[2]), h = static_cast<int32_t>(g.fit[3]);
    const int32_t shift[2] = {-x, -y}, bounds[4] = {x, y, x + w, y + h}, region[4] = {x, y, w, h};
    const uint64_t sig = w4_chain_signature(w4Chain_);
    int queued = 0;
    std::string skipped;
    for (int i = 0; i < n; ++i) {
        const int s = slots[i];
        const bool final = s == static_cast<int>(W4Role::Final);
        W4Img& a = w4Snap_[e][s];
        W4Img& b = final ? w4ChkFinal_[e] : w4ChkImg_[s];
        const W4Pass& p = w4Pass_[s];
        // (the resolve isn't replayed by the check when the eye was upscaled in place; the hardware resolve isn't a draw)
        if (!(w4SnapMask_[e] >> s & 1u) || (s == static_cast<int>(W4Role::Resolve) && (w4CheckUpEye_[e] || p.box))) {
            skipped += printf_string("%s%d", skipped.empty() ? "" : ", ", i + 1);
            continue;
        }
        const bool hdr = !w4_8bit(a.format);
        ID3D11ShaderResourceView* av = w4_view(a, w4_measure_format(a.format, a.rtvFormat));
        ID3D11ShaderResourceView* bv = w4_view(b, w4_measure_format(b.format, b.rtvFormat));
        W3Read* r = av && bv ? w3_measure(deferred_, !hdr, -1, av, shift, bounds, bv, cg, region, 3) : nullptr;
        if (!r) {
            skipped += printf_string("%s%d", skipped.empty() ? "" : ", ", i + 1);
            continue;
        }
        r->eye = e;
        r->sig = sig;
        r->passSlot = s;
        r->passHash = s < kW4Roles ? w4Chain_.hash[s] : w4Chain_.extraHash[s - kW4Roles];
        r->passBy = p.by;
        r->passIndex = i + 1;
        r->passOf = n;
        r->passHdr = hdr;
        ++queued;
    }
    log(printf_string(
        "W4 pass checks queued (session %u, frame %llu, eye %d, chain %016llx): %d of the chain's %d passes' "
        "outputs copied at their draws and measured against the replay check's (a chain by structure not "
        "proven yet)%s",
        sessions_, static_cast<unsigned long long>(current_), e, static_cast<unsigned long long>(sig), queued, n,
        skipped.empty() ? "" : (", not measured: pass " + skipped).c_str()));
}

void W0::w4_drop_snaps() {
    for (auto& row : w4Snap_)
        for (W4Img& i : row) {
            for (ID3D11ShaderResourceView*& v : i.srv) drop(v);
            drop(i.rtv);
            drop(i.tex);
            i = W4Img();
        }
    w4SnapMask_[0] = w4SnapMask_[1] = 0;
}

// A chain found by structure ran and is neither proven nor refused yet: a check frame every 30 frames until it is (one
// that failed: once its wait is over, W4Proof).
bool W0::w4_wants_check() const {
    if (!w4Settings_.on || !w2Settings_.on || !w3Settings_.on || current_ % 30 != 15)
        return false;
    for (int e = 0; e < 2; ++e) {
        if (w4DoneKnown_[e] || w4Done_[e] == UINT64_MAX || w4Done_[e] + 60 < current_)
            continue;
        if (w4Proof_.wants(w4DoneSig_[e], current_)) return true;
    }
    return false;
}

// A replay check (made at `frame`) came back for a chain (w3_read): one found by structure is proven by a PASS (shown
// from then on); a FAIL leaves it to W3's transfer and checks it again kW4RecheckFrames later, refused for the session
// after kW4CheckTries failures (W4Proof).
void W0::w4_prove(uint64_t sig, bool known, bool ok, const W3Measure& m, uint64_t frame) {
    if (known || !sig)
        return;
    const W4ProofVerdict v = w4Proof_.add(sig, ok, frame);
    const auto s = static_cast<unsigned long long>(sig);
    switch (v.kind) {
        case W4ProofVerdict::Proven:
            if (v.recheck == 0)
                log(printf_string(
                    "W4: the chain %016llx found by structure PROVEN by its replay check (mean %.2f, 95th "
                    "percentile %.2f): its focus pictures shown from now on",
                    s, m.mean, m.p95));
            else
                log(
                    printf_string("W4: the chain %016llx found by structure PROVEN on its re-check %u (mean %.2f, 95th "
                                  "percentile %.2f): its focus pictures shown from now on",
                                  s, v.recheck, m.mean, m.p95));
            break;
        case W4ProofVerdict::Failed:
            log(printf_string(
                "W4: the chain %016llx failed its replay check %u of %u (mean %.2f, 95th percentile %.2f): "
                "checked again from frame %llu, W3's transfer until then",
                s, v.failures, kW4CheckTries, m.mean, m.p95, static_cast<unsigned long long>(v.next)));
            break;
        case W4ProofVerdict::Refused:
            log(
                printf_string("W4: the chain %016llx found by structure REFUSED by its replay check (mean %.2f, 95th "
                              "percentile %.2f; %u of %u checks failed): W3's transfer for it this session (a pass's "
                              "input layout or role not the one assumed)",
                              s, m.mean, m.p95, v.failures, kW4CheckTries));
            break;
        default:
            break;
    }
}

// ---- xrEndFrame (w2_atlas) ----

bool W0::w4_compose(ID3D11DeviceContext* d, int v, int e, const W2Eye& g) {
    if (!w4Settings_.on || !w2Settings_.on)
        return false;
    ++w4c_.views;
    ++w4Since_.views;
    const bool live = w4Live_.load(std::memory_order_relaxed);
    const uint64_t frame = w2Snap_[e].frame;
    // Why this view takes W3's transfer, if it does: each reason counted (w4Reasons_), its first frame said with what the
    // eye's post showed that frame.
    std::string why;
    const bool warmUp = w2c_.frames <= kW4WarmUp;
    if (!live)
        why = "ac_w4 off live";
    else if (w4Done_[e] != frame && warmUp)
        why = "the session's first frames (the tracker learning the frame's shape: an eye's post known at its hard stop)";
    else if (w4Done_[e] != frame && w4WhyFrame_[e] == frame && !w4Why_[e].empty())
        why = w4Why_[e];
    else if (w4Done_[e] != frame) {
        if (w4_chain_ok(w4EyeChain_[e], W4Role::Final, &why))  // (else the chain's own why)
            why = "the eye's post wasn't replayed this frame";
    }
    else if (w4DoneW_[e] != g.fw || w4DoneH_[e] != g.fh)
        why = "the focus view's size changed after the replay";
    else if (!w4ToolsOk_)
        why = "W4's shaders or buffers couldn't be made";
    else if (!w4DoneKnown_[e]) {
        const W4ProofState state = w4Proof_.state(w4DoneSig_[e]);
        if (state == W4ProofState::Refused)
            why = "a chain found by structure that its replay check refused";
        else if (state == W4ProofState::Failing)
            why = "a chain found by structure that failed its replay check, checked again later";
        else if (state != W4ProofState::Proven)
            why = "a chain found by structure, not proven by a replay check yet";
    }
    ID3D11ShaderResourceView* src = why.empty() ? w4_view(w4Final_[e], w4_unorm(w4Final_[e].format)) : nullptr;
    if (why.empty() && (!src || !w2FocusFinal_[v].rtv))
        why = "the replayed final can't be read as 8-bit UNORM";
    if (!why.empty()) {
        ++w4c_.fellBack;
        ++w4Since_.fellBack;
        if (w4Reasons_.add(why, frame) && !warmUp) {  // (the first frames' reason counted, not said)
            const W4ChainSeen& c = w4EyeChain_[e];
            std::string seen;
            for (int r = 0; r < kW4Roles; ++r) {
                if (r == static_cast<int>(W4Role::Tone))
                    for (int k = 0; k < c.extras && k < kW4MaxExtra; ++k)
                        seen += printf_string("%sextra %d (by structure, draw %d%s)", seen.empty() ? "" : ", ", k + 1,
                                              c.extraOrder[k], c.extraLinked[k] ? "" : ", NOT linked");
                if (c.seen[r])
                    seen += printf_string("%s%s (%s, draw %d%s)", seen.empty() ? "" : ", ",
                                          w4_role_name(static_cast<W4Role>(r)), w4_by_name(c.by[r]), c.order[r],
                                          c.linked[r] ? "" : ", NOT linked");
            }
            log(printf_string("W4 (session %u, frame %llu, view %d = eye %d): the post not replayed: %s; W3's transfer for "
                              "this view (the first of this reason: each counted in the summaries); that frame the eye's "
                              "post showed: %s; a ResolveSubresource of the eye's scene colour %s; draws in its post %u%s",
                              sessions_, static_cast<unsigned long long>(frame), v, e, why.c_str(),
                              seen.empty() ? "no pass of the chain" : seen.c_str(),
                              w4Hw_[e].frame == frame ? "yes" : "no", w4ChainEye_ == e ? w4PostDraws_ : 0u,
                              c.miss.empty() ? "" : ("; near miss: " + c.miss).c_str()));
        }
        return false;
    }
    if (w4DoneHw_[e]) {
        ++w4c_.hardwareResolves;
        ++w4Since_.hardwareResolves;
    }
    if (!w4DoneKnown_[e]) {
        ++w4c_.byStructure;
        ++w4Since_.byStructure;
    }
    d->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    d->IASetInputLayout(nullptr);
    d->VSSetShader(w2Vs_, nullptr, 0);
    d->PSSetShader(w4CopyPs_, nullptr, 0);
    d->PSSetShaderResources(0, 1, &src);
    d->RSSetState(w4Raster_);
    const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(g.fw), static_cast<float>(g.fh), 0, 1};
    d->RSSetViewports(1, &vp);
    d->OMSetRenderTargets(1, &w2FocusFinal_[v].rtv, nullptr);
    d->Draw(3, 0);
    ID3D11ShaderResourceView* none = nullptr;
    d->PSSetShaderResources(0, 1, &none);
    d->OMSetRenderTargets(0, nullptr, nullptr);
    d->RSSetState(nullptr);
    ++w4c_.replayed;
    ++w4Since_.replayed;
    return true;
}

void W0::w4_check_measure(ID3D11DeviceContext* d, int v, int e, const W2Eye& g, ID3D11ShaderResourceView* atlas,
                          uint32_t cellX) {
    if (!w4Settings_.on || w4CheckDone_[e] != w2Snap_[e].frame || !g.fitOk)
        return;
    ID3D11ShaderResourceView* chk = w4_view(w4ChkFinal_[e], w4_unorm(w4ChkFinal_[e].format));
    if (!chk)
        return;
    W2Eye cg = g;
    cg.f = {static_cast<float>(g.fit[0]), static_cast<float>(g.fit[1]), static_cast<float>(g.fit[2]),
            static_cast<float>(g.fit[3])};
    cg.fw = g.fit[2];
    cg.fh = g.fit[3];
    const int32_t shift[2] = {static_cast<int32_t>(cellX), 0};
    const int32_t bounds[4] = {0, 0, static_cast<int32_t>(offeredW_.load()), static_cast<int32_t>(offeredH_.load())};
    const int32_t region[4] = {static_cast<int32_t>(g.fit[0]) - kW4Margin, static_cast<int32_t>(g.fit[1]) - kW4Margin,
                               static_cast<int32_t>(g.fit[2]) + 2 * kW4Margin + 1,
                               static_cast<int32_t>(g.fit[3]) + 2 * kW4Margin + 1};
    if (W3Read* r = w3_measure(d, true, v, atlas, shift, bounds, chk, cg, region, 2)) {
        r->eye = e;
        r->sig = w4DoneSig_[e];
        r->known = w4DoneKnown_[e];
        r->extras = w4DoneExtras_[e];
        r->upEye = w4CheckUpEye_[e];
    }
    for (W3Read& p : w3Reads_)  // (the pass checks of the same replay check: queued before the view was known)
        if (p.kind == 3 && p.eye == e && p.frame == w4CheckDone_[e]) p.view = v;
    ++w4c_.checks;
}

// A measure came back (w3_read): the replay check judged, the judge tallied, the split joined, a failing pair saved.
void W0::w4_result(const W3Read& r, const W3Measure& m, bool ok) {
    if (!w4Settings_.on || !w2Settings_.on)
        return;
    if (r.kind == 1)
        w4Judge_.add(m, ok);
    // The split: the judge and the check (view v, the game's eye e) and the scene (eye e) of one frame, by eye.
    const int eye = r.kind == 0 ? r.view : r.eye;
    if (eye < 0)
        return;
    W4SplitAt* at = nullptr;
    for (W4SplitAt& s : w4Splits_)
        if (s.frame == r.frame && s.eye == eye)
            at = &s;
    if (!at) {
        w4Splits_.erase(std::remove_if(w4Splits_.begin(), w4Splits_.end(),
                                       [&](const W4SplitAt& s) { return s.said || s.frame + 1200 < r.frame; }),
                        w4Splits_.end());
        if (w4Splits_.size() >= 16)
            return;
        W4SplitAt s;
        s.frame = r.frame;
        s.eye = eye;
        w4Splits_.push_back(s);
        at = &w4Splits_.back();
    }
    if (r.kind != 0)
        at->view = r.view;
    (r.kind == 0 ? at->s.sceneM : r.kind == 1 ? at->s.judgeM : at->s.checkM) = m;
    (r.kind == 0 ? at->s.scene : r.kind == 1 ? at->s.judge : at->s.check) = true;
    if (!at->said && at->s.judge && at->s.check && at->s.scene) {
        at->said = true;
        log(printf_string("W4 split (frame %llu, view %d = the game's eye %d): %s", static_cast<unsigned long long>(r.frame),
                          at->view, at->eye, w4_split_text(at->s).c_str()));
    }
}

void W0::w3_save_pair(ID3D11DeviceContext* context, const W3Read& r, const char* what) {
    if (!settings_.save || w4SavedFails_ >= kW4SaveFailMax || (!r.saveA && !r.saveB))
        return;
    ++w4SavedFails_;
    const auto n = static_cast<unsigned long long>(r.frame);
    const bool a = r.saveA && sqvfr::save_region(host_, context, r.saveA, r.saveARect,
                                                 printf_string("ac-W4-fail-frame%llu-view%d-eye-final", n, r.view).c_str());
    const bool b = r.saveB && sqvfr::save_region(host_, context, r.saveB, r.saveBRect,
                                                 printf_string("ac-W4-fail-frame%llu-view%d-%s", n, r.view, what).c_str());
    log(printf_string("ac_save (frame %llu): a failing compare's pair (view %d): the eye's final over the measured region "
                      "%s, the %s %s (the \"save\" lines name the files; %llu of %llu this session)",
                      n, r.view, a ? "queued" : "NOT queued", what, b ? "queued" : "NOT queued",
                      static_cast<unsigned long long>(w4SavedFails_), static_cast<unsigned long long>(kW4SaveFailMax)));
}

void W0::w4_summary(uint64_t frames) {
    if (!w4Settings_.on || !w2Settings_.on)
        return;
    const W4Counts& s = w4Since_;
    const double f = frames ? static_cast<double>(frames) : 1.0;
    log(printf_string("summary frame %llu: W4: %llu of %llu focus pictures by the game's own post replayed (%llu by W3's "
                      "transfer; %llu with the game's ResolveSubresource as the resolve, %llu from a chain found by "
                      "structure)%s; the transfer's reasons this session: %s; W4's GPU %s; its CPU %.3f ms a frame; replay "
                      "checks so far: %s; chains by structure proven %u, refused %u, failed and checked again %u, "
                      "re-checks %u; the judge so far: %s",
                      static_cast<unsigned long long>(current_), static_cast<unsigned long long>(s.replayed),
                      static_cast<unsigned long long>(s.views), static_cast<unsigned long long>(s.fellBack),
                      static_cast<unsigned long long>(s.hardwareResolves), static_cast<unsigned long long>(s.byStructure),
                      w4Live_.load() ? "" : " (ac_w4 off live)", w4Reasons_.text().c_str(),
                      s.gpuFrames ? printf_string("%.3f ms a frame (%llu timed)", s.gpuMs / static_cast<double>(s.gpuFrames),
                                                  static_cast<unsigned long long>(s.gpuFrames))
                                        .c_str()
                                  : "not timed yet",
                      s.cpuMs / f, w4Check_.text("W4 replay check", false).c_str(),
                      w4Proof_.count(W4ProofState::Proven), w4Proof_.count(W4ProofState::Refused),
                      w4Proof_.count(W4ProofState::Failing), w4Proof_.rechecks,
                      w4Judge_.text("W3 focus picture", true).c_str()));
    w4Since_ = W4Counts();
}

W4Tally W0::w4_tally() const {
    W4Tally t;
    t.views = w4c_.views;
    t.replayed = w4c_.replayed;
    t.fellBack = w4c_.fellBack;
    t.chain = w4ChainText_;
    t.judge = w4Judge_;
    t.check = w4Check_;
    t.checkFail = w4Check_.fail;
    t.gpuFrames = w4c_.gpuFrames;
    t.gpuMs = w4c_.gpuFrames ? w4c_.gpuMs / static_cast<double>(w4c_.gpuFrames) : 0;
    t.cpuMs = w4c_.frames ? w4c_.cpuMs / static_cast<double>(w4c_.frames) : 0;
    t.savedFails = w4SavedFails_;
    t.reasons = w4Reasons_;
    t.hardwareResolves = w4c_.hardwareResolves;
    t.byStructure = w4c_.byStructure;
    t.proven = w4Proof_.count(W4ProofState::Proven);
    t.refused = w4Proof_.count(W4ProofState::Refused);
    t.failing = w4Proof_.count(W4ProofState::Failing);
    t.rechecks = w4Proof_.rechecks;
    return t;
}

}  // namespace acmod
