// The DLSS views module's views (state.h Slot): the module started on the game's device, the upscaler started, and
// each view's feature and textures made, remade for a new size, and let go of.
#include "../dlss_views.h"
#include "state.h"

#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

#include "../../log.h"
#include "../d3d11_kit.h"
#include "../dlss_math.h"
#include "../dlss_views_shaders.h"
#include "../fsr_upscale.h"
#include "../ngx_dlss.h"
#include "../nvof_flow.h"
#include "../upscaler_owner.h"

namespace simqvfr {
namespace dlss_views_impl {

bool initialize(ID3D11DeviceContext* context) {
    context->GetDevice(&d.device);
    if (!d.device) {
        give_up("the context has no device");
        return false;
    }
    const D3D_SHADER_MACRO ms[] = {{"MS", "1"}, {nullptr, nullptr}};
    const auto vs = compile(kVectorsShader, "vs", "vs_5_0", nullptr);
    const auto psMs = compile(kVectorsShader, "ps", "ps_5_0", ms);
    const auto psSs = compile(kVectorsShader, "ps", "ps_5_0", nullptr);
    const auto check = compile(kCheckShader, "ps", "ps_5_0", nullptr);
    const D3D_SHADER_MACRO vec[] = {{"VEC", "1"}, {nullptr, nullptr}};
    const auto checkVec = compile(kCheckShader, "ps", "ps_5_0", vec);
    const auto stretch = compile(kStretchShader, "ps", "ps_5_0", nullptr);
    const auto bandOutside = compile(kBandOutsideShader, "ps", "ps_5_0", nullptr);
    const auto framegenVectors = compile(kFramegenVectorsShader, "ps", "ps_5_0", nullptr);
    if (d.cfg.lightGlow == kLightGlowBrightLights)
        say("the lights' glow: Bright lights (the drawn view's peaks merged over the upscaler's output, DLSS's exposure "
            "its own; floor %.2f, ratio %.2f, strength %.2f)",
            d.cfg.highlightFloor, d.cfg.highlightRatio, d.cfg.highlightStrength);
    else
        say("the lights' glow: %d%% (at night DLSS's exposure x%.4f and the knee; low x%.4f, high x%.4f; night at a "
            "brightness of %.4f or less, none from %.4f; the knee %.2f or %.0f times the brightness)",
            d.cfg.lightGlow, dlss_light_glow_scale(d.cfg.lightGlow, d.cfg.glowScaleLow, d.cfg.glowScaleHigh),
            d.cfg.glowScaleLow, d.cfg.glowScaleHigh, d.cfg.adaptNight, d.cfg.adaptDay, d.cfg.kneeLevel, d.cfg.kneeRelative);
    const D3D_SHADER_MACRO bothMs[] = {{"MS", "1"}, {"DEPTH_MS", "1"}, {nullptr, nullptr}};
    const auto psBoth = compile(kVectorsShader, "ps", "ps_5_0", bothMs);
    const auto copyMs = compile(kDepthCopyShader, "ps", "ps_5_0", ms);
    const auto copySs = compile(kDepthCopyShader, "ps", "ps_5_0", nullptr);
    const auto measureMs = compile(kDepthMeasureShader, "ps", "ps_5_0", ms);
    const auto measureSs = compile(kDepthMeasureShader, "ps", "ps_5_0", nullptr);
    const auto keepFarMs = compile(kDepthKeepFarShader, "ps", "ps_5_0", ms);
    const auto keepFarSs = compile(kDepthKeepFarShader, "ps", "ps_5_0", nullptr);
    const auto made = [&](const ComPtr<ID3DBlob>& code, ComPtr<ID3D11PixelShader>& ps) {
        return code && SUCCEEDED(d.device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &ps));
    };
    if (!made(psMs, d.vectorsCopyMs) || !made(copyMs, d.depthCopyMs) || !made(copySs, d.depthCopySs) ||
        !made(measureMs, d.measureMs) || !made(measureSs, d.measureSs) || !made(keepFarMs, d.keepFarMs) ||
        !made(keepFarSs, d.keepFarSs) || !made(bandOutside, d.bandOutside) || !made(checkVec, d.checkVec) ||
        !made(framegenVectors, d.framegenVectors)) {
        give_up("its shaders couldn't be made");
        return false;
    }
    if (!vs || !psBoth || !psSs || !check || !stretch ||
        FAILED(d.device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &d.vs)) ||
        FAILED(d.device->CreatePixelShader(psBoth->GetBufferPointer(), psBoth->GetBufferSize(), nullptr, &d.vectorsMs)) ||
        FAILED(d.device->CreatePixelShader(psSs->GetBufferPointer(), psSs->GetBufferSize(), nullptr, &d.vectorsSs)) ||
        FAILED(d.device->CreatePixelShader(check->GetBufferPointer(), check->GetBufferSize(), nullptr, &d.check)) ||
        FAILED(d.device->CreatePixelShader(stretch->GetBufferPointer(), stretch->GetBufferSize(), nullptr, &d.stretch))) {
        give_up("its shaders couldn't be made");
        return false;
    }
    bool ok = make_constant_buffer(d.device.Get(), sizeof(Constants), d.constants) &&
              make_linear_clamp_sampler(d.device.Get(), d.linearClamp);
    {  // band_outside's blend: the eye's colour by its share, the target's alpha left as it was
        D3D11_BLEND_DESC bd{};
        auto& t = bd.RenderTarget[0];
        t.BlendEnable = TRUE;
        t.SrcBlend = D3D11_BLEND_SRC_ALPHA;
        t.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        t.BlendOp = D3D11_BLEND_OP_ADD;
        t.SrcBlendAlpha = D3D11_BLEND_ZERO;
        t.DestBlendAlpha = D3D11_BLEND_ONE;
        t.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        t.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
        ok = ok && SUCCEEDED(d.device->CreateBlendState(&bd, &d.bandBlend));
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = td.Height = 64;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    td.SampleDesc.Count = 1;
    for (int i = 0; i < 4 && ok; ++i) {
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        td.CPUAccessFlags = 0;
        ok = SUCCEEDED(d.device->CreateTexture2D(&td, nullptr, &d.checkTarget[i])) &&
             SUCCEEDED(d.device->CreateRenderTargetView(d.checkTarget[i].Get(), nullptr, &d.checkRtv[i]));
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ok = ok && SUCCEEDED(d.device->CreateTexture2D(&td, nullptr, &d.checkRead[i]));
    }
    if (!ok) {
        give_up("its buffers couldn't be made");
        return false;
    }
    d.vendor = fsr::adapter_vendor(d.device.Get());
    d.ready = true;
    return true;
}

// The scene's depth target as a shader resource (its first sample read by the vectors' shader).
bool depth_view(ID3D11DepthStencilView* dsv, unsigned& width, unsigned& height) {
    ComPtr<ID3D11Resource> resource;
    if (dsv)
        dsv->GetResource(&resource);
    ComPtr<ID3D11Texture2D> texture;
    if (!resource || FAILED(resource.As(&texture)))
        return false;
    D3D11_TEXTURE2D_DESC td;
    texture->GetDesc(&td);
    width = td.Width;
    height = td.Height;
    if (resource.Get() == d.depthFor)
        return d.depthSrv != nullptr;
    d.depthFor = resource.Get();
    d.depthSrv.Reset();
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    switch (td.Format) {
    case DXGI_FORMAT_R32_TYPELESS: format = DXGI_FORMAT_R32_FLOAT; break;
    case DXGI_FORMAT_R24G8_TYPELESS: format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS; break;
    case DXGI_FORMAT_R32G8X24_TYPELESS: format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS; break;
    case DXGI_FORMAT_R16_TYPELESS: format = DXGI_FORMAT_R16_UNORM; break;
    default: break;
    }
    d.depthMs = td.SampleDesc.Count > 1;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = format;
    sd.ViewDimension = d.depthMs ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    if (format == DXGI_FORMAT_UNKNOWN || !(td.BindFlags & D3D11_BIND_SHADER_RESOURCE) ||
        FAILED(d.device->CreateShaderResourceView(resource.Get(), &sd, &d.depthSrv))) {
        d.depthSrv.Reset();
        if (!d.depthRefusedLogged) {
            d.depthRefusedLogged = true;
            say("the scene's depth target can't be read (%ux%u format %d x%u, bind flags 0x%x)", td.Width,
                          td.Height, static_cast<int>(td.Format), td.SampleDesc.Count, td.BindFlags);
        }
        return false;
    }
    say("depth from the scene's depth target (%ux%u format %d x%u)", td.Width, td.Height,
                  static_cast<int>(td.Format), td.SampleDesc.Count);
    return true;
}

bool make(ComPtr<ID3D11Texture2D>& texture, unsigned w, unsigned h, DXGI_FORMAT format, UINT bind) {
    return make_texture2d(d.device.Get(), texture, w, h, format, bind);
}

// The upscaler the run asks for on this GPU: AMD FSR when asked, or with fsrWhereNoDlss where NGX can't run (a GPU not
// NVIDIA's, or NGX refused to start).
int wanted_backend() {
    return d.cfg.upscaler == 1 || (d.cfg.fsrWhereNoDlss && (d.vendor != fsr::kVendorNvidia || d.ngxRefused)) ? 1 : 0;
}

// The overlay's name for what runs (dlss_upscaler_badge): 0 DLSS, else FSR's provider major * 100 + minor.
std::atomic<int> badge{0};

const char* backend_name(int backend) { return backend == 1 ? "AMD FSR" : "NVIDIA DLSS"; }

// Bright lights' textures of a view let go of (it isn't chosen any more, or the view is emptied).
void release_highlights(Slot& s) {
    s.hlDrawn.Reset();
    s.hlMerged.Reset();
    s.hlDrawnSrv.Reset();
    s.hlOutputSrv.Reset();
    s.hlMergedRtv.Reset();
    std::memset(s.hlSize, 0, sizeof(s.hlSize));
    s.hlFormat = DXGI_FORMAT_UNKNOWN;
    s.hlFor = nullptr;
    s.hlRefused = false;
}

// A view's feature let go of by its upscaler (FSR's once both devices are through its work, with our views of its
// textures, Bright lights' among them), the slot emptied.
void release_slot(Slot& s) {
    if (s.feature)
        ngx::release(s.feature);
    if (s.fsrView) {
        ComPtr<ID3D11DeviceContext> context;
        if (d.device)
            d.device->GetImmediateContext(&context);
        IUnknown* const keep[] = {s.depth.Get(),       s.vectors.Get(),    s.output.Get(),     s.colourIn.Get(),
                                  s.depthRtv.Get(),    s.vectorsRtv.Get(), s.depthSrv.Get(),   s.vectorsSrv.Get(),
                                  s.hlOutputSrv.Get(), s.hlDrawn.Get(),    s.hlDrawnSrv.Get(), s.hlMerged.Get(),
                                  s.hlMergedRtv.Get(), s.reactive.Get()};
        fsr::release(context.Get(), s.fsrView, keep, static_cast<unsigned>(std::size(keep)));
    }
    release_highlights(s);
    s = Slot{};
}

// The upscaler the run asks for, started (once a session each; a second start answers as the first did). False: it
// couldn't start (given up for the session, the log says why).
bool start_backend() {
    if (d.vectorsOnly)  // frame generation's vectors alone: no upscaler
        return true;
    const int want = wanted_backend();
    if (d.backend == want)
        return true;
    if (int other = 0; !upscaler_owner::claim(upscaler_owner::kDlssViews, &other)) {  // one user of NGX and FSR
        give_up(
            (std::string("NGX and AMD FSR are held by ") + upscaler_owner::name(other) + " in this process").c_str());
        return false;
    }
    std::string why;
    char focusMode[96] = "";
    if (d.cfg.views >= 2)
        std::snprintf(focusMode, sizeof(focusMode), " and the focus views (%s, %d%%)",
                      want == 1 && d.cfg.focusScale >= 100 ? "native AA" : dlss::focus_mode_name(d.cfg.focusScale),
                      d.cfg.focusScale);
    if (want == 1) {
        const fsr::Provider provider = d.cfg.fsrProvider == 3 ? fsr::Provider::Fsr3 : fsr::Provider::Newest;
        if (!fsr::start(d.device.Get(), d.cfg.fsrFolder.c_str(), provider, why)) {
            give_up(("AMD FSR: " + why).c_str());
            return false;
        }
        const std::wstring folder = fsr::loaded_folder();
        say("AMD FSR started on our Direct3D 12 device on the game's graphics card (vendor 0x%04x%s; AMD's runtime from %ls); "
            "providers it offers here: %s; asked for: %s; views: the eyes%s; jitter %s (%u phases); colour %s; reactive "
            "mask %s; NGX's presets don't apply",
            d.vendor, d.cfg.upscaler == 1 ? "" : ", FSR as the GPU is AMD's", folder.c_str(), fsr::providers().c_str(),
            provider == fsr::Provider::Fsr3 ? "the newest FSR 3.x" : "the newest", focusMode, d.cfg.jitter ? "on" : "off",
            d.phases, d.cfg.ldrInput ? "LDR (0..1)" : "HDR, FSR's auto exposure",
            d.cfg.fsrReactive ? "from the game's side" : "none");
    } else {
        const std::wstring data = (std::filesystem::path(simqvfr::log_directory()) / L"ngx").wstring();
        if (!ngx::start(d.device.Get(), d.cfg.dllFolder.c_str(), data.c_str(), why)) {
            if (d.cfg.fsrWhereNoDlss && fsr::built_in() && !d.ngxRefused) {  // an older NVIDIA card: FSR instead
                d.ngxRefused = true;
                say("NGX didn't start (%s): AMD FSR in its place", why.c_str());
                return start_backend();
            }
            give_up(why.c_str());
            return false;
        }
        const std::wstring lookedIn =
            d.cfg.dllFolder.empty() ? std::wstring(L"Sim-QVFR's folder") : d.cfg.dllFolder + L", then Sim-QVFR's folder";
        badge = 0;
        say("NGX started on the game's device (nvngx_dlss.dll looked for in %ls); views: the eyes%s; jitter %s (%u phases); "
            "presets: the eyes %s, the focus views %s",
            lookedIn.c_str(), focusMode, d.cfg.jitter ? "on" : "off", d.phases,
            dlss::preset_name(d.cfg.eyePreset >= 0 ? d.cfg.eyePreset : d.cfg.preset), dlss::preset_name(d.cfg.preset));
    }
    for (Slot& s : d.slots)  // another upscaler's features: made again by this one at their next pass
        if (s.feature || s.fsrView)
            release_slot(s);
    d.backend = want;
    return true;
}

namespace {

// Frame generation's vectors' texture for an eye's slot (DlssRun::framegenVectors).
bool make_framegen_vectors(Slot& s, unsigned w, unsigned h) {
    const UINT bind = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    return make(s.fgVectors, w, h, DXGI_FORMAT_R16G16_FLOAT, bind) &&
           SUCCEEDED(d.device->CreateRenderTargetView(s.fgVectors.Get(), nullptr, &s.fgVectorsRtv)) &&
           SUCCEEDED(d.device->CreateShaderResourceView(s.fgVectors.Get(), nullptr, &s.fgVectorsSrv));
}

// Vectors only (DlssRun::framegenVectors, DLSS off): an eye's depth, vectors and frame generation's vectors (and the
// flow's depth before), no feature. Made at once for a new size (no feature to settle).
bool ensure_plain(Slot& s, int index, unsigned w, unsigned h, DXGI_FORMAT format, bool inverted) {
    if (s.feature || s.fsrView || s.plain)
        release_slot(s);
    s = Slot{};
    s.width = s.outWidth = w;
    s.height = s.outHeight = h;
    s.format = format;
    s.inverted = inverted;
    s.backend = d.backend;
    s.plain = true;
    // The render's size (the default), or half each way where asked (DlssRun::framegenHalf: a quarter of the memory
    // and of the passes' pixels, the nearest surface per 2x2 block) unless the optical flow reads them at full size.
    s.half = d.cfg.framegenHalf && !flow::wanted() ? 2 : 1;
    s.texW = (w + s.half - 1) / s.half;
    s.texH = (h + s.half - 1) / s.half;
    const UINT targets = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    bool ok = index < 4 && make(s.depth, s.texW, s.texH, DXGI_FORMAT_R32_FLOAT, targets) &&
              make(s.vectors, s.texW, s.texH, DXGI_FORMAT_R16G16_FLOAT, targets | D3D11_BIND_UNORDERED_ACCESS) &&
              SUCCEEDED(d.device->CreateRenderTargetView(s.depth.Get(), nullptr, &s.depthRtv)) &&
              SUCCEEDED(d.device->CreateRenderTargetView(s.vectors.Get(), nullptr, &s.vectorsRtv)) &&
              SUCCEEDED(d.device->CreateShaderResourceView(s.depth.Get(), nullptr, &s.depthSrv)) &&
              SUCCEEDED(d.device->CreateShaderResourceView(s.vectors.Get(), nullptr, &s.vectorsSrv)) &&
              make_framegen_vectors(s, s.texW, s.texH);
    if (ok && flow::wanted())  // the flow's depth test: the frame before's depth
        ok = make(s.depthBefore, w, h, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE) &&
             SUCCEEDED(d.device->CreateShaderResourceView(s.depthBefore.Get(), nullptr, &s.depthBeforeSrv));
    if (!ok) {
        say("view %d: frame generation's vectors' textures at %ux%u couldn't be made", index, w, h);
        s = Slot{};
        s.width = s.outWidth = w, s.height = s.outHeight = h, s.format = format, s.inverted = inverted;
        s.backend = d.backend;
        s.refused = true;
        return false;
    }
    ++d.plainMade;
    if (index >= 0 && index < 2 && (d.plainLogged[index][0] != w || d.plainLogged[index][1] != h)) {  // once a size
        d.plainLogged[index][0] = w;
        d.plainLogged[index][1] = h;
        say("view %d: vectors for frame generation alone at %ux%u, made at %ux%u (DLSS off)", index, w, h, s.texW, s.texH);
    }
    return true;
}

}  // namespace

// The view's feature and textures at these sizes, drawn at w x h and made into ow x oh (made again when they change: a
// live resolution change, super resolution starting or stopping, another upscaler).
bool ensure(ID3D11DeviceContext* context, Slot& s, int index, unsigned w, unsigned h, unsigned ow, unsigned oh,
            DXGI_FORMAT format, bool inverted) {
    const bool amd = d.backend == 1;
    // NGX's presets (the eyes are views 0-1); FSR has none.
    const int preset = amd ? 0 : index < 2 && d.cfg.eyePreset >= 0 ? d.cfg.eyePreset : d.cfg.preset;
    const bool infinite = amd && d.cameraInfinite;
    s.waiting = false;
    // Vectors only: a slot is made again only for another size, format or depth convention. (Not the preset, the
    // upscaler or the far plane, none of which it has: comparing them made every pass make it again, its frame before
    // lost each time and every vector zero; the framegen3 run, an eye preset of K.)
    if (d.vectorsOnly && s.plain && s.width == w && s.height == h && s.format == format && s.inverted == inverted)
        return true;
    if (s.width == w && s.height == h && s.outWidth == ow && s.outHeight == oh && s.format == format &&
        s.inverted == inverted && s.preset == preset && s.backend == d.backend && s.infinite == infinite &&
        s.plain == d.vectorsOnly)
        return s.feature != nullptr || s.fsrView != nullptr || s.plain;
    if (d.vectorsOnly)
        return ensure_plain(s, index, w, h, format, inverted);
    // Only its size changed (live resolution): made again once the size has settled (kResizeSettleMs).
    if ((s.feature || s.fsrView) && s.format == format && s.inverted == inverted && s.preset == preset &&
        s.backend == d.backend && s.infinite == infinite) {
        const unsigned long long now = GetTickCount64();
        if (s.waitW != w || s.waitH != h || s.waitOW != ow || s.waitOH != oh) {
            s.waitW = w, s.waitH = h, s.waitOW = ow, s.waitOH = oh;
            s.waitSince = now;
        }
        // Settled: one view's feature a frame, so the two focus views' rebuilds are two short hitches, not one long one.
        if (now - s.waitSince < kResizeSettleMs || d.resizedFrame == d.frame) {
            s.waiting = true;
            ++d.resizeWaits;
            return false;
        }
        d.resizedFrame = d.frame;
    }
    if (s.feature || s.fsrView || s.plain) {
        release_slot(s);
        ++d.recreated;
    }
    s = Slot{};
    const auto note = [&] {  // what the slot is for (kept after a refusal: not tried again at the same sizes)
        s.width = w, s.height = h, s.outWidth = ow, s.outHeight = oh, s.preset = preset, s.format = format;
        s.inverted = inverted, s.backend = d.backend, s.infinite = infinite;
    };
    note();
    const bool upscale = ow != w || oh != h;
    const UINT targets = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    unsigned result = 0;
    LARGE_INTEGER t0{}, t1{}, freq{};
    QueryPerformanceCounter(&t0);
    bool ok = true;
    if (amd) {  // FSR's context first: our depth, vectors and its output are its shared textures
        s.fsrView = fsr::create(w, h, ow, oh, format, inverted, infinite, result, !d.cfg.ldrInput, d.cfg.fsrReactive);
        ok = s.fsrView != nullptr;
        if (ok) {
            const fsr::Textures t = fsr::textures(s.fsrView);
            s.depth = t.depth;
            s.vectors = t.vectors;
            s.output = t.output;
            s.colourIn = t.colour;
            s.reactive = t.reactive;
        }
    } else {
        ok = make(s.depth, w, h, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE) &&
             make(s.vectors, w, h, DXGI_FORMAT_R16G16_FLOAT, targets) && make(s.output, ow, oh, format, targets);
    }
    const bool textures = ok;
    ok = ok && SUCCEEDED(d.device->CreateRenderTargetView(s.depth.Get(), nullptr, &s.depthRtv)) &&
         SUCCEEDED(d.device->CreateRenderTargetView(s.vectors.Get(), nullptr, &s.vectorsRtv)) &&
         SUCCEEDED(d.device->CreateShaderResourceView(s.depth.Get(), nullptr, &s.depthSrv)) &&
         SUCCEEDED(d.device->CreateShaderResourceView(s.vectors.Get(), nullptr, &s.vectorsSrv));
    for (int i = 0; i < 2 && ok && d.cfg.gate; ++i)
        ok = make(s.colour[i], w, h, format, D3D11_BIND_SHADER_RESOURCE) &&
             SUCCEEDED(d.device->CreateShaderResourceView(s.colour[i].Get(), nullptr, &s.colourSrv[i]));
    if (ok && (d.cfg.gate || flow::wanted()))  // the gate's and the flow's depth test: the frame before's depth
        ok = make(s.depthBefore, w, h, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE) &&
             SUCCEEDED(d.device->CreateShaderResourceView(s.depthBefore.Get(), nullptr, &s.depthBeforeSrv));
    if (ok && d.cfg.framegenVectors && index < 4)  // frame generation's vectors (the eyes' and their focus views')
        ok = make_framegen_vectors(s, w, h);
    if (ok && !amd)
        s.feature = ngx::create(context, w, h, ow, oh, inverted, preset, result, !d.cfg.ldrInput);
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&freq);
    if (amd ? ok : s.feature != nullptr)  // what a live change's stutter is made of: each view's feature made again
        say("view %d's feature made in %.1f ms (%ux%u%s, %s%s)", index,
            1000.0 * static_cast<double>(t1.QuadPart - t0.QuadPart) / static_cast<double>(freq.QuadPart), w, h,
            upscale ? " upscaled" : "", amd ? "AMD FSR" : "preset ", amd ? "" : dlss::preset_name(preset));
    int madeWith = preset;  // the preset the feature was made with
    if (!amd && !s.feature && ok && preset != 0) {  // a DLL without that preset: NGX's default for the mode instead
        unsigned again = 0;
        s.feature = ngx::create(context, w, h, ow, oh, inverted, 0, again, !d.cfg.ldrInput);
        if (s.feature) {
            say("view %d: NGX refused preset %s (NGX 0x%08x): made with its default for the mode instead", index,
                dlss::preset_name(preset), result);
            madeWith = 0;
        } else {
            result = again;
        }
    }
    if (!(amd ? ok : s.feature != nullptr)) {
        say("view %d's feature at %ux%u%s (preset %s, format %d) couldn't be made (%s, %s 0x%08x)", index, w, h,
            upscale ? " for an upscale" : "", dlss::preset_name(preset), static_cast<int>(format),
            !textures && !amd ? "its textures" : amd ? (textures ? "its views" : "FSR refused") : "NGX refused",
            amd ? "FSR" : "NGX", result);
        if (s.fsrView || s.feature)
            release_slot(s);
        note();
        s.refused = true;
        if (upscale) {  // the focus views go back to their size and DLAA (from the next frame: dlss_focus_scale)
            if (!d.focusSrOff)
                say("super resolution on the focus views off for this session: they're drawn at their size with %s",
                    amd ? "FSR's native AA" : "DLAA");
            d.focusSrOff = true;
        } else if (++d.createFailures >= 4) {
            give_up("the features can't be made");
        }
        return false;
    }
    if (amd) {
        if (upscale)
            say("view %d's FSR context made at %ux%u up to %ux%u (%s, %d%%, format %d, depth %s%s, %s)", index, w, h, ow,
                oh, dlss::focus_mode_name(d.cfg.focusScale), d.cfg.focusScale, static_cast<int>(format),
                inverted ? "inverted" : "0 near", infinite ? ", infinite far plane" : "",
                d.cfg.ldrInput ? "LDR colour" : "HDR colour, auto exposure");
        else
            say("view %d's FSR context made at %ux%u (native AA, format %d, depth %s%s, %s)", index, w, h,
                static_cast<int>(format), inverted ? "inverted" : "0 near", infinite ? ", infinite far plane" : "",
                d.cfg.ldrInput ? "LDR colour" : "HDR colour, auto exposure");
        if (!d.fsrProviderNamed) {
            d.fsrProviderNamed = true;
            say("FSR provider in use: %s", fsr::provider_in_use().c_str());
        }
        int major = 0, minor = 0;
        if (sscanf_s(fsr::provider_in_use().c_str(), "%d.%d", &major, &minor) < 1)
            major = 3, minor = 1;
        badge = major * 100 + minor;
        return true;
    }
    // NGX's own line on the preset it took for the feature's mode follows (ngx_dlss.cpp), "ngx: (DLAA) Using App hint
    // Preset F" or "... using title default Preset K".
    if (upscale)
        say("view %d's DLSS feature made at %ux%u up to %ux%u (%s, preset %s, format %d, depth %s)", index, w, h, ow, oh,
            dlss::focus_mode_name(d.cfg.focusScale), dlss::preset_name(madeWith), static_cast<int>(format),
            inverted ? "inverted" : "0 near");
    else
        say("view %d's DLAA feature made at %ux%u (preset %s, format %d, depth %s)", index, w, h, dlss::preset_name(madeWith),
            static_cast<int>(format), inverted ? "inverted" : "0 near");
    if (!d.dllNamed) {  // which one NGX took: the player's, Sim-QVFR's own, or one beside the game's exe
        d.dllNamed = true;
        const std::wstring dll = ngx::loaded_dll();
        say("nvngx_dlss.dll in use: %ls", dll.empty() ? L"(none loaded in this process)" : dll.c_str());
    }
    return true;
}

}  // namespace dlss_views_impl
}  // namespace simqvfr
