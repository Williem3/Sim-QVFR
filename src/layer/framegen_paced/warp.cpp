// The paced frame generator's warp: see warp.h.
//
// Ported from AMS2 QVFR (src/proxy/framegen_warp.cpp), itself from this repository's push_map and warp_draw
// (layer/framegen.cpp), PolyForm Noncommercial License 1.0.0.
// Required Notice: Copyright 2026 hypeapps (https://github.com/hypeapps/ams2-qvfr)
// Required Notice: Copyright (c) 2026 Williem3 (https://github.com/Williem3/Sim-QVFR)
#include "layer/framegen_paced/warp.h"

#include <d3d11_1.h>
#include <d3dcompiler.h>

#include <chrono>
#include <cstring>
#include <initializer_list>

#include "log.h"
#include "layer/framegen_paced/flow.h"
#include "layer/framegen_paced/warp_shader.h"

namespace simqvfr::layer::framegen_paced::warp {

namespace {

using Microsoft::WRL::ComPtr;

// The cbuffers of warp_shader.h.
struct WarpCb {
    float outTan[4], outerTan[4], focusTan[4], size[4], focus[4], jit[4], thr[4], pushInfo[4], hist[4];
    float hrot[3][4], drift[4], look[4], area[4], focusTurn[3][4];
};
static_assert(sizeof(WarpCb) == 18 * 16);
struct PushCb {
    float scale[4], viewTan[4], prevTan[4], viewSize[4], hm[3][4], unit[4], turn[3][4];
};
static_assert(sizeof(PushCb) == 11 * 16);

struct Map {  // a texture of ours
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11UnorderedAccessView> uav;  // in rtv's place: a landing map
    ComPtr<ID3D11ShaderResourceView> srv;
    UINT w = 0, h = 0;
    uint64_t bytes = 0;
    int64_t time = 0;  // tone: its frame
};

// Views of the composed eyes and of the swapchains' images, by texture; each holds its texture.
struct CachedView {
    ID3D11Texture2D* tex = nullptr;  // compared only
    UINT slice = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11RenderTargetView> rtv;
    uint64_t used = 0;
};
constexpr int kCachedViews = 16;

struct Pipeline {
    ID3D11Device* dev = nullptr;  // compared only; everything below belongs to it
    bool failed = false;
    ComPtr<ID3DDeviceContextState> state;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> push, warp, tone, turned, want, choose, reduce;
    ComPtr<ID3D11ComputeShader> land, flow;
    ComPtr<ID3D11Buffer> warpCb, pushCb;
    ComPtr<ID3D11SamplerState> sampler, point;
    // Kept between frames, per eye.
    Map toneMap[2][2];  // frame N's and the one's before
    Map turnedMap[2];
    Map vectorsMap[2];
    int64_t flowTime[2] = {};  // the frame the vectors are for
    // Written and read within an eye's draw; per view (outer, focus).
    Map toldMap[2];   // the push by the game's vectors
    Map pushMap[2];   // the one drawn by
    Map depthMap[2];  // with flow: the depth that goes with it
    Map wantMap[2];
    Map landMap[2];
    Map flowMap;
    Map reducedMotion, reducedDepth;  // the focus view at the eye's density
    CachedView views[kCachedViews];
    uint64_t clock = 0;
};

bool useFlow = false, useSharp = true;
Pipeline pipe;
Stats counts;
int failLogs = 0;

bool fail(const char* why) {
    ++counts.failed;
    if (failLogs++ < 4) logf("framegen paced: an eye not drawn: %s", why);
    return false;
}

bool make_map(Map& m, UINT w, UINT h, DXGI_FORMAT format, UINT texelBytes, bool compute = false) {
    if (m.tex && m.w == w && m.h == h) return true;
    counts.bytes -= m.bytes;
    m = Map{};
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = d.ArraySize = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | (compute ? D3D11_BIND_UNORDERED_ACCESS : D3D11_BIND_RENDER_TARGET);
    if (FAILED(pipe.dev->CreateTexture2D(&d, nullptr, &m.tex)) ||
        FAILED(compute ? pipe.dev->CreateUnorderedAccessView(m.tex.Get(), nullptr, &m.uav)
                       : pipe.dev->CreateRenderTargetView(m.tex.Get(), nullptr, &m.rtv)) ||
        FAILED(pipe.dev->CreateShaderResourceView(m.tex.Get(), nullptr, &m.srv))) {
        m = Map{};
        return false;
    }
    m.w = w;
    m.h = h;
    m.bytes = (uint64_t)w * h * texelBytes;
    counts.bytes += m.bytes;
    return true;
}

CachedView& view_of(ID3D11Texture2D* tex, UINT slice, DXGI_FORMAT format) {
    CachedView* old = &pipe.views[0];
    for (CachedView& v : pipe.views) {
        if (v.tex == tex && v.slice == slice && v.format == format) {
            v.used = ++pipe.clock;
            return v;
        }
        if (v.used < old->used) old = &v;
    }
    *old = CachedView{};
    old->tex = tex;
    old->slice = slice;
    old->format = format;
    old->used = ++pipe.clock;
    return *old;
}
ID3D11ShaderResourceView* srv_of(ID3D11Texture2D* tex, UINT slice, DXGI_FORMAT format) {
    CachedView& v = view_of(tex, slice, format);
    if (!v.srv) {
        D3D11_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = format;
        d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray = {0, 1, slice, 1};
        pipe.dev->CreateShaderResourceView(tex, &d, &v.srv);
    }
    if (!v.srv) v = CachedView{};
    return v.srv.Get();
}
ID3D11RenderTargetView* rtv_of(ID3D11Texture2D* tex, UINT slice, DXGI_FORMAT format) {
    CachedView& v = view_of(tex, slice, format);
    if (!v.rtv) {
        D3D11_RENDER_TARGET_VIEW_DESC d{};
        d.Format = format;
        d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
        d.Texture2DArray = {0, slice, 1};
        pipe.dev->CreateRenderTargetView(tex, &d, &v.rtv);
    }
    if (!v.rtv) v = CachedView{};
    return v.rtv.Get();
}

void rows(const float (&m)[9], float (&to)[3][4]) {
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) to[r][c] = m[r * 3 + c];
}

// One pass over w x h pixels at `x`, `y`; leaves no input or target bound.
void pass(ID3D11DeviceContext* c, std::initializer_list<ID3D11RenderTargetView*> to, UINT w, UINT h,
          ID3D11PixelShader* ps, UINT first, std::initializer_list<ID3D11ShaderResourceView*> in, UINT x = 0,
          UINT y = 0) {
    const D3D11_VIEWPORT vp{(float)x, (float)y, (float)w, (float)h, 0, 1};
    c->RSSetViewports(1, &vp);
    c->OMSetRenderTargets((UINT)to.size(), to.begin(), nullptr);
    c->PSSetShaderResources(first, (UINT)in.size(), in.begin());
    c->PSSetShader(ps, nullptr, 0);
    c->Draw(3, 0);
    ID3D11ShaderResourceView* none[16] = {};
    c->PSSetShaderResources(first, (UINT)in.size(), none);
    c->OMSetRenderTargets(0, nullptr, nullptr);
}
// One compute pass over w x h texels, an output at `slot`; leaves none bound.
void compute(ID3D11DeviceContext* c, ID3D11ComputeShader* cs, UINT w, UINT h, UINT slot, ID3D11UnorderedAccessView* out,
             UINT first, std::initializer_list<ID3D11ShaderResourceView*> in) {
    ID3D11ShaderResourceView* none[16] = {};
    ID3D11UnorderedAccessView* noOut = nullptr;
    c->CSSetShader(cs, nullptr, 0);
    c->CSSetUnorderedAccessViews(slot, 1, &out, nullptr);
    c->CSSetShaderResources(first, (UINT)in.size(), in.begin());
    c->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    c->CSSetShaderResources(first, (UINT)in.size(), none);
    c->CSSetUnorderedAccessViews(slot, 1, &noOut, nullptr);
}

Geometry geometry_of(const EyeSource& s, const ViewSource& v) {
    Geometry g;
    memcpy(g.outTan, s.tan, sizeof(g.outTan));
    memcpy(g.viewTan, v.tan, sizeof(g.viewTan));
    g.outW = (float)s.w;
    g.outH = (float)s.h;
    g.viewW = (float)v.w;
    g.viewH = (float)v.h;
    return g;
}

// `drift`: the push takes the eye's own move in. With flow that waits for choose_ps.
void set_view(ID3D11DeviceContext* c, const EyeSource& s, const ViewSource& v, const Head& head, bool drift) {
    PushCb k{};
    const Vec2 scale = vector_scale(geometry_of(s, v));
    k.scale[0] = scale.x;
    k.scale[1] = scale.y;
    k.scale[2] = v.jitter[0];
    k.scale[3] = v.jitter[1];
    memcpy(k.viewTan, v.tan, sizeof(k.viewTan));
    memcpy(k.prevTan, v.prevTan, sizeof(k.prevTan));
    k.viewSize[0] = (float)v.w;
    k.viewSize[1] = (float)v.h;
    k.viewSize[2] = v.headInVectors ? 1.0f : 0.0f;
    k.viewSize[3] = drift ? 1.0f : 0.0f;
    k.unit[0] = v.unit[0];
    k.unit[1] = v.unit[1];
    rows(v.turn, k.turn);
    rows(head.turn, k.hm);
    for (int r = 0; r < 3; ++r) k.hm[r][3] = head.move[r];
    c->UpdateSubresource(pipe.pushCb.Get(), 0, nullptr, &k, 0, 0);
}

bool valid_tan(const float (&t)[4]) {
    return t[1] > t[0] && t[2] > t[3];
}
bool usable(const ViewSource& v) {
    return v.motion && v.depth && v.w && v.h && valid_tan(v.tan) && valid_tan(v.prevTan);
}

UINT half_of(uint32_t v) {
    return (v + 1) / 2;
}

// The eye's pixels across the view: what its maps need at most. False: the view is not denser (by 10%). Within 2 of the
// size made before that one stays, so a window that moves does not make the maps again.
bool reduced_size(const EyeSource& s, const ViewSource& v, UINT& w, UINT& h) {
    const double px = (double)s.w * (v.tan[1] - v.tan[0]) / (s.tan[1] - s.tan[0]);
    const double py = (double)s.h * (v.tan[2] - v.tan[3]) / (s.tan[2] - s.tan[3]);
    if (v.w <= px * 1.1 && v.h <= py * 1.1) return false;
    w = (UINT)std::clamp(std::ceil(px), 1.0, (double)v.w);
    h = (UINT)std::clamp(std::ceil(py), 1.0, (double)v.h);
    const Map& m = pipe.reducedMotion;
    if (m.tex && std::abs((int)m.w - (int)w) <= 2 && std::abs((int)m.h - (int)h) <= 2) w = m.w, h = m.h;
    return true;
}
// The focus view as read at the reduced maps' size: their textures, its jitter in their texels.
void use_reduced(ViewSource& v) {
    const Map &motion = pipe.reducedMotion, &depth = pipe.reducedDepth;
    v.jitter[0] *= (float)motion.w / (float)v.w;
    v.jitter[1] *= (float)motion.h / (float)v.h;
    v.unit[0] = v.unit[1] = 1;
    v.motion = motion.srv;
    v.depth = depth.srv;
    v.w = motion.w;
    v.h = motion.h;
}
// Fills the reduced maps from the full view `v`.
void reduce(ID3D11DeviceContext* c, const ViewSource& v) {
    const Map &motion = pipe.reducedMotion, &depth = pipe.reducedDepth;
    PushCb k{};
    k.viewSize[0] = (float)motion.w;
    k.viewSize[1] = (float)motion.h;
    k.unit[0] = v.unit[0];
    k.unit[1] = v.unit[1];
    c->UpdateSubresource(pipe.pushCb.Get(), 0, nullptr, &k, 0, 0);
    pass(c, {motion.rtv.Get(), depth.rtv.Get()}, motion.w, motion.h, pipe.reduce.Get(), 1,
         {v.motion.Get(), v.depth.Get()});
}
// The eye's tone maps of frame N and of the one before: their index, -1 without.
void find_tones(int eye, const EyeSource& s, int& now, int& before) {
    now = before = -1;
    for (int k = 0; k < 2; ++k) {
        const Map& m = pipe.toneMap[eye][k];
        if (!m.tex || m.w != half_of(s.w) || m.h != half_of(s.h)) continue;
        if (s.beforeTime > 0 && m.time == s.beforeTime) before = k;
        if (m.time == s.time) now = k;
    }
}

// `flow`: the optical flow's vectors are in, so the colour check has nothing to add.
void set_warp(ID3D11DeviceContext* c, const EyeSource& s, const ViewSource* focus, bool before, bool flow,
              float fraction, const Head& head) {
    const Thresholds t = thresholds_of(kSuppression);
    WarpCb k{};
    memcpy(k.outTan, s.tan, sizeof(k.outTan));
    memcpy(k.outerTan, s.outer.tan, sizeof(k.outerTan));
    k.size[0] = (float)s.w;
    k.size[1] = (float)s.h;
    k.size[2] = (float)s.outer.w;
    k.size[3] = (float)s.outer.h;
    k.jit[0] = s.outer.jitter[0];
    k.jit[1] = s.outer.jitter[1];
    if (focus) {
        memcpy(k.focusTan, focus->tan, sizeof(k.focusTan));
        k.focus[0] = 1;
        k.focus[1] = s.feather;
        k.focus[2] = (float)focus->w;
        k.focus[3] = (float)focus->h;
        k.jit[2] = focus->jitter[0];
        k.jit[3] = focus->jitter[1];
        rows(focus->turn, k.focusTurn);
    }
    k.thr[0] = t.residualPx;
    k.thr[1] = t.motionPx;
    k.thr[2] = t.depthRatio;
    k.thr[3] = t.on ? 1.0f : 0.0f;
    k.pushInfo[0] = fraction;
    k.pushInfo[1] = (float)s.w * kMotionLimit;
    k.pushInfo[2] = s.outer.depthTerms[0];
    k.pushInfo[3] = s.outer.depthTerms[1];
    k.hist[0] = before && !flow ? 1.0f : 0.0f;
    k.hist[1] = (float)half_of(s.w);
    k.hist[2] = (float)half_of(s.h);
    k.hist[3] = kColourMismatch;
    rows(head.turn, k.hrot);
    memcpy(k.drift, s.drift, sizeof(s.drift));
    k.drift[3] = s.drift[0] || s.drift[1] || s.drift[2] ? 1.0f : 0.0f;
    k.look[0] = useSharp ? 1.0f : 0.0f;
    D3D11_TEXTURE2D_DESC d{};
    s.colour->GetDesc(&d);
    k.area[0] = (float)s.x;
    k.area[1] = (float)s.y;
    k.area[2] = 1.0f / (float)d.Width;
    k.area[3] = 1.0f / (float)d.Height;
    c->UpdateSubresource(pipe.warpCb.Get(), 0, nullptr, &k, 0, 0);
}

// The shaders' code: compiled at the first use, kept for the process's later sessions.
enum Entry { kFull, kPush, kReduce, kTone, kTurned, kWant, kChoose, kWarp, kLand, kFlow, kEntries };
struct Bytecode {
    ComPtr<ID3DBlob> blobs[kEntries];
    bool made = false;
    const void* data(Entry e) const { return blobs[e]->GetBufferPointer(); }
    SIZE_T size(Entry e) const { return blobs[e]->GetBufferSize(); }
};
Bytecode compile_all() {
    constexpr struct {
        const char *entry, *profile;
    } kNames[kEntries] = {{"full_vs", "vs_5_0"},   {"push_ps", "ps_5_0"},   {"reduce_ps", "ps_5_0"},
                          {"tone_ps", "ps_5_0"},   {"turned_ps", "ps_5_0"}, {"want_ps", "ps_5_0"},
                          {"choose_ps", "ps_5_0"}, {"warp_ps", "ps_5_0"},   {"land_cs", "cs_5_0"},
                          {"flow_cs", "cs_5_0"}};
    Bytecode code;
    const auto from = std::chrono::steady_clock::now();
    for (int e = 0; e < kEntries; ++e) {
        ComPtr<ID3DBlob> errors;
        if (FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "framegen-paced", nullptr, nullptr, kNames[e].entry,
                              kNames[e].profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code.blobs[e], &errors))) {
            logf("framegen paced: the warp's shader %s didn't compile: %s", kNames[e].entry,
                 errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
            return code;
        }
    }
    code.made = true;
    logf("framegen paced: the warp's shaders compiled in %.0f ms",
         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count());
    return code;
}
const Bytecode& bytecode() {
    static const Bytecode code = compile_all();
    return code;
}

// The module's own pipeline state in the context's place.
class OwnState {
  public:
    explicit OwnState(ID3D11DeviceContext* c) {
        if (FAILED(c->QueryInterface(IID_PPV_ARGS(&c1_)))) return;
        c1_->SwapDeviceContextState(pipe.state.Get(), &game_);
        ID3D11SamplerState* samplers[2] = {pipe.sampler.Get(), pipe.point.Get()};
        ID3D11Buffer* cb[2] = {pipe.warpCb.Get(), pipe.pushCb.Get()};
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c->VSSetShader(pipe.vs.Get(), nullptr, 0);
        c->PSSetSamplers(0, 2, samplers);
        c->PSSetConstantBuffers(0, 2, cb);
        c->CSSetConstantBuffers(0, 2, cb);
    }
    ~OwnState() {
        if (c1_) c1_->SwapDeviceContextState(game_.Get(), nullptr);
    }
    OwnState(const OwnState&) = delete;
    OwnState& operator=(const OwnState&) = delete;
    explicit operator bool() const { return c1_ != nullptr; }

  private:
    ComPtr<ID3D11DeviceContext1> c1_;
    ComPtr<ID3DDeviceContextState> game_;
};

}  // namespace

bool ready(ID3D11DeviceContext* c) {
    if (!c) return false;
    ComPtr<ID3D11Device> dev;
    c->GetDevice(&dev);
    if (dev.Get() != pipe.dev) {
        release();
        pipe.dev = dev.Get();
    }
    if (pipe.failed) return false;
    if (pipe.warp) return true;
    pipe.failed = true;
    const Bytecode& code = bytecode();
    if (!code.made) return false;
    ComPtr<ID3D11Device1> dev1;
    ComPtr<ID3D11DeviceContext1> c1;
    const D3D_FEATURE_LEVEL level = dev->GetFeatureLevel();
    const UINT flags = dev->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED
                           ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED
                           : 0;
    D3D11_BUFFER_DESC b{};
    b.Usage = D3D11_USAGE_DEFAULT;
    b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    HRESULT hr = dev.As(&dev1);
    if (SUCCEEDED(hr)) hr = c->QueryInterface(IID_PPV_ARGS(&c1));
    if (SUCCEEDED(hr))
        hr = dev1->CreateDeviceContextState(flags, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr,
                                            &pipe.state);
    const auto pixel = [&](Entry e, ComPtr<ID3D11PixelShader>& to) {
        if (SUCCEEDED(hr)) hr = dev->CreatePixelShader(code.data(e), code.size(e), nullptr, &to);
    };
    if (SUCCEEDED(hr)) hr = dev->CreateVertexShader(code.data(kFull), code.size(kFull), nullptr, &pipe.vs);
    pixel(kPush, pipe.push);
    pixel(kTone, pipe.tone);
    pixel(kTurned, pipe.turned);
    pixel(kWant, pipe.want);
    pixel(kChoose, pipe.choose);
    pixel(kReduce, pipe.reduce);
    if (SUCCEEDED(hr)) hr = dev->CreateComputeShader(code.data(kFlow), code.size(kFlow), nullptr, &pipe.flow);
    if (SUCCEEDED(hr)) hr = dev->CreateComputeShader(code.data(kLand), code.size(kLand), nullptr, &pipe.land);
    if (SUCCEEDED(hr)) hr = dev->CreateSamplerState(&sd, &pipe.sampler);
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    if (SUCCEEDED(hr)) hr = dev->CreateSamplerState(&sd, &pipe.point);
    b.ByteWidth = sizeof(WarpCb);
    if (SUCCEEDED(hr)) hr = dev->CreateBuffer(&b, nullptr, &pipe.warpCb);
    b.ByteWidth = sizeof(PushCb);
    if (SUCCEEDED(hr)) hr = dev->CreateBuffer(&b, nullptr, &pipe.pushCb);
    pixel(kWarp, pipe.warp);
    if (FAILED(hr)) {
        logf("framegen paced: the warp's shaders and states could not be made (0x%08lX)", (unsigned long)hr);
        return false;
    }
    pipe.failed = false;
    return true;
}

void use_flow(bool on) {
    useFlow = on;
}
void use_sharp(bool on) {
    useSharp = on;
}

bool prepare(ID3D11DeviceContext* c, int eye, const EyeSource& s, DXGI_FORMAT format) {
    if (eye < 0 || eye > 1 || !s.colour || !s.w || !s.h || !valid_tan(s.tan) || !ready(c)) return false;
    ID3D11ShaderResourceView* colour = srv_of(s.colour.Get(), s.slice, format);
    if (!colour) return false;
    const UINT w = half_of(s.w), h = half_of(s.h);
    int now, before;
    find_tones(eye, s, now, before);
    const bool flow = useFlow && !flow::off() && before >= 0 && pipe.flowTime[eye] != s.time;
    if (now >= 0 && !flow) return true;
    // The flow unit holds the textures it was given.
    for (const Map* m : {&pipe.toneMap[eye][0], &pipe.toneMap[eye][1]})
        if (m->tex && (m->w != w || m->h != h)) flow::release();
    const OwnState own(c);
    if (!own) return false;
    set_warp(c, s, nullptr, before >= 0, false, kFraction, head_of(s.pose, s.before));
    if (now < 0) {
        now = before == 0 ? 1 : 0;
        Map& m = pipe.toneMap[eye][now];
        m.time = 0;
        if (!make_map(m, w, h, flow::kImageFormat, 1)) return false;
        pass(c, {m.rtv.Get()}, w, h, pipe.tone.Get(), 0, {colour});
        m.time = s.time;
    }
    if (!flow || now == before) return true;
    Map &turned = pipe.turnedMap[eye], &vectors = pipe.vectorsMap[eye];
    if (!make_map(turned, w, h, flow::kImageFormat, 1) ||
        !make_map(vectors, flow::cells(w), flow::cells(h), flow::kVectorFormat, 4))
        return true;
    pass(c, {turned.rtv.Get()}, w, h, pipe.turned.Get(), 5, {pipe.toneMap[eye][before].srv.Get()});
    pipe.flowTime[eye] = 0;
    if (flow::run(c, pipe.toneMap[eye][now].tex.Get(), turned.tex.Get(), vectors.tex.Get(), w, h))
        pipe.flowTime[eye] = s.time;
    return true;
}

bool draw(ID3D11DeviceContext* c, int eye, const EyeSource& s, ID3D11Texture2D* target, DXGI_FORMAT format,
          float fraction) {
    if (eye < 0 || eye > 1 || !s.colour || !target || !s.w || !s.h) return fail("no image");
    if (!usable(s.outer) || !valid_tan(s.tan)) return fail("no vectors or field of view");
    if (!ready(c)) return fail("no shaders");
    ID3D11ShaderResourceView* colour = srv_of(s.colour.Get(), s.slice, format);
    ID3D11RenderTargetView* rtv = rtv_of(target, s.slice, format);
    if (!colour || !rtv) return fail("no view of the eye's image or of the target in its format");
    prepare(c, eye, s, format);
    int now, before;
    find_tones(eye, s, now, before);
    bool flow = useFlow && now >= 0 && before >= 0 && pipe.flowTime[eye] == s.time;

    ViewSource focus = s.focus;
    const ViewSource* views[2] = {&s.outer, &focus};
    const int count = s.hasFocus && usable(s.focus) ? 2 : 1;
    UINT rw = 0, rh = 0;
    const bool reduced = count == 2 && reduced_size(s, s.focus, rw, rh) &&
                         make_map(pipe.reducedMotion, rw, rh, DXGI_FORMAT_R16G16_FLOAT, 4) &&
                         make_map(pipe.reducedDepth, rw, rh, DXGI_FORMAT_R32_FLOAT, 4);
    if (reduced) use_reduced(focus);
    bool made = true;
    for (int v = 0; v < count && made; ++v)
        made = make_map(pipe.pushMap[v], views[v]->w, views[v]->h, DXGI_FORMAT_R16G16_FLOAT, 4) &&
               make_map(pipe.landMap[v], views[v]->w, views[v]->h, DXGI_FORMAT_R32_UINT, 4, true);
    if (!made) return fail("no texture for the push");
    const Map& vectors = pipe.vectorsMap[eye];
    flow = flow && make_map(pipe.flowMap, vectors.w, vectors.h, DXGI_FORMAT_R16G16_FLOAT, 4, true);
    for (int v = 0; v < count && flow; ++v)
        flow = make_map(pipe.toldMap[v], views[v]->w, views[v]->h, DXGI_FORMAT_R16G16_FLOAT, 4) &&
               make_map(pipe.depthMap[v], views[v]->w, views[v]->h, DXGI_FORMAT_R32_FLOAT, 4) &&
               make_map(pipe.wantMap[v], views[v]->w, views[v]->h, DXGI_FORMAT_R8_UNORM, 1);

    const OwnState own(c);
    if (!own) return fail("no Direct3D 11.1 context");
    const Head head = head_of(s.pose, s.before);
    if (reduced) reduce(c, s.focus);
    set_warp(c, s, count == 2 ? &focus : nullptr, before >= 0, flow, fraction, head);
    if (flow) compute(c, pipe.flow.Get(), vectors.w, vectors.h, 1, pipe.flowMap.uav.Get(), 10, {vectors.srv.Get()});
    ID3D11ShaderResourceView* depth[2] = {};
    for (int v = 0; v < count; ++v) {
        const UINT w = views[v]->w, h = views[v]->h;
        const Map& push = pipe.pushMap[v];
        depth[v] = views[v]->depth.Get();
        set_view(c, s, *views[v], head_in_view(head, views[v]->turn, views[v]->prevTurn), !flow);
        pass(c, {(flow ? pipe.toldMap[v] : push).rtv.Get()}, w, h, pipe.push.Get(), 1,
             {views[v]->motion.Get(), depth[v]});
        if (flow) {
            ID3D11ShaderResourceView* told = pipe.toldMap[v].srv.Get();
            pass(c, {pipe.wantMap[v].rtv.Get()}, w, h, pipe.want.Get(), 1,
                 {told, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, pipe.toneMap[eye][now].srv.Get(),
                  pipe.turnedMap[eye].srv.Get(), nullptr, pipe.flowMap.srv.Get()});
            pass(c, {push.rtv.Get(), pipe.depthMap[v].rtv.Get()}, w, h, pipe.choose.Get(), 1,
                 {told, depth[v], nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                  pipe.flowMap.srv.Get(), pipe.wantMap[v].srv.Get()});
            depth[v] = pipe.depthMap[v].srv.Get();
        }
        const UINT nowhere[4] = {UINT_MAX, UINT_MAX, UINT_MAX, UINT_MAX};
        c->ClearUnorderedAccessViewUint(pipe.landMap[v].uav.Get(), nowhere);
        compute(c, pipe.land.Get(), w, h, 0, pipe.landMap[v].uav.Get(), 1, {push.srv.Get(), depth[v]});
    }
    pass(c, {rtv}, s.w, s.h, pipe.warp.Get(), 0,
         {colour, pipe.pushMap[0].srv.Get(), depth[0], count == 2 ? pipe.pushMap[1].srv.Get() : nullptr, depth[1],
          before >= 0 ? pipe.toneMap[eye][before].srv.Get() : nullptr, pipe.landMap[0].srv.Get(),
          count == 2 ? pipe.landMap[1].srv.Get() : nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
          s.outer.depth.Get(), count == 2 ? s.focus.depth.Get() : nullptr},
         s.x, s.y);
    ++counts.drawn;
    counts.withFocus += count == 2;
    counts.checked += before >= 0;
    counts.withFlow += flow;
    counts.focusReduced += reduced;
    return true;
}

void forget_views() {
    for (CachedView& v : pipe.views) v = CachedView{};
}

Stats stats() {
    return counts;
}

void release() {
    flow::release();
    pipe = Pipeline{};
    counts.bytes = 0;
    failLogs = 0;
}

}  // namespace simqvfr::layer::framegen_paced::warp
