// ACC's API route: the focus views' tone mapping, paste and compose gate (steps 5b and 6).

#include "games/acc/api_focus/tone.h"

#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
#include <utility>
#include <cstdint>

#include "engine/d3d11_copy_guard.h"
#include "dev_build.h"
#include "engine/d3d11_state_guard.h"
#include "games/game_notice.h"
#include "games/acc/focus_dlaa.h"
#include "games/acc/periphery_dlaa.h"
#include "games/acc/api_focus_trace.h"
#include "engine/gpu_marks.h"
#include "games/acc/api_focus/batch.h"
#include "games/acc/api_focus/cut.h"
#include "games/acc/api_focus/dlaa_dump.h"
#include "games/acc/api_focus/eye_resample.h"
#include "games/acc/api_focus/focus_gates.h"
#include "games/acc/api_focus/mvr_probes.h"
#include "games/acc/api_focus/pass_compare.h"
#include "games/acc/api_focus/room.h"
#include "games/acc/api_focus/shader_variants.h"

namespace acc {

namespace api_focus_impl {

// ---- R1 step 5b: the focus views' tone mapping -----------------------------------------------------------------------
// ACC tone-maps each eye in one pass over its whole output rectangle (2026-11-15 12:06 census, entries 138 / 169: a
// viewport 5190x4168 at 0 or 5190 of the 10380x4168 pair; UE's DrawRectangle at VS1 = (5190 4168 0 0) (5190 4168 0 0)
// (1/5190 1/4168 1/6928 1/4168); inputs: t0 the eye's upscaled colour, 5190x4168 of a 6928x4168 texture, t1 the
// bloom, 2595x2084 of a 3464x2084 one, a 1024x1024 mask and a 32^3 colour table; exposure from 1x1 textures). The
// eye fills the same share of the colour and the bloom textures (0.7491339 x 1).
// That pass is drawn again for the eye's focus view into a final image of ours (reissue_tone below).
ComPtr<ID3D11Texture2D> focusFinal;

ComPtr<ID3D11RenderTargetView> focusFinalRtv;

DXGI_FORMAT focusFinalFormat = DXGI_FORMAT_UNKNOWN;

std::unordered_map<ID3D11Buffer*, ComPtr<ID3D11Buffer>> postCbs;  // the pass's DrawRectangle, rewritten

ToneGate toneGate[2];

int toneImages[2] = {0, 0};

int toneRectangleLogged = -1;  // -1: not yet; else what was last logged

int toneRectangleNow = -1;     // the settings trace: this claim's DrawRectangle (1, 0; -1 reissue_tone stopped before)

// Eye UV (0-1 over the eye's view) = focus UV x scale + bias: the clip remap backwards.
void focus_to_eye_uv(int e, double& sx, double& sy, double& bx, double& by) {
    const EyeFocus& ef = eyes[e];
    sx = 1 / ef.now.a;
    sy = 1 / ef.now.c;
    bx = 0.5 - (1 + ef.now.b) / (2 * ef.now.a);
    by = 0.5 - (1 - ef.now.d) / (2 * ef.now.c);
}

// R1 step 6: the focus view's final image into the eye's own final image, texel for texel (the box is on the output
// grid), right after the eye's tone mapping pass and before anything the game draws over its final image or does
// with it (its mirror, the frame it hands the runtime). A feathered edge blends it into the eye's own pixels.
ComPtr<ID3D11VertexShader> pasteVs;

ComPtr<ID3D11PixelShader> pastePs;

ComPtr<ID3D11Buffer> pasteParams;

ComPtr<ID3D11BlendState> pasteBlend;

ComPtr<ID3D11RasterizerState> pasteRaster;

ComPtr<ID3D11ShaderResourceView> focusFinalSrv;

int composeImages = 0;

bool paste_ready() {
    if (pasteVs)
        return true;
    static const char kCode[] = R"(
Texture2D<float4> Focus : register(t0);
cbuffer Params : register(b0) { float4 SourceAndSize; float4 FeatherOutline; };
struct Out { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
Out vs(uint id : SV_VertexID) {
    Out o;
    o.uv = float2(id == 1 ? 2 : 0, id == 2 ? 2 : 0);
    o.pos = float4(o.uv.x * 2 - 1, 1 - o.uv.y * 2, 0, 1);
    return o;
}
float4 ps(Out i) : SV_Target {
    float2 p = i.uv * SourceAndSize.zw;  // the pixel within the focus view (centres at .5)
    float4 c = Focus.Load(int3(SourceAndSize.xy + floor(p), 0));
    float edge = min(min(p.x, SourceAndSize.z - p.x), min(p.y, SourceAndSize.w - p.y));
    if (edge < FeatherOutline.y)
        return float4(1, 0.1, 0.8, 1);  // diagnostics: the box's outline
    return float4(c.rgb, FeatherOutline.x > 0 ? saturate(edge / FeatherOutline.x) : 1);
}
)";
    ComPtr<ID3DBlob> v, f, errors;
    const D3D11_BUFFER_DESC bd = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    D3D11_BLEND_DESC bl{};
    bl.RenderTarget[0].BlendEnable = TRUE;
    bl.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bl.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bl.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
    bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
    const D3D11_RASTERIZER_DESC rs = {D3D11_FILL_SOLID, D3D11_CULL_NONE, FALSE, 0, 0, 0, TRUE, FALSE, FALSE, FALSE};
    if (FAILED(D3DCompile(kCode, sizeof(kCode) - 1, "acc_focus_paste", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &v, &errors)) ||
        FAILED(D3DCompile(kCode, sizeof(kCode) - 1, "acc_focus_paste", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &f, &errors)) ||
        FAILED(device->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &pasteVs)) ||
        FAILED(device->CreatePixelShader(f->GetBufferPointer(), f->GetBufferSize(), nullptr, &pastePs)) ||
        FAILED(device->CreateBuffer(&bd, nullptr, &pasteParams)) || FAILED(device->CreateBlendState(&bl, &pasteBlend)) ||
        FAILED(device->CreateRasterizerState(&rs, &pasteRaster))) {
        pasteVs.Reset();
        return false;
    }
    return true;
}

// Eye `e`'s focus view (of focusFinal) into the game's final image `gameRtv`, whose viewport for that eye is `gvp`.
// The caller holds a state guard. True: drawn.
bool paste_focus(ID3D11DeviceContext* context, int e, const D3D11_VIEWPORT& gvp, ID3D11RenderTargetView* gameRtv) {
    const EyeFocus& ef = eyes[e];
    if (ef.boxPx[0] < 0 || !focusFinal || !paste_ready())
        return false;
    if (!focusFinalSrv) {
        D3D11_RENDER_TARGET_VIEW_DESC rd{};
        focusFinalRtv->GetDesc(&rd);
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = rd.Format;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(device->CreateShaderResourceView(focusFinal.Get(), &sd, &focusFinalSrv)))
            return false;
    }
    const float params[8] = {static_cast<float>(out_x0(e)), 0, static_cast<float>(outW), static_cast<float>(outH),
                             static_cast<float>(config.feather * std::min(outW, outH)), config.outline ? 3.0f : 0.0f, 0, 0};
    context->UpdateSubresource(pasteParams.Get(), 0, nullptr, params, 0, 0);
    const D3D11_VIEWPORT vp = {gvp.TopLeftX + ef.boxPx[0], gvp.TopLeftY + ef.boxPx[1], static_cast<float>(outW),
                               static_cast<float>(outH), 0, 1};
    const D3D11_RECT sc = {static_cast<LONG>(vp.TopLeftX), static_cast<LONG>(vp.TopLeftY), static_cast<LONG>(vp.TopLeftX + outW),
                           static_cast<LONG>(vp.TopLeftY + outH)};
    ID3D11Buffer* cb = pasteParams.Get();
    ID3D11ShaderResourceView* in = focusFinalSrv.Get();
    ID3D11ShaderResourceView* none = nullptr;
    const float factor[4] = {1, 1, 1, 1};
    context->OMSetRenderTargets(1, &gameRtv, nullptr);
    context->OMSetBlendState(pasteBlend.Get(), factor, 0xffffffff);
    context->OMSetDepthStencilState(nullptr, 0);
    context->RSSetState(pasteRaster.Get());
    context->RSSetViewports(1, &vp);
    context->RSSetScissorRects(1, &sc);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(pasteVs.Get(), nullptr, 0);
    context->GSSetShader(nullptr, nullptr, 0);
    context->HSSetShader(nullptr, nullptr, 0);
    context->DSSetShader(nullptr, nullptr, 0);
    context->PSSetShader(pastePs.Get(), nullptr, 0);
    context->PSSetConstantBuffers(0, 1, &cb);
    context->PSSetShaderResources(0, 1, &in);
    {
        simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context, kGpuPaste);
        context->Draw(3, 0);
    }
    context->PSSetShaderResources(0, 1, &none);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    ++totals.pastes;
    return true;
}

// A gate frame's check of the paste: the eye's final image inside the box (the feathered edge left out) against the
// focus view's final image, texel for texel.
void compose_gate(int e, const D3D11_VIEWPORT& gvp, ID3D11Texture2D* eyeFinal) {
    const EyeFocus& ef = eyes[e];
    D3D11_TEXTURE2D_DESC od{};
    eyeFinal->GetDesc(&od);
    if (ef.boxPx[0] < 0 || !colour_supported(od.Format))
        return;
    const int x0 = static_cast<int>(gvp.TopLeftX) + ef.boxPx[0], y0 = static_cast<int>(gvp.TopLeftY) + ef.boxPx[1];
    const D3D11_BOX box = {static_cast<UINT>(x0), static_cast<UINT>(y0), 0, static_cast<UINT>(x0 + outW), static_cast<UINT>(y0 + outH), 1};
    Readback focusR, eyeR;
    if (box.right > od.Width || box.bottom > od.Height || !read_back(focusFinal.Get(), nullptr, focusR) ||
        !read_back(eyeFinal, &box, eyeR))
        return;
    const int margin = static_cast<int>(config.feather * std::min(outW, outH)) + 4;
    uint64_t n = 0, same = 0;
    for (int y = margin; y < outH - margin; y += 3)
        for (int x = margin; x < outW - margin; x += 3) {
            float cf[4], ce[4];
            if (!colour_at(focusR, out_x0(e) + x, y, cf) || !colour_at(eyeR, x0 + x, y0 + y, ce))
                continue;
            ++n;
            same += std::fabs(cf[0] - ce[0]) <= 0.006f && std::fabs(cf[1] - ce[1]) <= 0.006f && std::fabs(cf[2] - ce[2]) <= 0.006f ? 1 : 0;
        }
    totals.lastComposeSame[e] = n ? static_cast<double>(same) / n : 0;
    if (config.gateImages && composeImages < 4) {  // the eye's final image around the box, as shown: the seam to look at
        ++composeImages;
        const int m = 200;
        D3D11_BOX around = box;
        around.left = static_cast<UINT>(std::max(static_cast<int>(gvp.TopLeftX), x0 - m));
        around.top = static_cast<UINT>(std::max(0, y0 - m));
        around.right = static_cast<UINT>(std::min(static_cast<int>(gvp.TopLeftX + gvp.Width), x0 + outW + m));
        around.bottom = static_cast<UINT>(std::min(static_cast<int>(od.Height), y0 + outH + m));
        Readback shown;
        if (read_back(eyeFinal, &around, shown)) {
            const unsigned w = around.right - around.left, h = around.bottom - around.top;
            std::vector<uint8_t> img(static_cast<size_t>(w) * h * 4, 255);
            for (unsigned y = 0; y < h; ++y)
                for (unsigned x = 0; x < w; ++x) {
                    float c[4] = {};
                    colour_at(shown, static_cast<int>(around.left + x), static_cast<int>(around.top + y), c);
                    uint8_t* o = &img[(static_cast<size_t>(y) * w + x) * 4];
                    o[0] = static_cast<uint8_t>(std::clamp(c[2], 0.0f, 1.0f) * 255);
                    o[1] = static_cast<uint8_t>(std::clamp(c[1], 0.0f, 1.0f) * 255);
                    o[2] = static_cast<uint8_t>(std::clamp(c[0], 0.0f, 1.0f) * 255);
                }
            const std::wstring path = captures_path(L"acc-focus-composed-gate" + std::to_wstring(gatesTaken) + L"-eye" + std::to_wstring(e) + L".png");
            if (simqvfr::write_png_bgra(path, img, w, h))
                simqvfr::logf("acc api focus: compose gate %u eye %d: the eye's final image around the box (%u px beyond it) in %ls",
                              gatesTaken, e, static_cast<unsigned>(m), path.c_str());
        }
    }
    simqvfr::logf("acc api focus: compose gate %u frame %llu eye %d: the focus view %dx%d in the eye's final image at %d,%d "
                  "(of its %gx%g): %.2f%% of %llu texels inside the feathered edge equal the focus view's",
                  gatesTaken, static_cast<unsigned long long>(fs.frame), e, outW, outH, ef.boxPx[0], ef.boxPx[1], gvp.Width,
                  gvp.Height, totals.lastComposeSame[e] * 100, static_cast<unsigned long long>(n));
}

// An eye's whole-output pass (the tone mapper)? Its eye, or -1.
int output_pass_eye(const D3D11_VIEWPORT& vp, ID3D11RenderTargetView* rtv, D3D11_TEXTURE2D_DESC& target) {
    // (Output no taller than the eyes, as at periphery DLAA: the eye-size path, reissue_eye_draw's tone pass.)
    if (!rtv || vp.Height <= eyeBuffer[1] || std::fabs(vp.TopLeftY) > 0.5f)
        return -1;
    ComPtr<ID3D11Resource> hold;
    ID3D11Texture2D* t = texture_of(rtv, hold);
    if (!t)
        return -1;
    t->GetDesc(&target);
    // (a few pixels of slack: ACC's final image for eyes 1453 wide is 2907 wide, the right eye at 1453)
    return pc::output_pass_eye(vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height, true, target.Width, target.Height, eyeBuffer[1]);
}

// The tone mapper's draw, again for eye `e`'s focus view. True: drawn.
// (2026-11-15, after three tries at mapping the pass's parameters: 12:20 a vignette lay over the focus view; a virtual
// viewport, a crop of ACC's 1024x1024 mask and a View over the virtual rectangle each left it there, and the pass's
// shaders are made before the session, so their code can't be read at this level.) So nothing of the pass is
// interpreted: it is the EYE's pass, every parameter and every input the eye's own (bloom, mask, exposure, colour
// table), drawn over the whole eye as it would lie around the focus view at the focus view's density (a viewport
// larger than our target, the scissor the focus view), with ONE input changed: the colour, a texture of ours laid out
// like the eye's upscaled colour at that density (the eye over the same share of it) holding the focus view's image
// where the focus view is. Only the pixels inside the scissor are drawn, so only that part of it is ever read. UE's
// DrawRectangle (recognised by the game's own values) gets its UV scale and bias for our texture's whole-texel
// size and placement; every other UV the pass derives is the eye's to within a texel of the bloom.
void tone_gate(int e);

// The frame's record (adapter.h Views4Frame: tangents left, right, up, down; each focus view off-centre in its eye,
// unturned), from the boxes this frame's focus views were drawn with.
void store_record() {
    simqvfr::Views4Frame f{};
    for (int e = 0; e < 2; ++e) {
        const simqvfr::FocusBox& b = eyes[e].box;
        const float outer[4] = {b.eyeTan[0], b.eyeTan[1], b.eyeTan[3], b.eyeTan[2]};
        const float focus[4] = {b.focusTan[0], b.focusTan[1], b.focusTan[3], b.focusTan[2]};
        std::memcpy(f.outerTan[e], outer, sizeof(outer));
        std::memcpy(f.focusTan[e], focus, sizeof(focus));
        f.turn[e] = {0, 0, 0, 1};
    }
    record = f;
    haveRecord = true;
    recordFrame = fs.frame;
}

unsigned eyeSizeToneLogged = 0;

ComPtr<ID3D11Texture2D> eyeSizeFinal;  // both focus views' final images without DLSS, as each was drawn (ours)

// The eye's own tone mapping pass drawn again for eye `e`'s focus view into `twin` (ACC without DLSS): that twin is the
// focus pair's final image; with both eyes', the frame's record.
void eye_size_tone_made(int e, ID3D11RenderTargetView* twin) {
    ComPtr<ID3D11Resource> r;
    twin->GetResource(&r);
    ComPtr<ID3D11Texture2D> t;
    if (!r || FAILED(r.As(&t)))
        return;
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    if (d.Width < static_cast<UINT>(pair_width()) || d.Height < static_cast<UINT>(focusH))
        return;
    // Each eye's own: ACC tone-maps the two eyes into two targets (2026-11-23 15:45 run: the left focus view grey, its
    // half of the right eye's twin never written, when one image was taken for both).
    // And kept in a texture of ours from this moment: the game uses that target again later in the frame, and the twin
    // follows (2026-11-23 16:26 dumps: the left focus view right in its twin when drawn, black in the atlas at the
    // frame's end). Several passes match in a frame; the last one's image stays.
    D3D11_TEXTURE2D_DESC od{};
    if (eyeSizeFinal)
        eyeSizeFinal->GetDesc(&od);
    if (!eyeSizeFinal || od.Width != d.Width || od.Height != d.Height || od.Format != d.Format) {
        D3D11_TEXTURE2D_DESC nd = d;
        nd.MipLevels = nd.ArraySize = 1;
        nd.Usage = D3D11_USAGE_DEFAULT;
        nd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        nd.CPUAccessFlags = nd.MiscFlags = 0;
        eyeSizeFinal.Reset();
        if (d.SampleDesc.Count != 1 || FAILED(device->CreateTexture2D(&nd, nullptr, &eyeSizeFinal)))
            return;
        focusSource[0].Reset();
        focusSource[1].Reset();
    }
    const D3D11_BOX region = {static_cast<UINT>(focus_x0(e)), 0, 0, static_cast<UINT>(focus_x0(e) + focusW),
                              static_cast<UINT>(focusH), 1};
    simqvfr::copy_region(context1, eyeSizeFinal.Get(), 0, region.left, 0, 0, t.Get(), 0, &region, "api_focus.cpp:7994");
    if (focusSource[e].Get() != eyeSizeFinal.Get()) {
        focusSource[e] = eyeSizeFinal;
        if (eyeSizeToneLogged++ < 4)
            simqvfr::logf("acc api focus: eye %d's tone mapping drawn at its own size (no DLSS): its focus view's final image "
                          "kept from the twin %ux%u (format %d)", e, d.Width, d.Height, static_cast<int>(d.Format));
    }
    toneMade[e] = fs.frame;
    // Diagnostics (the right focus view black at periphery DLAA, 2026-11-24 11:40): the centre texel of this eye's slot
    // in the final image and in ACC's DLSS output twin (the colour the pass read), a few times a session.
    static unsigned toneChecks[2] = {0, 0};
    if (fs.frame % 600 == 0 || toneChecks[e] < 3) {
        ++toneChecks[e];
        const auto centre = [&](ID3D11Texture2D* tex, float (&c)[4]) {
            if (!tex)
                return false;
            const UINT x = static_cast<UINT>(focus_x0(e) + focusW / 2), y = static_cast<UINT>(focusH / 2);
            const D3D11_BOX b1 = {x, y, 0, x + 1, y + 1, 1};
            Readback r;
            return read_back(tex, &b1, r) && colour_at(r, 0, 0, c);
        };
        float fc[4] = {}, dc[4] = {};
        const bool haveF = centre(t.Get(), fc);
        bool haveD = false;
        if (acc_output_eye_size())
            haveD = centre(twin_texture(static_cast<ID3D11Resource*>(periphery_dlaa_last_eval().output)), dc);
        D3D11_RENDER_TARGET_VIEW_DESC rd{};
        twin->GetDesc(&rd);
        simqvfr::logf("acc api focus: tone check frame %llu eye %d: the final image's centre texel %s %.3f %.3f %.3f (target %ux%u, "
                      "format %d); ACC's DLSS output twin there %s %.3f %.3f %.3f",
                      static_cast<unsigned long long>(fs.frame), e, haveF ? "" : "(unread)", fc[0], fc[1], fc[2], d.Width,
                      d.Height, static_cast<int>(rd.Format), haveD ? "" : "(unread)", dc[0], dc[1], dc[2]);
    }
    if (dumpNow)
        dump_texture(t.Get(), "focus-final-" + std::to_string(e));
    if (toneMade[0] == fs.frame && toneMade[1] == fs.frame && warmFrames == 0 && (fs.abSkip == 0 || fs.abSkip == 9))
        store_record();
}

ComPtr<ID3D11Texture2D> virtualColour;

ComPtr<ID3D11ShaderResourceView> virtualColourSrv;

bool reissue_tone(ID3D11DeviceContext* context, const hooks::DrawCall& call, int e, const D3D11_VIEWPORT& gvp,
                  ID3D11RenderTargetView* gameRtv) {
    ObserverClock clock(windowToneCpuMs);  // with the paste (and on gate frames the gates)
    simqvfr::gpu_marks::mark(context, "before our tone pass (eye)", static_cast<uint64_t>(e));
    flush_batch(4);
    if (ab_skips(3))
        return false;  // the A/B: DLAA, tone mapping and paste left out
    constexpr int kPostSrvs = 16;
    ID3D11ShaderResourceView* srvs[kPostSrvs] = {};
    context->PSGetShaderResources(0, kPostSrvs, srvs);
    struct Release {
        ID3D11ShaderResourceView** v;
        ~Release() { release_all(reinterpret_cast<ID3D11View* const*>(v), kPostSrvs); }
    } releaseSrvs{srvs};
    // The eye's upscaled colour: the first input as tall as the viewport and at least as wide.
    ComPtr<ID3D11Resource> hold;
    ID3D11Texture2D* colour = texture_of(srvs[0], hold);
    D3D11_TEXTURE2D_DESC cd{};
    if (!colour)
        return false;
    if (dumpNow)
        dump_texture(colour, "eye-dlss-" + std::to_string(e));  // the game's own upscaled colour (its DLSS output)
    colour->GetDesc(&cd);
    // As tall as the output or a few rows taller (UE rounds its upscaled colour's extent up: 1252 for a 1250 output at
    // 30% of a Pimax eye, 2026-11-23; 4168 for 4168 at native).
    if (cd.Height + 0.5f < gvp.Height || cd.Height - gvp.Height > 16.5f || cd.Width < gvp.Width || cd.SampleDesc.Count != 1)
        return false;
    const double wout = gvp.Width, hout = gvp.Height, cw = cd.Width, ch = cd.Height;
    // acc_tone_no_gap_target: a colour holding both eyes with no gap (FSR's right eye reads its pair-wide upscale,
    // 2026-12-02 accset2 capture 26888 pass 1267): the eye's share of it sizes our texture. Without this the right eye's
    // texture was twice the left's and both were made again every frame, 371 MB and 743 MB (the 8 fps under FSR).
    const bool pairSource = fixToneNoGap.load(std::memory_order_relaxed) && cw >= 2 * wout - 2.5;
    const double cwEye = pairSource ? cw / 2 : cw;
    const double fw = outW, fh = outH;
    if (config.composed && (std::fabs(outputSize[0] - gvp.Width) > 0.5f || std::fabs(outputSize[1] - gvp.Height) > 0.5f)) {
        outputSize[0] = gvp.Width;  // noted only: the focus views keep their own size (the layer composes)
        outputSize[1] = gvp.Height;
        simqvfr::logf("acc api focus: each eye's output is %gx%g (its tone mapping pass)", gvp.Width, gvp.Height);
    }
    if (std::fabs(outputSize[0] - gvp.Width) > 0.5f || std::fabs(outputSize[1] - gvp.Height) > 0.5f) {
        outputSize[0] = gvp.Width;
        outputSize[1] = gvp.Height;
        outputSizeChanged = true;  // the focus views sized and placed on this grid from the next frame on
        simqvfr::logf("acc api focus: each eye's output is %gx%g (its tone mapping pass); the focus views take that grid from the "
                      "next frame", gvp.Width, gvp.Height);
        return false;
    }
    if (config.shaders && !toneShadersDumped) {
        toneShadersDumped = true;
        dump_bound_shaders(context, L"acc-tone");
    }
    // The game's parameter buffers, before any work of ours.
    ID3D11Buffer* vs[kSlots] = {};
    ID3D11Buffer* ps[kSlots] = {};
    UINT vsFirst[kSlots] = {}, vsNum[kSlots] = {}, psFirst[kSlots] = {}, psNum[kSlots] = {};
    context1->VSGetConstantBuffers1(0, kSlots, vs, vsFirst, vsNum);
    context1->PSGetConstantBuffers1(0, kSlots, ps, psFirst, psNum);
    struct ReleaseCbs {
        ID3D11Buffer** a;
        ID3D11Buffer** b;
        ~ReleaseCbs() {
            release_buffers(a, kSlots);
            release_buffers(b, kSlots);
        }
    } releaseCbs{vs, ps};
    simqvfr::StateGuard guard(context);  // the game's state back when this returns
    // The focus view's colour: its DLAA output, or without one (no RTX, NGX refused) its scene colour as drawn.
    ID3D11Texture2D* focusIn = focus_dlaa_output(e);
    D3D11_BOX from = {0, 0, 0, static_cast<UINT>(outW), static_cast<UINT>(outH), 1};
    if (!focusIn) {
        if (!frameColourTwin)
            return false;
        focusIn = frameColourTwin.Get();
        from.left = static_cast<UINT>(out_x0(e));
        from.right = from.left + static_cast<UINT>(outW);
    }
    D3D11_TEXTURE2D_DESC fd{};
    focusIn->GetDesc(&fd);
    // The whole eye around the focus view, in focus pixels: the viewport, and our colour texture's layout.
    double sx, sy, bx, by;
    focus_to_eye_uv(e, sx, sy, bx, by);
    const double vw = fw / sx, vh = fh / sy;          // the eye's size at the focus view's density
    const double left = bx * vw, top = by * vh;        // the focus view's corner within it
    const UINT tw = static_cast<UINT>(std::lround(vw * cwEye / wout)), th = static_cast<UINT>(std::lround(vh * ch / hout));
    const UINT ox = static_cast<UINT>(std::lround(std::max(0.0, left))), oy = static_cast<UINT>(std::lround(std::max(0.0, top)));
    D3D11_TEXTURE2D_DESC have{};
    if (virtualColour)
        virtualColour->GetDesc(&have);
    if (!virtualColour || have.Width != tw || have.Height != th || have.Format != fd.Format) {
        virtualColour.Reset();
        virtualColourSrv.Reset();
        D3D11_TEXTURE2D_DESC td = fd;
        td.Width = tw;
        td.Height = th;
        td.MipLevels = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = 0;
        td.MiscFlags = 0;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = fd.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS ? DXGI_FORMAT_R16G16B16A16_FLOAT
                    : fd.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS  ? DXGI_FORMAT_R8G8B8A8_UNORM
                    : fd.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS  ? DXGI_FORMAT_B8G8R8A8_UNORM
                    : fd.Format == DXGI_FORMAT_R10G10B10A2_TYPELESS ? DXGI_FORMAT_R10G10B10A2_UNORM
                                                                  : fd.Format;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &virtualColour)) ||
            FAILED(device->CreateShaderResourceView(virtualColour.Get(), &sd, &virtualColourSrv))) {
            virtualColour.Reset();
            simqvfr::logf("acc api focus: the focus views' colour texture %ux%u (format %d) was not made: no tone mapping for them",
                          tw, th, static_cast<int>(fd.Format));
            return false;
        }
        ++totals.virtualColourMade;
        totals.virtualColourMB += tw * static_cast<double>(th) * 8 / (1 << 20);
        static unsigned virtualLogged = 0;  // (made again each frame it thrashes: the count goes to the trace's cost line)
        if (virtualLogged++ < 6)
            simqvfr::logf("acc api focus: the focus views' colour laid out like the eye's: a %ux%u texture (format %d, %.0f MB; "
                          "the eye %.1fx%.1f at the focus views' density over %.4f x %.4f of it), a focus view %dx%d placed at "
                          "%u,%u%s", tw, th, static_cast<int>(fd.Format), tw * static_cast<double>(th) * 8 / (1 << 20), vw, vh,
                          wout / cw, hout / ch, outW, outH, ox, oy, pairSource ? " (its colour holds both eyes)" : "");
    }
    if (ox + static_cast<UINT>(outW) > tw || oy + static_cast<UINT>(outH) > th)
        return false;
    context->OMSetRenderTargets(0, nullptr, nullptr);
    {
        simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context, kGpuVirtualCopy);
        simqvfr::copy_region(context, virtualColour.Get(), 0, ox, oy, 0, focusIn, 0, &from, "api_focus.cpp:8152");
    }
    // Our target: the focus pair's final image, in the game's target's format.
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    gameRtv->GetDesc(&rd);
    ComPtr<ID3D11Resource> targetHold;
    D3D11_TEXTURE2D_DESC gd{};
    texture_of(gameRtv, targetHold)->GetDesc(&gd);
    D3D11_TEXTURE2D_DESC finalDesc{};
    if (focusFinal)
        focusFinal->GetDesc(&finalDesc);
    if (!focusFinal || focusFinalFormat != gd.Format || finalDesc.Width != static_cast<UINT>(out_pair_width()) ||
        finalDesc.Height != static_cast<UINT>(outH)) {
        focusFinalSrv.Reset();
        D3D11_TEXTURE2D_DESC td = gd;
        td.Width = static_cast<UINT>(out_pair_width());
        td.Height = static_cast<UINT>(outH);
        td.MipLevels = 1;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags = 0;
        focusFinal.Reset();
        focusFinalRtv.Reset();
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        rd.Texture2D.MipSlice = 0;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &focusFinal)) ||
            FAILED(device->CreateRenderTargetView(focusFinal.Get(), &rd, &focusFinalRtv))) {
            focusFinal.Reset();
            return false;
        }
        focusFinalFormat = gd.Format;
        simqvfr::logf("acc api focus: the focus pair's final image %dx%d (format %d, the game's %ux%u pair's): the tone "
                      "mapping pass drawn again for each focus view",
                      out_pair_width(), outH, static_cast<int>(gd.Format), gd.Width, gd.Height);
    }
    // UE's DrawRectangle, by the game's own values: its UV scale and bias for our texture (whole texels: its size and
    // the focus view's place in it are rounded; the rounding goes into the bias so the colour's texels meet the pixels).
    int rewritten = 0;
    bool rectangle = false;
    const auto with_rectangle = [&](ID3D11Buffer* b) -> ID3D11Buffer* {
        if (!b)
            return nullptr;
        const auto sh = shadows.find(b);
        if (sh == shadows.end() || sh->second.floats.size() * 4 != buffer_bytes(b) || sh->second.floats.size() < 12)
            return b;
        const float* r = sh->second.floats.data();
        if (!pc::tone_rect(r, wout, hout, cw, ch, fixToneNoGap.load(std::memory_order_relaxed) ? gvp.TopLeftX : -1.0))
            return b;
        cbScratch.assign(sh->second.floats.begin(), sh->second.floats.end());
        // UV = (corner x scale + bias) / the game's texture size; ours: texel = corner x eye size + (placed - exact).
        cbScratch[4] = static_cast<float>(vw * cw / tw);
        cbScratch[5] = static_cast<float>(vh * ch / th);
        cbScratch[6] = static_cast<float>((ox - left) * cw / tw);
        cbScratch[7] = static_cast<float>((oy - top) * ch / th);
        ComPtr<ID3D11Buffer>& t = postCbs[b];
        const unsigned bytes = static_cast<unsigned>(cbScratch.size() * 4);
        D3D11_BUFFER_DESC haveCb{};
        if (t)
            t->GetDesc(&haveCb);
        if (!t || haveCb.ByteWidth != bytes) {
            t.Reset();
            const D3D11_BUFFER_DESC d = {bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
            if (FAILED(device->CreateBuffer(&d, nullptr, &t)))
                return b;
        }
        context1->UpdateSubresource(t.Get(), 0, nullptr, cbScratch.data(), 0, 0);
        rectangle = true;
        ++rewritten;
        return t.Get();
    };
    ID3D11Buffer* vsF[kSlots];
    ID3D11Buffer* psF[kSlots];
    for (int i = 0; i < kSlots; ++i) {
        vsF[i] = with_rectangle(vs[i]);
        psF[i] = with_rectangle(ps[i]);
    }
    toneRectangleNow = rectangle ? 1 : 0;
    if (static_cast<int>(rectangle) != toneRectangleLogged) {
        toneRectangleLogged = rectangle;
        simqvfr::logf("acc api focus: the tone mapping pass's DrawRectangle %s", rectangle ? "recognised" : "NOT recognised: the "
                      "pass is not drawn for the focus views");
    }
    if (focus_trace::on && !rectangle) {
        pc::Verdict v;
        v.coarse = v.explain = true;
        v.fail("DrawRectangle", [&] {
            // What the bound buffers hold: each 12+ float one's first 12 (2026-12-02: the right eye's rect "no" under FSR,
            // its values never seen)
            std::string got;
            for (int stage = 0; stage < 2; ++stage)
                for (int k = 0; k < kSlots; ++k) {
                    ID3D11Buffer* b = (stage == 0 ? vs : ps)[k];
                    const auto sh = b ? shadows.find(b) : shadows.end();
                    if (sh == shadows.end() || sh->second.floats.size() < 12 || got.size() > 600)
                        continue;
                    const float* r = sh->second.floats.data();
                    char t[220];
                    std::snprintf(t, sizeof(t), "%s%s cb%d %g %g %g %g | %g %g %g %g | %g %g %g %g", got.empty() ? "" : "; ",
                                  stage ? "PS" : "VS", k, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11]);
                    got += t;
                }
            return pc::Why{"W H 0 0 W H 0|X 0 1/W 1/H 1/CW 1/CH of the output " + pc::num(wout) + "x" + pc::num(hout) + " at x " +
                               pc::num(gvp.TopLeftX) + ", colour " + pc::num(cw) + "x" + pc::num(ch),
                           got.empty() ? "none of the bound buffers" : got};
        });
        focus_trace::near_miss("tone", v);
    }
    if (!rectangle)
        return false;
    focus_trace::final_format(static_cast<int>(rd.Format));
    const float fx = static_cast<float>(out_x0(e));
    const D3D11_VIEWPORT vp = {static_cast<float>(fx - left), static_cast<float>(-top), static_cast<float>(vw), static_cast<float>(vh),
                               gvp.MinDepth, gvp.MaxDepth};
    const D3D11_RECT sc = {static_cast<LONG>(fx), 0, static_cast<LONG>(fx + outW), static_cast<LONG>(outH)};
    ID3D11RenderTargetView* target = focusFinalRtv.Get();
    context->OMSetRenderTargets(1, &target, nullptr);
    context->RSSetViewports(1, &vp);
    context->RSSetScissorRects(1, &sc);
    {  // the game's rasterizer state with the scissor test on (the viewport is larger than the view)
        ComPtr<ID3D11RasterizerState> game;
        context->RSGetState(&game);
        D3D11_RASTERIZER_DESC rsd = {D3D11_FILL_SOLID, D3D11_CULL_NONE, FALSE, 0, 0, 0, TRUE, TRUE, FALSE, FALSE};
        if (game)
            game->GetDesc(&rsd);
        rsd.ScissorEnable = TRUE;
        ComPtr<ID3D11RasterizerState> clipped;
        if (SUCCEEDED(device->CreateRasterizerState(&rsd, &clipped)))  // the device hands back the same object for the same state
            context->RSSetState(clipped.Get());
    }
    context1->VSSetConstantBuffers1(0, kSlots, vsF, vsFirst, vsNum);
    context1->PSSetConstantBuffers1(0, kSlots, psF, psFirst, psNum);
    ID3D11ShaderResourceView* in0 = virtualColourSrv.Get();
    context->PSSetShaderResources(0, 1, &in0);
    {
        simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context, kGpuTone);
        switch (call.entry) {
            case hooks::kDrawIndexed: context->DrawIndexed(call.count, call.start, call.baseVertex); break;
            case hooks::kDraw: context->Draw(call.count, call.start); break;
            case hooks::kDrawIndexedInstanced:
                context->DrawIndexedInstanced(call.count, call.instances, call.start, call.baseVertex, call.startInstance);
                break;
            default: context->DrawInstanced(call.count, call.instances, call.start, call.startInstance); break;
        }
    }
    ++totals.toneReissued;
    totals.toneCbsRewritten += static_cast<unsigned long long>(rewritten);
    ComPtr<ID3D11Resource> gh;
    ID3D11Texture2D* eyeFinal = texture_of(gameRtv, gh);
    if (fs.gateDue && eyeFinal) {  // the game's own pass has drawn (this observer runs after it): compared before the paste
        context->OMSetRenderTargets(0, nullptr, nullptr);
        toneGate[e].eyeFinal = eyeFinal;
        toneGate[e].x = gvp.TopLeftX;
        toneGate[e].w = gvp.Width;
        toneGate[e].h = gvp.Height;
        tone_gate(e);
    }
    if (config.composed) {  // the layer composes: this eye's focus final made; with both, the frame's record
        focusSource[e] = focusFinal;
        if (dumpNow && e == 1) {
            dump_texture(focusFinal.Get(), "focus-final");
            dump_texture(eyeFinal, "eye-final");
        }
        toneMade[e] = fs.frame;
        if (toneMade[0] == fs.frame && toneMade[1] == fs.frame && warmFrames == 0 && (fs.abSkip == 0 || fs.abSkip == 9))
            store_record();
        return true;
    }
    if (config.compose && (fs.abSkip == 0 || fs.abSkip == 9) && warmFrames == 0 && paste_focus(context, e, gvp, gameRtv) && fs.gateDue && eyeFinal)
        compose_gate(e, gvp, eyeFinal);
    return true;
}

// A gate frame's focus final image against the eye's, at the same points (both after tone mapping).
void tone_gate(int e) {
    ToneGate& g = toneGate[e];
    g.pending = false;
    ComPtr<ID3D11Texture2D> eyeFinal = std::move(g.eyeFinal);
    if (!eyeFinal || !focusFinal || !eyes[e].valid)
        return;
    D3D11_TEXTURE2D_DESC od{};
    eyeFinal->GetDesc(&od);
    if (!colour_supported(od.Format))
        return;
    const double w = g.w, h = g.h;
    int x0, y0, x1, y1;
    output_texel(e, -0.5, -0.5, w, h, x0, y0, true);
    output_texel(e, outW - 0.5, outH - 0.5, w, h, x1, y1, true);
    const int ox0 = static_cast<int>(g.x);
    D3D11_BOX box{};
    box.left = static_cast<UINT>(std::clamp(ox0 + std::min(x0, x1) - 4, 0, static_cast<int>(od.Width) - 1));
    box.right = static_cast<UINT>(std::clamp(ox0 + std::max(x0, x1) + 4, static_cast<int>(box.left) + 1, static_cast<int>(od.Width)));
    box.top = static_cast<UINT>(std::clamp(std::min(y0, y1) - 4, 0, static_cast<int>(od.Height) - 1));
    box.bottom = static_cast<UINT>(std::clamp(std::max(y0, y1) + 4, static_cast<int>(box.top) + 1, static_cast<int>(od.Height)));
    box.back = 1;
    Readback focusR, eyeR;
    if (!read_back(focusFinal.Get(), nullptr, focusR) || !read_back(eyeFinal.Get(), &box, eyeR))
        return;
    ++totals.toneGates;
    const auto close = [](const float (&a)[4], const float (&b)[4]) {
        for (int c = 0; c < 3; ++c)
            if (!(std::fabs(a[c] - b[c]) <= 0.03f + 0.05f * std::max(std::fabs(a[c]), std::fabs(b[c]))))
                return false;
        return true;
    };
    constexpr int kBlock = 32;
    const int bw = (outW + kBlock - 1) / kBlock, bh = (outH + kBlock - 1) / kBlock;
    std::vector<float> blockF(static_cast<size_t>(bw) * bh * 3, 0.0f), blockE(blockF.size(), 0.0f);
    std::vector<int> blockN(static_cast<size_t>(bw) * bh, 0);
    uint64_t n = 0, agree = 0;
    double sumF = 0, sumE = 0;
    for (int y = 2; y < outH - 2; y += 4)
        for (int x = 2; x < outW - 2; x += 4) {
            int ox, oy;
            output_texel(e, x, y, w, h, ox, oy, true);
            float cf[4], ce[4];
            if (!colour_at(focusR, out_x0(e) + x, y, cf) || !colour_at(eyeR, ox0 + ox, oy, ce))
                continue;
            ++n;
            agree += close(cf, ce) ? 1 : 0;
            sumF += cf[0] + cf[1] + cf[2];
            sumE += ce[0] + ce[1] + ce[2];
            const size_t b = static_cast<size_t>(y / kBlock) * bw + x / kBlock;
            ++blockN[b];
            for (int c = 0; c < 3; ++c) {
                blockF[b * 3 + c] += cf[c];
                blockE[b * 3 + c] += ce[c];
            }
        }
    uint64_t blocks = 0, blocksAgree = 0;
    for (size_t b = 0; b < blockN.size(); ++b)
        if (blockN[b]) {
            float mf[4] = {}, me[4] = {};
            for (int c = 0; c < 3; ++c) {
                mf[c] = blockF[b * 3 + c] / blockN[b];
                me[c] = blockE[b * 3 + c] / blockN[b];
            }
            ++blocks;
            blocksAgree += close(mf, me) ? 1 : 0;
        }
    const double pointAgree = n ? static_cast<double>(agree) / n : 0, blockAgree = blocks ? static_cast<double>(blocksAgree) / blocks : 0;
    totals.lastToneBlockAgree[e] = blockAgree;
    totals.lastTonePointAgree[e] = pointAgree;
    totals.lastToneRatio[e] = sumE > 0 ? sumF / sumE : 0;
    simqvfr::logf("acc api focus: tone gate %u frame %llu eye %d: the focus view's final image against the eye's (%gx%g at "
                  "%g of %ux%u, format %d): points agree %.2f%%, 32-pixel block means %.2f%%, focus/eye brightness %.3f",
                  gatesTaken, static_cast<unsigned long long>(fs.frame), e, w, h, g.x, od.Width, od.Height,
                  static_cast<int>(od.Format), pointAgree * 100, blockAgree * 100, totals.lastToneRatio[e]);
    if (toneImages[e] < (gatesTaken >= 4 ? 3 : 1)) {
        ++toneImages[e];
        char what[80];
        std::snprintf(what, sizeof(what), "tone gate %u eye %d", gatesTaken, e);
        save_panels(L"acc-focus-tone-gate" + std::to_wstring(gatesTaken) + L"-eye" + std::to_wstring(e) + L".png", what, pointAgree,
                    [&](int x, int y, uint8_t (&px)[3][3]) {
                        int ox, oy;
                        output_texel(e, x, y, w, h, ox, oy, true);
                        float cf[4] = {}, ce[4] = {};
                        colour_at(focusR, out_x0(e) + x, y, cf);
                        colour_at(eyeR, ox0 + ox, oy, ce);
                        for (int c = 0; c < 3; ++c) {
                            px[0][c] = static_cast<uint8_t>(std::clamp(cf[c], 0.0f, 1.0f) * 255);
                            px[1][c] = static_cast<uint8_t>(std::clamp(ce[c], 0.0f, 1.0f) * 255);
                        }
                        if (close(cf, ce)) {
                            const uint8_t gr = static_cast<uint8_t>((px[1][0] + px[1][1] + px[1][2]) / 9);
                            px[2][0] = px[2][1] = px[2][2] = gr;
                        } else {
                            px[2][0] = 255, px[2][1] = 220, px[2][2] = 0;
                        }
                    });
    }
}

void light_gate_if_due(ID3D11View* output) {
    // (acccpu3: also when the depth gate ran but its read-back failed: not only after a counted one. Not after a gate
    // skipped for empty boxes (menus, loading).)
    if (fs.gateDue && (fs.depthCounted || (fs.depthDone && !fs.depthSky)) && !fs.lightDone &&
        fs.eyeDraws + fs.eyeDispatches >= 2 && past_scene(output))
        light_gate();
}

void new_frame_if_needed() {
    end_game_piece(context1.Get());
    const uint64_t f = frame.load(std::memory_order_relaxed);
    if (fs.frame == f)
        return;
    flush_batch(5);
    leave_post_phase();  // the scene's twins again
    room_pre_geometry();
    if (mvrActive)
        room_to_twins();  // (a frame that ended inside MVR's passes)
    if (!dumpNow)
        mvr_pixel_verdicts();
    mvrActive = mvrOn;
    mvrIsolate = 0;
    for (int k = 0; k < 3; ++k)
        if (mvrIsolateAt[k] != ~0ull && fs.frame == mvrIsolateAt[k]) {
            mvrIsolate = k + 1;
            mvrActive = k < 2;
            simqvfr::logf("acc api focus: MVR isolate frame %llu: %s", static_cast<unsigned long long>(fs.frame),
                          k == 0 ? "MVR's draws alone" : k == 1 ? "the redraws into the room alone" : "MVR off");
        }
    roomCleared.clear();
    roomTargets.clear();
    roomTargetsSerial = roomInputsSerial = 0;
    roomInputs.clear();
    roomInputViewSeen.clear();
    roomInputViewHeld.clear();
    std::fill(std::begin(roomInputLast), std::end(roomInputLast), nullptr);
    roomDepth.Reset();
    mvrRoomDirty = false;
    drawWasMvr = false;
    if (!dumpNow) {
        mvrDumped = false;
        mvrBaseTarget.Reset();
        mvrDepthTarget.Reset();
    }
    previousPrepass = fs.prepass;
    previousBase = fs.base;
    previousVelocity = fs.velocity;
    fs = FrameState{};
    frameGaze = latestGaze;
    if (config.gazeSweep) {  // diagnostics: a slow circle, the two eyes alike
        const double t = static_cast<double>(f) * 0.035;
        for (int e = 0; e < 2; ++e) {
            frameGaze.tan[e][0] = static_cast<float>(0.22 * std::cos(t));
            frameGaze.tan[e][1] = static_cast<float>(0.16 * std::sin(t * 1.3));
            frameGaze.valid[e] = true;
        }
        frameGaze.tracked = true;
    }
    if (config.composed && layoutWanted) {  // the adapter's sizes (launch, then live): every twin made again for them
        layoutWanted = false;
        // Compared as focus_for rounds them (the width 2 more than a multiple of 4): a request for 1557 is the 1558 in use
        // (2026-11-23: every live read made the twins again, every ~12 s).
        const int rw = std::max(16, 4 * static_cast<int>(std::lround((wantFocus[0] - 2) / 4.0)) + 2);
        const int rh = std::max(16, wantFocus[1]);
        if (rw != chosenOut[0] || rh != chosenOut[1] || wantBox[0] != config.box || wantBox[1] != config.boxY) {
            config.box = wantBox[0];
            config.boxY = wantBox[1];
            if (focusW) {
                outputSizeChanged = true;
                softRemake = true;  // within the twins' capacity when it fits (capW)
            }
            simqvfr::logf("acc api focus: the focus views asked at %dx%d, box %.0f%% x %.0f%% (from the next frames)",
                          wantFocus[0], wantFocus[1], wantBox[0] * 100, wantBox[1] * 100);
        }
    }
    {
        const uint64_t seq = periphery_dlaa_sequence();
        accDlssRunning = seq != accEvalSeen;
        // A session launched without ACC's DLSS (the room offered by the layer) in which the player turned it on: its
        // targets follow DLSS's render size now, not the room the layer offered (2026-11-26: the cut went to 0x0 and the
        // focus views vanished). The room and the cut off for the rest of the session: the focus views drawn again as
        // without a room; MVR back when ACC is launched with the setting it runs.
        if (roomNoDlss && accDlssRunning) {
            roomNoDlss = false;
            roomScale = 1;
            simqvfr::log_line("acc api focus: ACC's DLSS turned on in a session launched without it: the room and the cut "
                              "off until ACC is restarted (MVR needs the room)");
            simqvfr::games::game_notice("MVR off until ACC restarts", "ACC's DLSS changed while it ran", 8000);
            roomOffNotified = true;
        }
        if (roomLostMs > 0 && !roomOffNotified && qpc_ms() - roomLostMs > 5000) {
            roomOffNotified = true;
            simqvfr::logf("acc api focus: the room off for 5 s since it fitted (ACC's targets now %gx%g): MVR off until ACC "
                          "restarts (its render size is asked once, at its start); the headset told", eyeBuffer[0], eyeBuffer[1]);
            simqvfr::games::game_notice("MVR off until ACC restarts", "ACC's render size changed (DLSS or its mode)", 8000);
        }
        accEvalSeen = seq;
        accEyeSeen[0] = periphery_dlaa_eye_sequence(0);
        accEyeSeen[1] = periphery_dlaa_eye_sequence(1);
        focusPreset = wantPreset;  // (the observers hold `mutex`)
        if (wantScale != lastAskedScale) {
            lastAskedScale = wantScale;
            askedScaleFrames = 0;
        } else if (++askedScaleFrames == kScaleSettleFrames || !focusW) {
            settledScale = wantScale;
        }
    }
    {  // R2's cut: the live periphery's share of the eyes, from the next frame
        // At least half the eyes' size: ACC's DLSS feature (made in Quality mode, periphery_dlaa.cpp) takes render
        // sizes from 50% to 100% of its output (NGX refused 778x625 of a DLAA feature's 1028-1038, 2026-11-24 16:27).
        const double s = std::clamp(wantCut, kMinCut, 1.0);
        int w = 0, h = 0;
        // (with the room: the base is the eye's output, its View's size / the room; the cut always runs)
        if ((s < 0.999 || roomScale > 1.001) && eyes[0].eyeSize[0] > 16) {
            const int ew = static_cast<int>(eyes[0].eyeSize[0] / roomScale + 0.5),
                      eh = static_cast<int>(eyes[0].eyeSize[1] / roomScale + 0.5);
            const PeripheryDlaaEval ev = periphery_dlaa_last_eval();
            const int bw = roomScale > 1.001 && ev.eyeOutput[0] ? static_cast<int>(ev.eyeOutput[0]) : ew,
                      bh = roomScale > 1.001 && ev.eyeOutput[1] ? static_cast<int>(ev.eyeOutput[1]) : eh;
            w = s < 0.999 ? 4 * static_cast<int>(std::lround((bw * s - 2) / 4.0)) + 2 : bw;
            while (2 * w < bw)
                w += 4;
            h = s < 0.999 ? std::max(static_cast<int>(std::lround(bh * s)), (bh + 1) / 2) : bh;
        }
        const int gap = eyes[1].valid ? std::max(0, static_cast<int>(std::lround(eyes[1].eyeRectMin[0] - eyes[0].eyeSize[0]))) : 2;
        if (s != cutScale || w != cutW || h != cutH || gap != cutGap) {
            cutGap = gap;
            cutScale = s;
            cutW = w;
            cutH = h;
            leave_cut();
            cutSet = PhaseSet{};
            simqvfr::logf("acc api focus: the cut: the eyes drawn at %.0f%% of their size (%dx%d in their targets' corner) "
                          "up to ACC's DLSS", s * 100, w, h);
        }
        // ACC's DLSS told where the eyes are (this frame's evaluations): only while it runs and the cut applies
        const bool on = config.composed && cutW > 16 && accDlssRunning && !cutHeldOff;
        periphery_dlaa_set_cut(on ? static_cast<unsigned>(cutW) : 0, on ? static_cast<unsigned>(cutH) : 0,
                               static_cast<unsigned>(cutW + cutGap));
    }
    if (focusW && config.composed && effective_focus_scale() != focusScale) {
        simqvfr::logf("acc api focus: the focus views' DLSS mode %d%% -> %d%% (from the next frames)", focusScale,
                      effective_focus_scale());
        outputSizeChanged = true;  // every twin made again at the new render size
    }
    if (outputSizeChanged) {
        outputSizeChanged = false;
        const bool soft = softRemake && capW > 0;
        softRemake = false;
        // Development builds: two gates a second after every new size (the log's gate lines say whether the focus views
        // still agree with the eyes there, without anyone looking for artefacts)
        if constexpr (simqvfr::kDevBuild) {
            extraGates[0] = f + 90;
            extraGates[1] = f + 180;
        }
        simqvfr::gpu_marks::arm(300);  // the frames after a new size: where the GPU stops is logged
        leave_post_phase();
        outW = outH = 0;
        clear_resample_views();  // they hold views of the old twins (up to 48)
        for (EyeFocus& ef : eyes)
            ef = EyeFocus{};
        focusW = focusH = 0;
        clear_twin_views();
        eyeLayoutViews.clear();
        if (soft) {
            ++totals.focusResizes;
            // The twins stay (focus_for's sizing keeps them when the new sizes fit their capacity, else makes them again);
            // what was worked out for the old sizes goes, the post set's too (it is swapped out here)
            otherPhase.twinViews.clear();
            otherPhase.twinViewOf.clear();
            otherPhase.eyeLayoutViews.clear();
            otherPhase.twinCbs.clear();
            otherPhase.valueMap = ValueMap{};
            valueMap = ValueMap{};
        } else {
            ++totals.focusRemakes;  // (the tests: a settled session remakes nothing)
            log_vram("before the focus views are made again");
            drop_twins();
        }
    }
    stageTargets.clear();
    tracedTextures.clear();
    frameColourTwin.Reset();
    frameVelocityTwin.Reset();
    frameScene.Reset();
    gameVectors.Reset();
    fs.frame = f;
    dumpNow = dumpArmed;
    dumpArmed = false;
    if (dumpNow)
        dumpFrame = f;
    if (dumpNow && mvrOn)
        for (int k = 0; k < 3; ++k)
            mvrIsolateAt[k] = f + 6 + 4 * static_cast<uint64_t>(k);
    if (dumpNow)
        simqvfr::logf("acc api focus: dump: frame %llu (Ctrl+Alt+D)", static_cast<unsigned long long>(f));
    if (config.abFrames && f < 1200)
        fs.abGroup = -1;  // the menus and the garage before it: in no group
    if (config.abFrames && f >= 1200) {
        const uint64_t w = (f - 1200) / config.abFrames;
        fs.abWindow = static_cast<int64_t>(w);
        static const int kParts2[3] = {5, 6, 4}, kParts3[4] = {6, 7, 8, 4}, kParts4[2] = {9, 4};
        fs.abSkip = w % 2 == 0          ? 0
                    : config.abParts == 1 ? static_cast<int>((w / 2) % 4) + 1
                    : config.abParts == 2 ? kParts2[(w / 2) % 3]
                    : config.abParts == 3 ? kParts3[(w / 2) % 4]
                    : config.abParts == 4 ? kParts4[(w / 2) % 2]
                                          : 4;
        fs.abGroup = (f - 1200) % config.abFrames < 30 ? -1 : fs.abSkip;  // settling after a switch
    }
    if (focusAllOff)
        fs.abSkip = 4;  // (development)
    else if (abForce)
        fs.abSkip = abForce;  // Ctrl+Alt+8 / 9 / 0 (development)
    fs.abOff = fs.abSkip == 4;
    const bool shown = fs.abSkip == 0 || fs.abSkip == 9;  // the focus views drawn and pasted
    if (warmFrames > 0)
        --warmFrames;
    if (abWasOff && shown) {
        abResetDlaa = true;  // back on: the focus views' DLAA history is frames old (or made from parts left out)
        warmFrames = kWarmFrames;
    }
    abWasOff = !shown;
    if (gateStartMs >= 0 && gateFrameAt + 1 == f) {  // the gate frame just ended: its time (frame start to frame start)
        lastGateMs = qpc_ms() - gateStartMs;
        gateStartMs = -1;
    }
    fs.gateDue = fs.abSkip == 0 && is_gate_frame(f) && gate_guard_ok(f);
    if (fs.gateDue) {
        ++trailGateCount;
        trailActive = (trailGateCount - 1) % static_cast<unsigned>(rtLightTrailEvery) == 0;
        gateStartMs = qpc_ms();
        gateFrameAt = f;
    }
    censusNow = fs.abSkip == 0 && census_frame(f);
    cutSuppressed = f == cutCensusAt[0];
    if (cutSuppressed) {
        periphery_dlaa_set_cut(0, 0, 0);  // ACC's DLSS reads the full eyes this frame
        simqvfr::logf("acc api focus: the cut's census: frame %llu at the eyes' full size, frame %llu cut (%dx%d)",
                      static_cast<unsigned long long>(f), static_cast<unsigned long long>(cutCensusAt[1]), cutW, cutH);
    }
    if (fs.gateDue || censusNow)
        fs.abGroup = -1;
    gpuTimer.frame(context1.Get(), fs.abGroup == 0, fs.abGroup);
}

std::string gpu_label(const char* fmt, ...) {
    char text[160];
    va_list a;
    va_start(a, fmt);
    std::vsnprintf(text, sizeof(text), fmt, a);
    va_end(a);
    return text;
}

ID3D11Texture2D* texture_of(ID3D11View* v, ComPtr<ID3D11Resource>& hold) {
    hold.Reset();
    if (!v)
        return nullptr;
    v->GetResource(&hold);
    ComPtr<ID3D11Texture2D> t;
    return hold && SUCCEEDED(hold.As(&t)) ? t.Get() : nullptr;
}

void release_all(ID3D11View* const* v, int n) {
    for (int i = 0; i < n; ++i)
        if (v[i])
            v[i]->Release();
}

}  // namespace api_focus_impl

}  // namespace acc
