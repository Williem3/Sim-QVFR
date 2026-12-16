#include "upscale_service.h"

#include <windows.h>

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>

#include "../log.h"
#include "../mod_api/mod.hpp"
#include "context_hooks.h"
#include "d3d11_state.h"
#include "dlss_math.h"
#include "fsr_upscale.h"
#include "ngx_dlss.h"
#include "upscaler_owner.h"

namespace simqvfr::upscale {

namespace {

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

// The depth handed over, at the view's origin, into the core's R32_FLOAT texture of the render size (NGX and FSR take
// whole textures; a depth-stencil resource can't be box-copied, and a typeless D24S8 can't be copied into R32F).
constexpr char kDepthShader[] = R"(
cbuffer C : register(b0) { int4 origin; };
Texture2D<float> depthIn : register(t0);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float ps(float4 pos : SV_Position) : SV_Target0 { return depthIn.Load(int3(int2(pos.xy) + origin.xy, 0)); }
)";

constexpr unsigned long long kNoFrame = ~0ull;
constexpr float kDefaultFovY = 1.5707963f;  // 90 degrees, where the mod hands none
constexpr int32_t kMaxRectSide = 16384;     // D3D11's largest texture side: no rectangle is larger
// A create's result when the core's own textures for the feature couldn't be made (not NGX's or FSR's answer).
constexpr unsigned kTexturesFailed = 0x5155ff01;

std::atomic<int> settleMs{500};

// The [dlss] settings the service honours, the rest cleared: a change of one game's own settings (light glow, the
// cars' motion) is no change here. The DLL's folder is taken at the start only.
DlssSettings honoured(const DlssSettings& in) {
    DlssSettings s;
    s.on = in.on;
    s.upscaler = in.upscaler;
    s.focusScale = in.focusScale;
    s.focusPreset = in.focusPreset;
    s.eyePreset = in.eyePreset;
    s.textureSharpening = in.textureSharpening;
    s.fsrVersion = in.fsrVersion;
    s.lightGlow = s.carMotion = 0;
    s.carVectors = false;
    return s;
}

// What a view's feature is made for; another of any of these makes it again.
struct Desc {
    unsigned w = 0, h = 0, ow = 0, oh = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    bool reversed = false, infinite = false, hdr = true;
    int preset = 0;    // NGX's (DLSS only)
    int kind = 0;      // SQVFR_UPSCALE_*
    int provider = 0;  // [dlss] fsr_version (FSR only)
    bool operator==(const Desc&) const = default;
    bool same_but_size(const Desc& o) const {
        Desc a = *this, b = o;
        a.w = a.h = a.ow = a.oh = b.w = b.h = b.ow = b.oh = 0;
        return a == b;
    }
};

// A view's feature: the backend's handle and the textures it reads and writes. Under DLSS the core's own; under FSR the
// textures it shares with our D3D12 device (the colour too: FSR reads no sub-rectangle).
struct Feature {
    void* handle = nullptr;
    ComPtr<ID3D11Texture2D> colour, depth, vectors, output;
    ComPtr<ID3D11RenderTargetView> depthRtv;
};

// NGX and FSR (or the tests' fake) behind one face.
class Backend {
  public:
    virtual ~Backend() = default;
    virtual bool ngx_built() = 0;
    virtual bool fsr_built() = 0;
    virtual unsigned vendor(ID3D11Device* device) = 0;
    virtual bool start(ID3D11Device* device, int kind, const DlssSettings& s, const std::wstring& folder,
                       std::string& why) = 0;
    virtual void provider(int fsrVersion) = 0;
    virtual std::string provider_name() = 0;
    virtual std::string providers() = 0;
    virtual bool create(ID3D11DeviceContext* context, int view, const Desc& d, Feature& f, unsigned& result) = 0;
    virtual bool evaluate(ID3D11DeviceContext* context, Feature& f, const testing::Eval& e, unsigned& result) = 0;
    virtual void release(ID3D11DeviceContext* context, int kind, Feature& f) = 0;
    virtual void frame(bool fsr) = 0;
    virtual void shutdown(ID3D11Device* device, ID3D11DeviceContext* context, bool ngx, bool fsr) = 0;
};

bool make_texture(ID3D11Device* device, ComPtr<ID3D11Texture2D>& t, unsigned w, unsigned h, DXGI_FORMAT format,
                  UINT bind) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w, td.Height = h, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Format = format;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = bind;
    return SUCCEEDED(device->CreateTexture2D(&td, nullptr, &t));
}

// The core's own depth, vectors and output (DLSS's: NGX writes the output as a typed unordered-access texture).
bool make_own(ID3D11Device* device, const Desc& d, Feature& f, bool outputUav) {
    const UINT readWrite = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    return make_texture(device, f.depth, d.w, d.h, DXGI_FORMAT_R32_FLOAT, readWrite) &&
           make_texture(device, f.vectors, d.w, d.h, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE) &&
           make_texture(device, f.output, d.ow, d.oh, d.format,
                        readWrite | (outputUav ? D3D11_BIND_UNORDERED_ACCESS : 0u));
}

class Real final : public Backend {
  public:
    bool ngx_built() override { return ngx::built_in(); }
    bool fsr_built() override { return fsr::built_in(); }
    unsigned vendor(ID3D11Device* device) override { return fsr::adapter_vendor(device); }
    bool start(ID3D11Device* device, int kind, const DlssSettings& s, const std::wstring& folder,
               std::string& why) override {
        if (kind == SQVFR_UPSCALE_DLSS) {
            const std::wstring data = (std::filesystem::path(log_directory()) / L"ngx").wstring();
            return ngx::start(device, folder.c_str(), data.c_str(), why);
        }
        const fsr::Provider p = s.fsrVersion == 3 ? fsr::Provider::Fsr3 : fsr::Provider::Newest;
        return fsr::start(device, L"", p, why);
    }
    void provider(int fsrVersion) override {
        fsr::set_provider(fsrVersion == 3 ? fsr::Provider::Fsr3 : fsr::Provider::Newest);
    }
    std::string provider_name() override { return fsr::provider_in_use(); }
    std::string providers() override { return fsr::providers(); }
    bool create(ID3D11DeviceContext* context, int, const Desc& d, Feature& f, unsigned& result) override {
        ComPtr<ID3D11Device> device;
        context->GetDevice(&device);
        if (d.kind == SQVFR_UPSCALE_FSR) {
            auto* v = fsr::create(d.w, d.h, d.ow, d.oh, d.format, d.reversed, d.infinite, result, d.hdr, false);
            if (!v) return false;
            const fsr::Textures t = fsr::textures(v);
            f.handle = v;
            f.colour = t.colour, f.depth = t.depth, f.vectors = t.vectors, f.output = t.output;
            return true;
        }
        if (!make_own(device.Get(), d, f, true)) {
            result = kTexturesFailed;
            return false;
        }
        f.handle = ngx::create(context, d.w, d.h, d.ow, d.oh, d.reversed, d.preset, result, d.hdr);
        return f.handle != nullptr;
    }
    bool evaluate(ID3D11DeviceContext* context, Feature& f, const testing::Eval& e, unsigned& result) override {
        if (e.kind == SQVFR_UPSCALE_FSR) {
            fsr::Evaluation fe;
            fe.width = e.width, fe.height = e.height;
            fe.jitterX = e.jitterX, fe.jitterY = e.jitterY;
            fe.reset = e.reset;
            fe.cameraNear = e.nearM, fe.cameraFar = e.farM, fe.fovY = e.fovY, fe.frameMs = e.frameMs;
            return fsr::evaluate(context, static_cast<fsr::View*>(f.handle), fe, result);
        }
        ngx::Evaluation ne;
        ne.colour = e.colour;
        ne.colourX = e.colourX, ne.colourY = e.colourY;
        ne.depth = f.depth.Get();
        ne.vectors = f.vectors.Get();
        ne.output = f.output.Get();
        ne.width = e.width, ne.height = e.height;
        ne.jitterX = e.jitterX, ne.jitterY = e.jitterY;
        ne.reset = e.reset;
        return ngx::evaluate(context, static_cast<ngx::Feature*>(f.handle), ne, result);
    }
    void release(ID3D11DeviceContext* context, int kind, Feature& f) override {
        if (kind == SQVFR_UPSCALE_FSR) {
            IUnknown* const keep[] = {f.colour.Get(), f.depth.Get(), f.vectors.Get(), f.output.Get(), f.depthRtv.Get()};
            fsr::release(context, static_cast<fsr::View*>(f.handle), keep, static_cast<unsigned>(std::size(keep)));
        } else {
            ngx::release(static_cast<ngx::Feature*>(f.handle));
        }
    }
    void frame(bool fsrOn) override {
        if (fsrOn) fsr::collect();
    }
    // Also after a start that failed: the layers forget it, so a later session tries again.
    void shutdown(ID3D11Device* device, ID3D11DeviceContext* context, bool ngxTried, bool fsrTried) override {
        if (ngxTried) ngx::shutdown(device);
        if (fsrTried) fsr::shutdown(context);
    }
};

// The device a context belongs to (the pointer only: the fake records it).
void* device_of(ID3D11DeviceContext* context) {
    if (!context) return nullptr;
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    return device.Get();
}

// The tests' stand-in: no NGX or FSR; under FSR it makes the shared textures itself, on the game's device.
class FakeBackend final : public Backend {
  public:
    explicit FakeBackend(testing::Fake* f) : f_(f) {}
    bool ngx_built() override { return true; }
    bool fsr_built() override { return true; }
    unsigned vendor(ID3D11Device*) override { return f_->vendor; }
    bool start(ID3D11Device*, int kind, const DlssSettings&, const std::wstring&, std::string& why) override {
        ++f_->starts;
        if (f_->onStart) f_->onStart();
        const bool ok = kind == SQVFR_UPSCALE_DLSS ? f_->dlssStarts : f_->fsrStarts;
        if (!ok) why = kind == SQVFR_UPSCALE_DLSS ? "the fake NGX didn't start" : "the fake FSR didn't start";
        return ok;
    }
    void provider(int) override {}
    std::string provider_name() override { return "fake FSR"; }
    std::string providers() override { return "fake FSR"; }
    bool create(ID3D11DeviceContext* context, int view, const Desc& d, Feature& f, unsigned& result) override {
        testing::Eval e;
        e.kind = d.kind, e.view = view, e.width = d.w, e.height = d.h, e.outWidth = d.ow, e.outHeight = d.oh;
        e.reversed = d.reversed, e.infinite = d.infinite, e.hdr = d.hdr, e.preset = d.preset;
        f_->lastCreate = e;
        result = 0xbad00001;
        if (f_->create && !f_->create(e)) return false;
        ComPtr<ID3D11Device> device;
        context->GetDevice(&device);
        // DLSS's output as the real path makes it (typed UAV); FSR's shared textures are made on D3D12 by AMD's side.
        if (!make_own(device.Get(), d, f, d.kind == SQVFR_UPSCALE_DLSS)) {
            result = kTexturesFailed;
            return false;
        }
        if (d.kind == SQVFR_UPSCALE_FSR &&
            !make_texture(device.Get(), f.colour, d.w, d.h, d.format, D3D11_BIND_SHADER_RESOURCE))
            return false;
        f.handle = this;
        ++f_->created;
        result = 0;
        return true;
    }
    bool evaluate(ID3D11DeviceContext* context, Feature&, const testing::Eval& e, unsigned& result) override {
        result = 0;
        const bool ok = !f_->evaluate || f_->evaluate(context, e);
        if (ok) ++f_->evaluated;
        return ok;
    }
    void release(ID3D11DeviceContext* context, int, Feature&) override {
        ++f_->released;
        f_->releaseDevice = device_of(context);
    }
    void frame(bool) override { ++f_->frames; }
    void shutdown(ID3D11Device*, ID3D11DeviceContext* context, bool ngxTried, bool fsrTried) override {
        f_->shutdowns += (ngxTried ? 1 : 0) + (fsrTried ? 1 : 0);
        f_->shutdownDevice = device_of(context);
    }

  private:
    testing::Fake* f_;
};

struct Slot {
    Feature f;
    bool made = false;
    Desc desc;
    bool refusedSet = false;
    Desc refused;
    bool askedSet = false;
    Desc asked;    // the last one an evaluation asked for (a new size of it settles, feature or not)
    Desc waiting;  // a new size waiting to hold
    unsigned long long waitSince = 0;
    bool waitSet = false;
    bool fovSaid = false;
    std::string refusal;
    unsigned long long evaluated = 0, failed = 0, remade = 0, refusals = 0, settling = 0, off = 0;
    unsigned long long okFrame = kNoFrame;  // the frame of its last evaluation done (with this feature)
};

// What upscale_state and upscale_jitter read (any thread): the data lock.
struct Ok {
    unsigned long long frame = kNoFrame;
    Desc desc;
};

struct State {
    std::mutex work;  // the calls on the context's thread (start, evaluate, stop, the session's end)
    std::mutex data;  // the answers' state, settings and frames (never held across GPU work)
    std::unique_ptr<Backend> real = std::make_unique<Real>();
    testing::Fake* fake = nullptr;
    std::unique_ptr<FakeBackend> fakeBackend;
    // data
    bool started = false;
    bool offered = false;  // a start succeeded this session: the headset menu offers the DLSS page
    std::string mod;
    uint32_t views = 0;
    int colourRange = 0;
    DlssSettings cfg, pending;  // honoured() only
    bool pendingSet = false;
    Clock::time_point pendingAt;
    int running = SQVFR_UPSCALE_NONE;  // the backend running now
    // What the choice needs (start_backend's, mirrored for upscale_state: it answers which upscaler will run before
    // the next evaluation starts it).
    unsigned vendor = 0;
    bool ngxBuilt = false, fsrBuilt = false, ngxFailed = false;
    std::string ngxWhy;
    DlssSettings failedFor;  // the settings no backend could start under (not tried again until they change)
    bool failedSet = false;
    bool focusSrOff = false;  // a super resolution feature refused: the focus views at their size
    unsigned phases = dlss::kJitterPhases;
    Ok ok[4];
    unsigned long long frames = 0;
    double frameMs = 11.1;
    Clock::time_point lastEnd;
    // work
    ComPtr<ID3D11Device> device;
    std::wstring folder;  // [dlss] folder at the start
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Buffer> constants;
    ComPtr<ID3D11RasterizerState> raster;
    Slot slots[4];
    unsigned long long kept = kNoFrame;  // the frame housekeeping last ran in
    unsigned long long resizedFrame = kNoFrame;
    bool ngxStarted = false, fsrStarted = false;
    bool ngxTried = false, fsrTried = false;  // a start was tried (shut down at the end, failed or not)
    bool offSaid = false;
    int fsrVersionSet = -1;
    std::atomic<bool> verbose{false};
};

State& st() {
    static State* s = new State;  // never destroyed: no D3D release in the process's exit order
    return *s;
}

Backend& backend(State& s) {
    if (s.fake) {
        if (!s.fakeBackend) s.fakeBackend = std::make_unique<FakeBackend>(s.fake);
        return *s.fakeBackend;
    }
    return *s.real;
}

const char* kind_name(int kind) {
    return kind == SQVFR_UPSCALE_DLSS ? "NVIDIA DLSS" : kind == SQVFR_UPSCALE_FSR ? "AMD FSR" : "none";
}

std::string views_text(uint32_t views) {
    static const char* const names[4] = {"left eye", "right eye", "left focus view", "right focus view"};
    std::string t;
    for (int v = 0; v < 4; ++v)
        if (views & (1u << v)) t += (t.empty() ? "" : ", ") + std::string(names[v]);
    return t.empty() ? "none" : t;
}

std::string settings_text(const DlssSettings& c, bool focusViews) {
    char text[256];
    const std::string focus = focusViews ? std::string("the focus views ") + dlss::focus_mode_name(c.focusScale) +
                                               " (" + std::to_string(c.focusScale) + "%), "
                                         : std::string();
    std::snprintf(text, sizeof(text),
                  "[dlss] on=%d, upscaler %s, %sthe eyes' preset %s, the focus views' preset %s, texture "
                  "sharpening %d, FSR version %s",
                  c.on ? 1 : 0, c.upscaler == 1 ? "fsr" : "dlss", focus.c_str(), dlss::preset_name(c.eyePreset),
                  dlss::preset_name(c.focusPreset), c.textureSharpening, c.fsrVersion == 3 ? "3.1" : "the newest");
    return text;
}

unsigned phases_for(const State& s) {
    const bool focus = (s.views & 0xCu) != 0;
    return focus && !s.focusSrOff ? dlss::jitter_phases(s.cfg.focusScale / 100.0) : dlss::kJitterPhases;
}

double render_scale(const State& s, int view) {
    if (view < 2 || s.focusSrOff || s.cfg.focusScale >= 100) return 1.0;
    return (std::max)(0.33, s.cfg.focusScale / 100.0);
}

// The refusal line, once per view for each new reason (and every 1000th of the same).
void refuse(const char* mod, int view, Slot* slot, const std::string& why) {
    if (slot) {
        ++slot->refusals;
        if (slot->refusal == why && slot->refusals % 1000 != 0) return;
        slot->refusal = why;
        logf("upscale: %s: view %d: refused: %s (%llu refused so far)", mod, view, why.c_str(), slot->refusals);
        return;
    }
    static std::atomic<int> lines{0};  // no slot (a view out of range, no session): a few lines
    if (lines.fetch_add(1) < 16) logf("upscale: %s: view %d: refused: %s", mod, view, why.c_str());
}

bool make_shaders(State& s, ID3D11Device* device) {
    ComPtr<ID3DBlob> vsCode, psCode, errors;
    const UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3;
    if (FAILED(D3DCompile(kDepthShader, sizeof(kDepthShader) - 1, "upscale_service", nullptr, nullptr, "vs", "vs_4_0",
                          flags, 0, &vsCode, &errors)) ||
        FAILED(D3DCompile(kDepthShader, sizeof(kDepthShader) - 1, "upscale_service", nullptr, nullptr, "ps", "ps_4_0",
                          flags, 0, &psCode, &errors)) ||
        FAILED(device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &s.vs)) ||
        FAILED(device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &s.ps)))
        return false;
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 16;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    return SUCCEEDED(device->CreateBuffer(&bd, nullptr, &s.constants)) &&
           SUCCEEDED(device->CreateRasterizerState(&rd, &s.raster));
}

void release_feature(State& s, ID3D11DeviceContext* context, Slot& slot) {
    if (!slot.made) return;
    context_hooks::Bypass bypass;
    backend(s).release(context, slot.desc.kind, slot.f);
    slot.f = Feature();
    slot.made = false;
}

void release_all(State& s, ID3D11DeviceContext* context) {
    for (Slot& slot : s.slots) release_feature(s, context, slot);
    std::lock_guard guard(s.data);
    for (Ok& o : s.ok) o = Ok();
}

// The backend for the settings started (once a session each), `running` published; the upscaler that runs, or NONE
// with `whyNone` set. A start that fails is not tried again until the settings change. `quiet`: the caller says the
// outcome itself (upscale_start).
int start_backend(State& s, const DlssSettings& cfg, bool quiet, std::string* whyNone = nullptr) {
    Backend& b = backend(s);
    unsigned vendor;
    bool ngxFailed;
    std::string ngxWhy;
    {
        std::lock_guard guard(s.data);
        if (s.failedSet && s.failedFor == cfg) return SQVFR_UPSCALE_NONE;
        vendor = s.vendor, ngxFailed = s.ngxFailed, ngxWhy = s.ngxWhy;
    }
    context_hooks::Bypass bypass;  // nothing of NGX's or AMD's start reaches the mod's observers
    std::string why;
    int want = choose(cfg.upscaler, vendor, b.ngx_built(), b.fsr_built(), ngxFailed, ngxWhy, why);
    if (want == SQVFR_UPSCALE_DLSS && !s.ngxStarted) {
        std::string failure;
        s.ngxTried = true;
        if (b.start(s.device.Get(), SQVFR_UPSCALE_DLSS, cfg, s.folder, failure)) {
            s.ngxStarted = true;
        } else {
            ngxFailed = true, ngxWhy = failure;
            want = choose(cfg.upscaler, vendor, b.ngx_built(), b.fsr_built(), true, failure, why);
        }
    }
    if (want == SQVFR_UPSCALE_FSR && !s.fsrStarted) {
        std::string failure;
        s.fsrTried = true;
        if (b.start(s.device.Get(), SQVFR_UPSCALE_FSR, cfg, s.folder, failure)) {
            s.fsrStarted = true;
            s.fsrVersionSet = cfg.fsrVersion;
        } else {
            why = "AMD FSR couldn't start (" + failure + ")";
            want = SQVFR_UPSCALE_NONE;
        }
    }
    if (want == SQVFR_UPSCALE_FSR && s.fsrVersionSet != cfg.fsrVersion) {
        b.provider(cfg.fsrVersion);
        s.fsrVersionSet = cfg.fsrVersion;
    }
    int before;
    {
        std::lock_guard guard(s.data);
        before = s.running;
        s.running = want;
        s.ngxFailed = ngxFailed, s.ngxWhy = ngxWhy;
        s.failedSet = want == SQVFR_UPSCALE_NONE;
        if (s.failedSet) s.failedFor = cfg;
    }
    if (want == SQVFR_UPSCALE_NONE) {
        if (why.empty()) why = "it couldn't start";
        if (whyNone) *whyNone = why;
        if (!quiet)
            logf("upscale: %s: no upscaler runs: %s: the views left as drawn until the settings change", s.mod.c_str(),
                 why.c_str());
    } else if (before != want) {
        const std::string offered = want == SQVFR_UPSCALE_FSR ? "; AMD's providers here: " + b.providers() : "";
        logf("upscale: %s: %s runs the views (%s)%s", s.mod.c_str(), kind_name(want), why.c_str(), offered.c_str());
    }
    return want;
}

// The upscaler that runs (or will at the next evaluation) under the settings now: NONE while off or when none could
// start under them. The data lock held.
int predicted(const State& s) {
    if (!s.started || !s.cfg.on || (s.failedSet && s.failedFor == s.cfg)) return SQVFR_UPSCALE_NONE;
    std::string why;
    return choose(s.cfg.upscaler, s.vendor, s.ngxBuilt, s.fsrBuilt, s.ngxFailed, s.ngxWhy, why);
}

// Once a frame, on the context's thread, at the first call in it: FSR's released contexts collected, the settings the
// boundary took applied (off releases the features; another upscaler starts it).
void housekeeping(State& s, ID3D11DeviceContext* context) {
    unsigned long long frame;
    DlssSettings cfg;
    {
        std::lock_guard guard(s.data);
        frame = s.frames;
        cfg = s.cfg;
    }
    if (s.kept == frame) return;
    s.kept = frame;
    {
        context_hooks::Bypass bypass;  // FSR's collect signals and waits on nothing of the game's, but stays ours
        backend(s).frame(s.fsrStarted);
    }
    if (!cfg.on) {
        if (!s.offSaid) {
            bool any = false;
            for (Slot& slot : s.slots) any = any || slot.made;
            release_all(s, context);
            logf("upscale: %s: off (the player's [dlss] on=0)%s", s.mod.c_str(),
                 any ? ": features released, the views left as drawn" : ": the views left as drawn");
            s.offSaid = true;
        }
        std::lock_guard guard(s.data);
        s.running = SQVFR_UPSCALE_NONE;
        return;
    }
    s.offSaid = false;
    int before;
    {
        std::lock_guard guard(s.data);
        before = s.running;
    }
    if (start_backend(s, cfg, false) != before)  // another upscaler's features: made again by this one
        release_all(s, context);
}

bool finite(const double* v, int n) {
    for (int i = 0; i < n; ++i)
        if (!std::isfinite(v[i])) return false;
    return true;
}

DXGI_FORMAT depth_view_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT:
            return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R24G8_TYPELESS:
            return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
            return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R16_TYPELESS:
            return DXGI_FORMAT_R16_UNORM;
        default:
            return DXGI_FORMAT_UNKNOWN;
    }
}

// The typeless group a format copies within (CopySubresourceRegion's rule); the format itself where it has none.
DXGI_FORMAT family(DXGI_FORMAT f) {
    const int n = static_cast<int>(f);
    if (n >= 1 && n <= 4) return DXGI_FORMAT_R32G32B32A32_TYPELESS;
    if (n >= 5 && n <= 8) return DXGI_FORMAT_R32G32B32_TYPELESS;
    if (n >= 9 && n <= 14) return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    if (n >= 15 && n <= 18) return DXGI_FORMAT_R32G32_TYPELESS;
    if (n >= 23 && n <= 25) return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    if (n >= 27 && n <= 32) return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    if (n >= 33 && n <= 38) return DXGI_FORMAT_R16G16_TYPELESS;
    if (n >= 39 && n <= 43) return DXGI_FORMAT_R32_TYPELESS;
    if (n >= 48 && n <= 52) return DXGI_FORMAT_R8G8_TYPELESS;
    if (n >= 53 && n <= 59) return DXGI_FORMAT_R16_TYPELESS;
    if (n == 87 || n == 90 || n == 91) return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    if (n == 88 || n == 92 || n == 93) return DXGI_FORMAT_B8G8R8X8_TYPELESS;
    return f;
}

// A format no shader reads without a view of another format (or none at all).
bool typeless(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_UNKNOWN:
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        case DXGI_FORMAT_R32G32B32_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R32G32_TYPELESS:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R16G16_TYPELESS:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_R8G8_TYPELESS:
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
            return true;
        default:
            return false;
    }
}

bool srgb(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
           f == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
}

bool depth_stencil_format(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_D32_FLOAT || f == DXGI_FORMAT_D24_UNORM_S8_UINT || f == DXGI_FORMAT_D16_UNORM ||
           f == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
}

std::string texture_text(const D3D11_TEXTURE2D_DESC& d) {
    char t[128];
    std::snprintf(t, sizeof(t), "%ux%u, format %d, %u sample(s), bind flags 0x%x", d.Width, d.Height,
                  static_cast<int>(d.Format), d.SampleDesc.Count, d.BindFlags);
    return t;
}

bool inside(const int32_t x, const int32_t y, long long w, long long h, const D3D11_TEXTURE2D_DESC& d) {
    return x >= 0 && y >= 0 && w >= 1 && h >= 1 && x + w <= d.Width && y + h <= d.Height;
}

std::string mode_text(const Desc& d) {
    if (d.w == d.ow && d.h == d.oh) return d.kind == SQVFR_UPSCALE_FSR ? "native AA" : "DLAA";
    const int percent = static_cast<int>(std::lround(100.0 * d.w / d.ow));
    return std::string(dlss::focus_mode_name(percent)) + " (" + std::to_string(percent) + "%)";
}

std::string desc_text(State& s, const Desc& d) {
    char t[320];
    const std::string provider = d.kind == SQVFR_UPSCALE_DLSS ? std::string(" preset ") + dlss::preset_name(d.preset)
                                                              : " " + backend(s).provider_name();
    std::snprintf(t, sizeof(t), "%ux%u to %ux%u (%s), %s%s, depth %s%s, colour format %d (%s)", d.w, d.h, d.ow, d.oh,
                  mode_text(d).c_str(), kind_name(d.kind), provider.c_str(), d.reversed ? "reversed" : "ordinary",
                  d.infinite ? ", infinite far plane" : "", static_cast<int>(d.format), d.hdr ? "linear HDR" : "0..1");
    return t;
}

std::string changed_text(const Desc& a, const Desc& b) {
    std::string t;
    const auto add = [&](const char* what) { t += (t.empty() ? "" : ", ") + std::string(what); };
    if (a.w != b.w || a.h != b.h || a.ow != b.ow || a.oh != b.oh) add("size");
    if (a.kind != b.kind) add("upscaler");
    if (a.preset != b.preset) add("preset");
    if (a.provider != b.provider) add("FSR version");
    if (a.format != b.format) add("colour format");
    if (a.reversed != b.reversed || a.infinite != b.infinite) add("depth convention");
    return t;
}

d3d11_state::Spec guard_spec(bool unbindFirst) {
    d3d11_state::Spec spec;
    spec.parts = d3d11_state::kAll & ~d3d11_state::kStreamOut;
    using G = d3d11_state::Guard<>;
    spec.vsCb = spec.psCb = spec.csCb = {0, G::kCbs};
    spec.vsSrv = spec.psSrv = spec.csSrv = {0, G::kSrvs};
    spec.vsSamplers = spec.psSamplers = spec.csSamplers = {0, G::kSamplers};
    spec.csUavs = {0, G::kUavs};
    spec.unbindFirst = unbindFirst;
    return spec;
}

// The view's feature for `d`: 1 ready; 0 not this frame (settling, or refused: said).
int ensure(State& s, ID3D11DeviceContext* context, int view, Slot& slot, const Desc& d, unsigned long long frame) {
    const bool askedBefore = slot.askedSet;
    const Desc lastAsked = slot.asked;
    slot.asked = d, slot.askedSet = true;
    if (slot.made && slot.desc == d) return 1;
    // Only the size changed since the last feature, or since the last evaluation asked (feature or not, a refusal
    // included): made once the new size has held, so a size that changes every frame is never made each frame.
    // Exempt: a focus view drawn at its size again (scale 1) right after its super resolution was refused: that is the
    // core's own answer (upscale_state's renderScale 1), not a live resize, so its DLAA follows at once.
    bool srFallback = false;
    if (view >= 2 && d.w == d.ow && d.h == d.oh && slot.refusedSet && lastAsked == slot.refused &&
        (slot.refused.w < slot.refused.ow || slot.refused.h < slot.refused.oh)) {
        std::lock_guard guard(s.data);
        srFallback = s.focusSrOff;
    }
    const bool sizeOnly =
        !srFallback && ((slot.made && slot.desc.same_but_size(d)) ||
                        (!slot.made && askedBefore && !(lastAsked == d) && lastAsked.same_but_size(d)));
    if (sizeOnly) {
        const unsigned long long now = GetTickCount64();
        if (!slot.waitSet || !(slot.waiting == d)) {
            slot.waiting = d, slot.waitSince = now, slot.waitSet = true;
            logf("upscale: %s: view %d: a new size %ux%u to %ux%u: left as drawn until it holds %d ms", s.mod.c_str(),
                 view, d.w, d.h, d.ow, d.oh, settleMs.load());
        }
        if (now - slot.waitSince < static_cast<unsigned long long>(settleMs.load()) || s.resizedFrame == frame) {
            ++slot.settling;
            return 0;
        }
        s.resizedFrame = frame;  // one view's feature a frame: two short hitches, not one long one
    }
    if (slot.refusedSet && slot.refused == d) {
        refuse(s.mod.c_str(), view, &slot,
               "its feature at these sizes and settings couldn't be made (not tried again until they change)");
        return 0;
    }
    const bool again = slot.made;
    const Desc old = slot.desc;
    release_feature(s, context, slot);
    slot.waitSet = false;
    slot.okFrame = kNoFrame;  // a new feature has no history: its first evaluation resets
    {
        std::lock_guard guard(s.data);
        s.ok[view] = Ok();
    }
    LARGE_INTEGER t0{}, t1{}, freq{};
    QueryPerformanceCounter(&t0);
    unsigned result = 0;
    Feature f;
    bool made;
    int presetUsed = d.preset;
    {
        context_hooks::Bypass bypass;
        d3d11_state::Guard<> guard(context, guard_spec(false));
        made = backend(s).create(context, view, d, f, result);
        if (!made && result != kTexturesFailed && d.kind == SQVFR_UPSCALE_DLSS && d.preset != 0) {
            Desc plain = d;  // a DLL without that preset: NGX's default for the mode
            plain.preset = 0;
            unsigned second = 0;
            f = Feature();
            made = backend(s).create(context, view, plain, f, second);
            if (made) presetUsed = 0;
        }
    }
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&freq);
    const double ms = 1000.0 * static_cast<double>(t1.QuadPart - t0.QuadPart) / static_cast<double>(freq.QuadPart);
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (made && FAILED(device->CreateRenderTargetView(f.depth.Get(), nullptr, &f.depthRtv))) {
        context_hooks::Bypass bypass;
        backend(s).release(context, d.kind, f);
        made = false;
        result = kTexturesFailed;
    }
    if (!made) {
        slot.refused = d, slot.refusedSet = true;
        if (result == kTexturesFailed)
            logf(
                "upscale: %s: view %d: the core's textures for its feature at %s couldn't be made on this device (the "
                "output in the colour's format %d%s): the view left as drawn, not tried again at these sizes and "
                "settings",
                s.mod.c_str(), view, desc_text(s, d).c_str(), static_cast<int>(d.format),
                d.kind == SQVFR_UPSCALE_DLSS ? ", which NGX writes as a typed unordered-access texture" : "");
        else
            logf(
                "upscale: %s: view %d: its feature at %s couldn't be made (%s 0x%08x): the view left as drawn, not "
                "tried again at these sizes and settings",
                s.mod.c_str(), view, desc_text(s, d).c_str(), d.kind == SQVFR_UPSCALE_FSR ? "FSR" : "NGX", result);
        if (view >= 2 && (d.w < d.ow || d.h < d.oh)) {
            bool first;
            {
                std::lock_guard guard(s.data);
                first = !s.focusSrOff;
                s.focusSrOff = true;
                s.phases = phases_for(s);
            }
            if (first)
                logf(
                    "upscale: %s: super resolution on the focus views off until the settings change: their render "
                    "scale is 1 (%s)",
                    s.mod.c_str(), d.kind == SQVFR_UPSCALE_FSR ? "FSR's native AA" : "DLAA");
        }
        return 0;
    }
    slot.f = f;
    slot.desc = d;
    slot.made = true;
    slot.refusedSet = false;
    if (again) ++slot.remade;
    logf("upscale: %s: view %d: feature %s in %.1f ms: %s%s%s%s", s.mod.c_str(), view, again ? "remade" : "made", ms,
         desc_text(s, d).c_str(), again ? " (" : "", again ? (changed_text(old, d) + " changed)").c_str() : "",
         presetUsed != d.preset ? "; NGX refused that preset: made with its default for the mode" : "");
    return 1;
}

// Everything of the session let go (the features, the shaders, the device; the upscalers shut down when tried, which
// also clears a failed start's memory in the NGX and FSR layers), the claim on them released.
void let_go(State& s, ID3D11DeviceContext* context) {
    if (context) {
        release_all(s, context);
        context_hooks::Bypass bypass;
        backend(s).shutdown(s.device.Get(), context, s.ngxTried, s.fsrTried);
    }
    for (Slot& slot : s.slots) slot = Slot();
    s.ngxStarted = s.fsrStarted = s.ngxTried = s.fsrTried = false;
    s.vs.Reset(), s.ps.Reset(), s.constants.Reset(), s.raster.Reset();
    s.device.Reset();
    upscaler_owner::release(upscaler_owner::kService);
}

int32_t start_locked(State& s, const char* mod, const wchar_t* ini, void* devicePtr, const SqvfrUpscaleStart* inPtr) {
    if (!inPtr || inPtr->size < offsetof(SqvfrUpscaleStart, colourRange) + sizeof(int32_t)) {
        logf("upscale: %s: not started: %s", mod, inPtr ? "the start struct is too short" : "no start struct");
        return 0;
    }
    const SqvfrUpscaleStart in = sqvfr::read_sized(inPtr);
    {   // a mod's start, done or not: the headset menu's DLSS page from now on this session (to turn it off, or pick
        // the other upscaler, after a start that failed)
        std::lock_guard guard(s.data);
        s.offered = true;
    }
    std::string why;
    {
        std::lock_guard guard(s.data);
        if (s.started)
            why = (s.mod == mod ? std::string("it already") : "another mod (" + s.mod + ")") +
                  " started the service this session (upscale_stop first)";
    }
    char text[160];
    if (!why.empty()) {
    } else if (in.api != 0) {
        std::snprintf(text, sizeof(text), "api %d isn't offered (0, D3D11, only in this version)", in.api);
        why = text;
    } else if (!devicePtr) {
        why = "no device";
    } else if ((in.views & 0xFu) == 0) {
        why = "no view declared (views: bit 0-1 the eyes, 2-3 the focus views)";
    } else if (in.views & ~0xFu) {
        why = "a view bit past 3";
    } else if (in.colourRange != SQVFR_UPSCALE_COLOUR_HDR && in.colourRange != SQVFR_UPSCALE_COLOUR_LDR) {
        why = "a colour range the core doesn't know";
    }
    ComPtr<ID3D11Device> device;
    if (why.empty() && FAILED(static_cast<IUnknown*>(devicePtr)->QueryInterface(IID_PPV_ARGS(&device))))
        why = "the device isn't an ID3D11Device";
    Backend& b = backend(s);
    if (why.empty() && !b.ngx_built() && !b.fsr_built())
        why = "this build has neither NGX nor FSR (CMake: NGX_SDK_DIR, FFX_SDK_DIR)";
    if (int other = 0; why.empty() && !upscaler_owner::claim(upscaler_owner::kService, &other))
        why = std::string("NGX and AMD FSR are held by ") + upscaler_owner::name(other) + " in this process";
    if (!why.empty()) {  // (a session already running keeps everything it has)
        logf("upscale: %s: not started: %s", mod, why.c_str());
        return 0;
    }
    if (!make_shaders(s, device.Get())) {
        s.vs.Reset(), s.ps.Reset(), s.constants.Reset(), s.raster.Reset();
        upscaler_owner::release(upscaler_owner::kService);
        logf("upscale: %s: not started: the service's depth copy couldn't be made on this device", mod);
        return 0;
    }
    s.device = device;
    s.ngxStarted = s.fsrStarted = s.ngxTried = s.fsrTried = s.offSaid = false;
    s.fsrVersionSet = -1;
    s.kept = s.resizedFrame = kNoFrame;
    for (Slot& slot : s.slots) slot = Slot();
    DlssSettings cfg;
    {
        std::lock_guard guard(s.data);
        const DlssSettings fromIni = ini && *ini ? read_dlss_settings(ini) : DlssSettings();
        cfg = ini && *ini ? honoured(fromIni) : s.cfg;  // (no ini: the settings last handed over)
        s.folder = fromIni.folder;
        if (s.pendingSet) cfg = s.pending;  // a change seen before the start
        s.pendingSet = false;
        s.mod = mod;
        s.views = in.views;
        s.colourRange = in.colourRange;
        s.cfg = cfg;
        s.running = SQVFR_UPSCALE_NONE;
        s.vendor = b.vendor(device.Get());
        s.ngxBuilt = b.ngx_built(), s.fsrBuilt = b.fsr_built();
        s.ngxFailed = s.failedSet = false;
        s.ngxWhy.clear();
        s.focusSrOff = false;
        s.phases = phases_for(s);
        for (Ok& o : s.ok) o = Ok();
    }
    // `started` is published only after the upscaler's decision: no upscale_state answers on during a start that fails.
    std::string none;
    if (cfg.on && start_backend(s, cfg, true, &none) == SQVFR_UPSCALE_NONE) {
        logf("upscale: %s: not started: no upscaler could start: %s", mod, none.c_str());
        ComPtr<ID3D11DeviceContext> context;
        s.device->GetImmediateContext(&context);
        let_go(s, context.Get());
        return 0;
    }
    {
        std::lock_guard guard(s.data);
        s.started = true;
    }
    logf("upscale: %s: started: views %s; colour %s; %s; jitter %u phases%s", mod, views_text(s.views).c_str(),
         s.colourRange == SQVFR_UPSCALE_COLOUR_LDR ? "already 0..1" : "linear HDR",
         settings_text(cfg, (s.views & 0xCu) != 0).c_str(), s.phases,
         cfg.on ? "" : "; off now (the player's [dlss] on=0): the upscaler starts when it is turned on");
    s.offSaid = !cfg.on;
    return 1;
}

int32_t evaluate_locked(State& s, const char* modArg, void* contextPtr, const SqvfrUpscaleView* inPtr) {
    std::string modName;
    bool started;
    {
        std::lock_guard guard(s.data);
        started = s.started;
        modName = started ? s.mod : modArg;
    }
    const char* mod = modName.c_str();
    if (!inPtr || inPtr->size < offsetof(SqvfrUpscaleView, fovY)) {
        refuse(mod, inPtr && inPtr->size >= offsetof(SqvfrUpscaleView, colour) ? inPtr->view : -1, nullptr,
               inPtr ? "the view struct is too short (its size doesn't reach `reset`)" : "no view struct");
        return 0;
    }
    const SqvfrUpscaleView in = sqvfr::read_sized(inPtr);
    const int view = in.view;
    if (!started) {
        refuse(mod, view, nullptr, "no upscale_start this session");
        return 0;
    }
    if (view < 0 || view > 3) {
        refuse(mod, view, nullptr, "a view outside 0-3");
        return 0;
    }
    Slot& slot = s.slots[view];
    char why[384];
    if (in.api != 0) {
        std::snprintf(why, sizeof(why), "api %d isn't offered (0, D3D11, only in this version)", in.api);
        refuse(mod, view, &slot, why);
        return 0;
    }
    uint32_t views;
    {
        std::lock_guard guard(s.data);
        views = s.views;
    }
    if (!(views & (1u << view))) {
        refuse(mod, view, &slot, "the view wasn't declared at upscale_start");
        return 0;
    }
    if (!contextPtr || !in.colour || !in.depth || !in.motion || !in.output) {
        refuse(mod, view, &slot,
               !contextPtr  ? "no context"
               : !in.colour ? "no colour texture"
               : !in.depth  ? "no depth texture"
               : !in.motion ? "no motion vectors texture"
                            : "no output texture");
        return 0;
    }
    auto* context = static_cast<ID3D11DeviceContext*>(contextPtr);
    if (context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
        refuse(mod, view, &slot, "a deferred context (the game's immediate context only)");
        return 0;
    }
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (device.Get() != s.device.Get()) {
        refuse(mod, view, &slot, "the context's device isn't upscale_start's (a new device: upscale_stop, then start)");
        return 0;
    }
    housekeeping(s, context);
    DlssSettings cfg;
    int running;
    unsigned long long frame;
    float frameMs;
    int colourRange;
    {
        std::lock_guard guard(s.data);
        cfg = s.cfg;
        running = s.running;
        frame = s.frames;
        frameMs = static_cast<float>(s.frameMs);
        colourRange = s.colourRange;
    }
    if (!cfg.on || running == SQVFR_UPSCALE_NONE) {  // (said once at the change)
        ++slot.off;
        return 0;
    }
    ComPtr<ID3D11Texture2D> colour, depth, motion, output;
    const char* notTexture =
        FAILED(static_cast<IUnknown*>(in.colour)->QueryInterface(IID_PPV_ARGS(&colour)))   ? "colour"
        : FAILED(static_cast<IUnknown*>(in.depth)->QueryInterface(IID_PPV_ARGS(&depth)))   ? "depth"
        : FAILED(static_cast<IUnknown*>(in.motion)->QueryInterface(IID_PPV_ARGS(&motion))) ? "motion vectors"
        : FAILED(static_cast<IUnknown*>(in.output)->QueryInterface(IID_PPV_ARGS(&output))) ? "output"
                                                                                           : nullptr;
    if (notTexture) {
        std::snprintf(why, sizeof(why), "the %s isn't an ID3D11Texture2D", notTexture);
        refuse(mod, view, &slot, why);
        return 0;
    }
    {
        const auto other = [&](ID3D11DeviceChild* child) {
            ComPtr<ID3D11Device> d;
            child->GetDevice(&d);
            return d.Get() != device.Get();
        };
        const char* foreign = other(colour.Get())   ? "the colour"
                              : other(depth.Get())  ? "the depth"
                              : other(motion.Get()) ? "the motion vectors"
                              : other(output.Get()) ? "the output"
                                                    : nullptr;
        if (foreign) {
            std::snprintf(why, sizeof(why), "%s belongs to another device than the context's", foreign);
            refuse(mod, view, &slot, why);
            return 0;
        }
    }
    D3D11_TEXTURE2D_DESC cd, dd, md, od;
    colour->GetDesc(&cd), depth->GetDesc(&dd), motion->GetDesc(&md), output->GetDesc(&od);
    if (cd.SampleDesc.Count != 1 || !(cd.BindFlags & D3D11_BIND_SHADER_RESOURCE) || typeless(cd.Format) ||
        depth_stencil_format(cd.Format) || srgb(cd.Format)) {
        std::snprintf(why, sizeof(why),
                      "the colour can't be taken: %s (wanted: one sample, a typed colour format other than sRGB, "
                      "bound as a shader resource)",
                      texture_text(cd).c_str());
        refuse(mod, view, &slot, why);
        return 0;
    }
    if (running == SQVFR_UPSCALE_DLSS) {  // NGX writes its output as a typed unordered-access texture of this format
        UINT support = 0;
        const UINT needed = D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW | D3D11_FORMAT_SUPPORT_RENDER_TARGET;
        if (FAILED(device->CheckFormatSupport(cd.Format, &support)) || (support & needed) != needed) {
            std::snprintf(why, sizeof(why),
                          "the colour's format %d can't be NVIDIA DLSS's output on this device (no typed "
                          "unordered access for it): hand a colour format that has it, such as R16G16B16A16_FLOAT, "
                          "R11G11B10_FLOAT, R10G10B10A2_UNORM or R8G8B8A8_UNORM",
                          static_cast<int>(cd.Format));
            refuse(mod, view, &slot, why);
            return 0;
        }
    }
    const DXGI_FORMAT depthView = depth_view_format(dd.Format);
    if (depthView == DXGI_FORMAT_UNKNOWN || dd.SampleDesc.Count != 1 || !(dd.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
        std::snprintf(why, sizeof(why),
                      "the depth can't be read: %s (wanted: one sample, R32_FLOAT or a typeless depth format, bound "
                      "as a shader resource)",
                      texture_text(dd).c_str());
        refuse(mod, view, &slot, why);
        return 0;
    }
    if (md.Format != DXGI_FORMAT_R16G16_FLOAT || md.SampleDesc.Count != 1) {
        std::snprintf(why, sizeof(why),
                      "the motion vectors can't be taken: %s (wanted: one sample, R16G16_FLOAT; vectors_make's "
                      "motionTexture is)",
                      texture_text(md).c_str());
        refuse(mod, view, &slot, why);
        return 0;
    }
    if (od.SampleDesc.Count != 1 || od.Usage != D3D11_USAGE_DEFAULT || family(od.Format) != family(cd.Format)) {
        std::snprintf(why, sizeof(why),
                      "the output can't be written: %s (wanted: one sample, default usage, in the colour's format "
                      "family: the colour is format %d)",
                      texture_text(od).c_str(), static_cast<int>(cd.Format));
        refuse(mod, view, &slot, why);
        return 0;
    }
    const int32_t* c = in.colourRect;
    const int32_t* o = in.outputRect;
    if (!inside(c[0], c[1], c[2], c[3], cd) || c[2] > kMaxRectSide || c[3] > kMaxRectSide) {
        std::snprintf(why, sizeof(why), "the colour rect %d,%d %dx%d isn't inside the %ux%u colour", c[0], c[1], c[2],
                      c[3], cd.Width, cd.Height);
        refuse(mod, view, &slot, why);
        return 0;
    }
    if (!inside(in.depthOrigin[0], in.depthOrigin[1], c[2], c[3], dd) ||
        !inside(in.motionOrigin[0], in.motionOrigin[1], c[2], c[3], md)) {
        const bool d = !inside(in.depthOrigin[0], in.depthOrigin[1], c[2], c[3], dd);
        std::snprintf(why, sizeof(why), "the render rect %dx%d at %d,%d isn't inside the %ux%u %s", c[2], c[3],
                      d ? in.depthOrigin[0] : in.motionOrigin[0], d ? in.depthOrigin[1] : in.motionOrigin[1],
                      d ? dd.Width : md.Width, d ? dd.Height : md.Height, d ? "depth" : "motion vectors");
        refuse(mod, view, &slot, why);
        return 0;
    }
    if (!inside(o[0], o[1], o[2], o[3], od) || o[2] > kMaxRectSide || o[3] > kMaxRectSide) {
        std::snprintf(why, sizeof(why), "the output rect %d,%d %dx%d isn't inside the %ux%u output", o[0], o[1], o[2],
                      o[3], od.Width, od.Height);
        refuse(mod, view, &slot, why);
        return 0;
    }
    if (o[2] < c[2] || o[3] < c[3]) {
        std::snprintf(why, sizeof(why), "the output %dx%d is smaller than the render %dx%d", o[2], o[3], c[2], c[3]);
        refuse(mod, view, &slot, why);
        return 0;
    }
    bool reversed = false, infinite = false;
    double nearM = 0, farM = 0;
    if (!depth_convention(in.depthTerms, reversed, infinite, nearM, farM) || !std::isfinite(in.jitter[0]) ||
        !std::isfinite(in.jitter[1]) || !std::isfinite(in.fovY)) {
        refuse(mod, view, &slot,
               "the depth terms make no projection (depth = a + b / distance: b not 0, both finite), or the jitter or "
               "fovY isn't finite");
        return 0;
    }
    Desc d;
    d.w = static_cast<unsigned>(c[2]), d.h = static_cast<unsigned>(c[3]);
    d.ow = static_cast<unsigned>(o[2]), d.oh = static_cast<unsigned>(o[3]);
    d.format = cd.Format;
    d.reversed = reversed;
    d.hdr = colourRange != SQVFR_UPSCALE_COLOUR_LDR;
    d.kind = running;
    if (running == SQVFR_UPSCALE_DLSS) {
        d.preset = view < 2 ? cfg.eyePreset : cfg.focusPreset;
    } else {
        d.infinite = infinite;
        d.provider = cfg.fsrVersion;
    }
    if (ensure(s, context, view, slot, d, frame) == 0) return 0;

    const bool history = slot.okFrame != kNoFrame && slot.okFrame + 1 == frame;
    testing::Eval e;
    e.kind = d.kind, e.view = view;
    e.width = d.w, e.height = d.h, e.outWidth = d.ow, e.outHeight = d.oh;
    e.jitterX = in.jitter[0], e.jitterY = in.jitter[1];
    e.reset = in.reset != 0 || !history;
    e.nearM = static_cast<float>(nearM), e.farM = static_cast<float>(farM);
    e.fovY = in.fovY > 0 ? in.fovY : kDefaultFovY;
    e.frameMs = frameMs;
    e.reversed = d.reversed, e.infinite = d.infinite, e.hdr = d.hdr, e.preset = d.preset;
    e.depth = slot.f.depth.Get(), e.vectors = slot.f.vectors.Get(), e.output = slot.f.output.Get();
    if (d.kind == SQVFR_UPSCALE_FSR) {
        e.colour = slot.f.colour.Get();
    } else {
        e.colour = colour.Get();
        e.colourX = static_cast<unsigned>(c[0]), e.colourY = static_cast<unsigned>(c[1]);
    }
    if (d.kind == SQVFR_UPSCALE_FSR && !(in.fovY > 0) && !slot.fovSaid) {
        slot.fovSaid = true;
        logf("upscale: %s: view %d: no fovY handed over: AMD FSR is told 90 degrees", mod, view);
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = depthView;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> depthSrv;  // made per call and let go: no hold on the mod's texture after it
    if (FAILED(device->CreateShaderResourceView(depth.Get(), &sd, &depthSrv))) {
        refuse(mod, view, &slot, "a shader view of the depth couldn't be made");
        return 0;
    }
    unsigned result = 0;
    bool done;
    {
        context_hooks::Bypass bypass;  // our calls aren't the game's: the mod's observers don't see them
        // The state NGX's or FSR's work and our draw may change, put back (guard_spec; sdk/AGENTS.md lists it).
        d3d11_state::Guard<> guard(context, guard_spec(true));
        const int32_t origin[4] = {in.depthOrigin[0], in.depthOrigin[1], 0, 0};
        context->UpdateSubresource(s.constants.Get(), 0, nullptr, origin, 0, 0);
        // First the targets: the mod's depth leaves the output merger (it may be bound there as the depth view) before
        // it is bound as a shader resource.
        ID3D11RenderTargetView* target = slot.f.depthRtv.Get();
        context->OMSetRenderTargetsAndUnorderedAccessViews(1, &target, nullptr, 1, 0, nullptr, nullptr);
        context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context->OMSetDepthStencilState(nullptr, 0);
        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(s.vs.Get(), nullptr, 0);
        context->GSSetShader(nullptr, nullptr, 0);
        context->HSSetShader(nullptr, nullptr, 0);
        context->DSSetShader(nullptr, nullptr, 0);
        context->PSSetShader(s.ps.Get(), nullptr, 0);
        context->PSSetConstantBuffers(0, 1, s.constants.GetAddressOf());
        context->PSSetShaderResources(0, 1, depthSrv.GetAddressOf());
        context->RSSetState(s.raster.Get());
        const D3D11_VIEWPORT vp{0, 0, static_cast<float>(d.w), static_cast<float>(d.h), 0, 1};
        context->RSSetViewports(1, &vp);
        context->Draw(3, 0);
        ID3D11ShaderResourceView* none = nullptr;
        context->PSSetShaderResources(0, 1, &none);
        context->OMSetRenderTargets(0, nullptr, nullptr);
        const D3D11_BOX mbox{
            static_cast<UINT>(in.motionOrigin[0]),       static_cast<UINT>(in.motionOrigin[1]),       0,
            static_cast<UINT>(in.motionOrigin[0]) + d.w, static_cast<UINT>(in.motionOrigin[1]) + d.h, 1};
        context->CopySubresourceRegion(slot.f.vectors.Get(), 0, 0, 0, 0, motion.Get(), 0, &mbox);
        if (d.kind == SQVFR_UPSCALE_FSR) {
            const D3D11_BOX cbox{static_cast<UINT>(c[0]),       static_cast<UINT>(c[1]),       0,
                                 static_cast<UINT>(c[0]) + d.w, static_cast<UINT>(c[1]) + d.h, 1};
            context->CopySubresourceRegion(slot.f.colour.Get(), 0, 0, 0, 0, colour.Get(), 0, &cbox);
        }
        done = backend(s).evaluate(context, slot.f, e, result);
        if (done) {
            const D3D11_BOX obox{0, 0, 0, d.ow, d.oh, 1};
            context->CopySubresourceRegion(output.Get(), 0, static_cast<UINT>(o[0]), static_cast<UINT>(o[1]), 0,
                                           slot.f.output.Get(), 0, &obox);
        }
    }
    if (!done) {
        ++slot.failed;
        if (slot.failed <= 5 || slot.failed % 1000 == 0)
            logf(
                "upscale: %s: view %d: the evaluation failed (%s 0x%08x; %llu failed so far): the output left as it "
                "was",
                mod, view, d.kind == SQVFR_UPSCALE_FSR ? "FSR" : "NGX", result, slot.failed);
        return 0;
    }
    ++slot.evaluated;
    slot.okFrame = frame;
    {
        std::lock_guard guard(s.data);
        s.ok[view].frame = frame;
        s.ok[view].desc = d;
    }
    if (s.verbose.load(std::memory_order_relaxed) && slot.evaluated % 90 == 1)
        logf(
            "upscale: %s: view %d: evaluation %llu: %s, jitter %.3f, %.3f px, %s, near %.4g m, far %.4g m, fovY %.3f, "
            "frame %.1f ms; %llu failed, %llu refused, %llu settling so far",
            mod, view, slot.evaluated, desc_text(s, d).c_str(), e.jitterX, e.jitterY,
            e.reset ? "history reset" : "history kept", e.nearM, e.farM, e.fovY, e.frameMs, slot.failed, slot.refusals,
            slot.settling);
    return 1;
}

void stop_locked(State& s, ID3D11DeviceContext* contextArg, const char* reason) {
    std::string mod;
    {
        std::lock_guard guard(s.data);
        if (!s.started) return;
        mod = s.mod;
    }
    // The start's device's own immediate context; a context of another device (or none) isn't used for its work.
    ComPtr<ID3D11DeviceContext> context;
    if (contextArg) {
        ComPtr<ID3D11Device> owner;
        contextArg->GetDevice(&owner);
        if (owner.Get() == s.device.Get())
            context = contextArg;
        else
            logf(
                "upscale: %s: upscale_stop's context isn't of upscale_start's device: the features let go on that "
                "device's own immediate context",
                mod.c_str());
    }
    if (!context && s.device) s.device->GetImmediateContext(&context);
    for (int v = 0; v < 4; ++v) {
        const Slot& slot = s.slots[v];
        if (!((s.views >> v) & 1u)) continue;
        logf(
            "upscale: %s: view %d: %llu evaluated, %llu failed, %llu remade, %llu refused, %llu left as drawn while a "
            "new size settled, %llu while off; its feature %s",
            mod.c_str(), v, slot.evaluated, slot.failed, slot.remade, slot.refusals, slot.settling, slot.off,
            slot.made ? desc_text(s, slot.desc).c_str() : "none");
    }
    const bool ngx = s.ngxTried, fsr = s.fsrTried;
    let_go(s, context.Get());
    logf("upscale: %s: stopped (%s): features released%s%s, nothing of the device held", mod.c_str(), reason,
         ngx ? ", NGX shut down" : "", fsr ? ", AMD FSR shut down" : "");
    std::lock_guard guard(s.data);
    s.started = false;
    s.running = SQVFR_UPSCALE_NONE;
    for (Ok& o : s.ok) o = Ok();
}

bool view_will_evaluate(const State& s, int view, const Desc& wanted) {
    const Ok& o = s.ok[view];
    const int kind = predicted(s);
    if (kind == SQVFR_UPSCALE_NONE || !((s.views >> view) & 1u)) return false;
    if (o.frame == kNoFrame || o.frame + 1 != s.frames) return false;  // not evaluated the frame before
    const Desc& d = o.desc;
    const int preset = kind == SQVFR_UPSCALE_DLSS ? (view < 2 ? s.cfg.eyePreset : s.cfg.focusPreset) : 0;
    const int provider = kind == SQVFR_UPSCALE_FSR ? s.cfg.fsrVersion : 0;
    return d.kind == kind && d.preset == preset && d.provider == provider && d.w == wanted.w && d.h == wanted.h &&
           d.ow == wanted.ow && d.oh == wanted.oh;
}

}  // namespace

int choose(int upscalerSetting, unsigned vendor, bool ngxBuilt, bool fsrBuilt, bool ngxFailed,
           const std::string& ngxWhy, std::string& why) {
    char text[256];
    int want;
    if (upscalerSetting == 1) {
        want = SQVFR_UPSCALE_FSR;
        std::snprintf(text, sizeof(text), "the player's [dlss] upscaler=fsr");
    } else if (!ngxBuilt) {
        want = SQVFR_UPSCALE_FSR;
        std::snprintf(text, sizeof(text), "AMD FSR where DLSS can't run: this build has no NGX SDK");
    } else if (vendor != 0 && vendor != fsr::kVendorNvidia) {
        want = SQVFR_UPSCALE_FSR;
        std::snprintf(text, sizeof(text), "AMD FSR where DLSS can't run: the GPU isn't NVIDIA's (vendor 0x%04x)",
                      vendor);
    } else if (ngxFailed) {
        want = SQVFR_UPSCALE_FSR;
        std::snprintf(text, sizeof(text), "AMD FSR where DLSS can't run: NGX didn't start (%s)", ngxWhy.c_str());
    } else {
        want = SQVFR_UPSCALE_DLSS;
        std::snprintf(text, sizeof(text), "the player's [dlss] upscaler=dlss on an NVIDIA GPU");
    }
    if (want == SQVFR_UPSCALE_FSR && !fsrBuilt) {
        if (ngxBuilt && !ngxFailed && (vendor == 0 || vendor == fsr::kVendorNvidia)) {
            want = SQVFR_UPSCALE_DLSS;
            std::snprintf(text, sizeof(text), "NVIDIA DLSS: AMD FSR asked for, but this build has no FSR SDK");
        } else {
            why = std::string(text) + "; and this build has no FSR SDK";
            return SQVFR_UPSCALE_NONE;
        }
    }
    why = text;
    return want;
}

bool depth_convention(const double terms[2], bool& reversed, bool& infinite, double& nearM, double& farM) {
    if (!terms || !finite(terms, 2) || terms[1] == 0) return false;
    reversed = terms[1] > 0;  // depth falls with distance: 1 (or the most) near
    return dlss::near_far(terms[0], terms[1], nearM, farM, infinite);
}

int32_t start(const char* modId, const wchar_t* ini, void* device, const SqvfrUpscaleStart* in) {
    try {
        State& s = st();
        std::lock_guard guard(s.work);
        return start_locked(s, modId && *modId ? modId : "a mod", ini, device, in);
    } catch (...) {
        return 0;
    }
}

int32_t state(SqvfrUpscaleState* inout) {
    try {
        if (!inout || inout->size < offsetof(SqvfrUpscaleState, view) + sizeof(int32_t)) return 0;
        const int view = inout->view;
        if (view < 0 || view > 3) return 0;
        State& s = st();
        SqvfrUpscaleState out = sqvfr::sized<SqvfrUpscaleState>();
        out.view = view;
        {
            std::lock_guard guard(s.data);
            if (!s.started) return 0;
            const int kind = predicted(s);
            out.on = kind != SQVFR_UPSCALE_NONE && ((s.views >> view) & 1u) ? 1 : 0;
            out.upscaler = out.on ? kind : SQVFR_UPSCALE_NONE;
            out.renderScale = out.on ? render_scale(s, view) : 1.0;
            out.jitterPhases = s.phases;
            const bool evaluating = out.on && s.ok[view].frame != kNoFrame && s.ok[view].frame + 1 == s.frames;
            if (evaluating && view >= 2 && s.cfg.textureSharpening >= 1)
                out.mipBias = static_cast<float>(std::log2(out.renderScale) - 1.0);
            else if (evaluating && view < 2 && s.cfg.textureSharpening >= 2)
                out.mipBias = -1.0f;
        }
        sqvfr::write_sized(inout, out);
        return 1;
    } catch (...) {
        return 0;
    }
}

int32_t jitter(SqvfrUpscaleJitter* inout) {
    try {
        if (!inout || inout->size < offsetof(SqvfrUpscaleJitter, jitter)) return 0;
        SqvfrUpscaleJitter j = sqvfr::read_sized(inout);
        j.jitter[0] = j.jitter[1] = j.clipShift[0] = j.clipShift[1] = 0;
        j.phase = 0, j.phases = 0;
        bool on = false;
        if (j.view >= 0 && j.view <= 3 && j.renderWidth && j.renderHeight) {
            State& s = st();
            Desc wanted;
            wanted.w = j.renderWidth, wanted.h = j.renderHeight, wanted.ow = j.outputWidth, wanted.oh = j.outputHeight;
            std::lock_guard guard(s.data);
            j.phases = s.phases;
            j.phase = static_cast<uint32_t>(s.frames % (s.phases ? s.phases : dlss::kJitterPhases));
            on = view_will_evaluate(s, j.view, wanted);
            if (on) {
                double sx = 0, sy = 0, cx = 0, cy = 0;
                dlss::jitter_pixels(static_cast<unsigned>(s.frames % 0x7fffffffull), sx, sy, s.phases);
                dlss::clip_shift_for(sx, sy, j.renderWidth, j.renderHeight, cx, cy);
                j.jitter[0] = static_cast<float>(sx), j.jitter[1] = static_cast<float>(sy);
                j.clipShift[0] = static_cast<float>(cx), j.clipShift[1] = static_cast<float>(cy);
            }
        }
        sqvfr::write_sized(inout, j);
        return on ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

int32_t evaluate(const char* modId, void* context, const SqvfrUpscaleView* in) {
    try {
        State& s = st();
        std::lock_guard guard(s.work);
        return evaluate_locked(s, modId && *modId ? modId : "a mod", context, in);
    } catch (...) {
        return 0;
    }
}

void stop(const char*, void* context) {
    try {
        State& s = st();
        std::lock_guard guard(s.work);
        stop_locked(s, static_cast<ID3D11DeviceContext*>(context), "by the mod");
    } catch (...) {
    }
}

void settings_changed(const DlssSettings& settingsIn) {
    const DlssSettings settings = honoured(settingsIn);
    State& s = st();
    std::lock_guard guard(s.data);
    if (s.pendingSet ? s.pending == settings : s.cfg == settings) return;  // (one game's own settings: no change)
    if (s.pendingSet && s.cfg == settings) {                               // back to what runs: nothing to take
        s.pendingSet = false;
        return;
    }
    s.pending = settings;
    s.pendingSet = true;
    s.pendingAt = Clock::now();
}

void frame_ended() {
    State& s = st();
    std::string line;
    {
        std::lock_guard guard(s.data);
        ++s.frames;
        const Clock::time_point now = Clock::now();
        if (s.lastEnd.time_since_epoch().count())
            s.frameMs = std::clamp(std::chrono::duration<double, std::milli>(now - s.lastEnd).count(), 1.0, 100.0);
        s.lastEnd = now;
        if (!s.pendingSet) return;
        DlssSettings onlySharpening = s.cfg;
        onlySharpening.textureSharpening = s.pending.textureSharpening;
        const bool remakes = !(onlySharpening == s.pending);
        if (remakes && now - s.pendingAt < std::chrono::milliseconds(settleMs.load())) return;
        const DlssSettings old = s.cfg;
        s.cfg = s.pending;
        s.pendingSet = false;
        if (old.focusScale != s.cfg.focusScale || old.upscaler != s.cfg.upscaler || old.on != s.cfg.on)
            s.focusSrOff = false;  // the player's new choice is tried again
        s.phases = phases_for(s);
        if (s.started)
            line = "upscale: " + s.mod +
                   ": settings taken at the frame boundary: " + settings_text(s.cfg, (s.views & 0xCu) != 0) +
                   "; jitter " + std::to_string(s.phases) + " phases" +
                   (remakes ? "" : " (texture sharpening alone: no feature made again)");
    }
    if (!line.empty()) log_line(line.c_str());
}

void session_ended() {
    try {
        State& s = st();
        std::lock_guard guard(s.work);
        stop_locked(s, nullptr, "at the session's end");
        std::lock_guard data(s.data);
        s.offered = false;
    } catch (...) {
    }
}

bool page_offered() {
    State& s = st();
    std::lock_guard guard(s.data);
    return s.offered;
}

void set_verbose(bool on) {
    st().verbose.store(on, std::memory_order_relaxed);
}

namespace testing {

void use_fake(Fake* fake) {
    State& s = st();
    std::lock_guard guard(s.work);
    s.fake = fake;
    s.fakeBackend.reset();
}

void settle_ms(int ms) {
    settleMs.store(ms < 0 ? 0 : ms);
}

int held() {
    State& s = st();
    std::lock_guard guard(s.work);
    int n = 0;
    for (const Slot& slot : s.slots)
        n += (slot.made ? 1 : 0) + (slot.f.depth ? 1 : 0) + (slot.f.vectors ? 1 : 0) + (slot.f.output ? 1 : 0) +
             (slot.f.colour ? 1 : 0);
    n += (s.device ? 1 : 0) + (s.vs ? 1 : 0) + (s.ps ? 1 : 0) + (s.constants ? 1 : 0) + (s.raster ? 1 : 0);
    return n;
}

}  // namespace testing

}  // namespace simqvfr::upscale
