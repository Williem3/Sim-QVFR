// ACC's API route: the atlas handed to the layer, and the atlas ring (development builds).

#include "games/acc/api_focus/atlas.h"

#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <mutex>
#include <thread>
#include <vector>
#include <utility>
#include <cstdint>

#include "engine/d3d11_copy_guard.h"
#include "dev_build.h"
#include "engine/d3d11_state_guard.h"
#include "engine/gpu_marks.h"
#include "games/acc/api_focus/cut_bindings.h"
#include "games/acc/api_focus/dlaa_dump.h"
#include "games/acc/api_focus/focus_gates.h"
#include "games/acc/api_focus/picture_probe.h"

namespace acc {

namespace api_focus_impl {

DXGI_FORMAT typeless_of(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            return DXGI_FORMAT_R8G8B8A8_TYPELESS;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            return DXGI_FORMAT_B8G8R8A8_TYPELESS;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM:
            return DXGI_FORMAT_R10G10B10A2_TYPELESS;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
            return DXGI_FORMAT_R16G16B16A16_TYPELESS;
        default: return f;
    }
}

// A typeless family's UNORM (or float) view format: a format whose value is copied as it is (no sRGB conversion either
// way: the bytes' encoding is the game's). UNKNOWN for one the atlas doesn't convert.
DXGI_FORMAT plain_view_of(DXGI_FORMAT typeless) {
    switch (typeless) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

// [experiment] acc_tone_any_final_format: a focus view's final image whose format can't be copied beside the eyes' (a
// 10-bit final image, the eyes' submitted images 8-bit, or the other way) is drawn into the atlas instead, texel for
// texel through plain views (plain_view_of: the values as they are, 10 bits to 8 rounded). False: not drawn.
ComPtr<ID3D11VertexShader> atlasConvertVs;

ComPtr<ID3D11PixelShader> atlasConvertPs;

ComPtr<ID3D11Buffer> atlasConvertParams;

ComPtr<ID3D11RasterizerState> atlasConvertRaster;

ComPtr<ID3D11RenderTargetView> atlasRtv;

unsigned atlasConvertLogged = 0;

bool atlas_convert(ID3D11Texture2D* src, const D3D11_BOX& box, UINT dx, UINT dy) {
    if (!atlasConvertPs) {
        static const char kHlsl[] = R"(
cbuffer P : register(b0) { int4 Offset; };  // xy: the source box's corner, zw: the atlas's
Texture2D<float4> Source : register(t0);
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }
float4 ps(float4 pos : SV_Position) : SV_Target { return Source.Load(int3(int2(pos.xy) - Offset.zw + Offset.xy, 0)); }
)";
        ComPtr<ID3DBlob> v, f, errors;
        const D3D11_BUFFER_DESC bd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        if (FAILED(D3DCompile(kHlsl, sizeof(kHlsl) - 1, "acc_atlas_convert", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &v, &errors)) ||
            FAILED(D3DCompile(kHlsl, sizeof(kHlsl) - 1, "acc_atlas_convert", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &f, &errors)) ||
            FAILED(device->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &atlasConvertVs)) ||
            FAILED(device->CreatePixelShader(f->GetBufferPointer(), f->GetBufferSize(), nullptr, &atlasConvertPs)) ||
            FAILED(device->CreateBuffer(&bd, nullptr, &atlasConvertParams)) ||
            FAILED(device->CreateRasterizerState(&rd, &atlasConvertRaster))) {
            atlasConvertPs.Reset();
            simqvfr::log_line("acc api focus: the atlas's format conversion couldn't be made");
            return false;
        }
    }
    D3D11_TEXTURE2D_DESC sd{}, ad{};
    src->GetDesc(&sd);
    atlas->GetDesc(&ad);
    const DXGI_FORMAT in = plain_view_of(typeless_of(sd.Format)), out = plain_view_of(ad.Format);
    if (in == DXGI_FORMAT_UNKNOWN || out == DXGI_FORMAT_UNKNOWN || !(ad.BindFlags & D3D11_BIND_RENDER_TARGET))
        return false;
    if (!atlasRtv) {
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = out;
        rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(device->CreateRenderTargetView(atlas.Get(), &rv, &atlasRtv)))
            return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = in;
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> srv;
    if (FAILED(device->CreateShaderResourceView(src, &sv, &srv)))
        return false;
    const int32_t offset[4] = {static_cast<int32_t>(box.left), static_cast<int32_t>(box.top), static_cast<int32_t>(dx),
                               static_cast<int32_t>(dy)};
    hooks::Bypass through;
    simqvfr::StateGuard guard(context1.Get());
    context1->UpdateSubresource(atlasConvertParams.Get(), 0, nullptr, offset, 0, 0);
    ID3D11RenderTargetView* rtv = atlasRtv.Get();
    context1->OMSetRenderTargets(1, &rtv, nullptr);
    context1->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    context1->OMSetDepthStencilState(nullptr, 0);
    context1->IASetInputLayout(nullptr);
    context1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context1->VSSetShader(atlasConvertVs.Get(), nullptr, 0);
    context1->GSSetShader(nullptr, nullptr, 0);
    context1->HSSetShader(nullptr, nullptr, 0);
    context1->DSSetShader(nullptr, nullptr, 0);
    context1->PSSetShader(atlasConvertPs.Get(), nullptr, 0);
    ID3D11Buffer* cb = atlasConvertParams.Get();
    context1->PSSetConstantBuffers(0, 1, &cb);
    ID3D11ShaderResourceView* s0 = srv.Get();
    context1->PSSetShaderResources(0, 1, &s0);
    context1->RSSetState(atlasConvertRaster.Get());
    const D3D11_VIEWPORT vp = {static_cast<float>(dx), static_cast<float>(dy), static_cast<float>(box.right - box.left),
                               static_cast<float>(box.bottom - box.top), 0, 1};
    context1->RSSetViewports(1, &vp);
    context1->Draw(3, 0);
    if (atlasConvertLogged++ == 0)
        simqvfr::logf("acc api focus: the focus views' final image (format %d) drawn into the atlas (format %d, view %d) "
                      "texel for texel: its format can't be copied beside the eyes' (acc_tone_any_final_format)",
                      static_cast<int>(sd.Format), static_cast<int>(ad.Format), static_cast<int>(out));
    return true;
}

ID3D11Texture2D* refuse_atlas(const char* why) {
    ++atlasRefused;
    if (atlasRefusal != why)
        simqvfr::logf("acc api focus: not composed (%s): the headset shows ACC's eyes alone", why);
    atlasRefusal = why;
    return nullptr;
}

}  // namespace api_focus_impl

// ---- The atlas ring (development builds): the last 120 frames' atlases (eyes and focus views) at 1/8 size, written
// at Ctrl+Alt+D to logs\captures\acc-atlas-ring-<frame>.raw (header 'QVRA', width, height, count, then the frames
// oldest first, RGBA8 rows). The road's black pieces in the focus views come and go within frames; the press after
// seeing one keeps it (2026-11-25).
constexpr UINT kRingFrames = 120, kRingScale = 8;

ComPtr<ID3D11ComputeShader> ringCs;

ComPtr<ID3D11Buffer> ringParams;

struct Ring {
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11UnorderedAccessView> uav;
    UINT w = 0, h = 0;
    uint64_t pushed = 0;
    std::vector<uint64_t> frameOf;
};

Ring rings[4];  // 0 the atlas, 1 the focus views' shadow-mask twin, 2 the eyes' own shadow mask, 3 focus scene colour

const char* const kRingNames[4] = {"atlas", "mask-twin", "mask-eye", "focus-lit"};

void ring_push_into(Ring& r, ID3D11Texture2D* atlasTex, DXGI_FORMAT typed);

void ring_push(ID3D11Texture2D* atlasTex, DXGI_FORMAT typed) {
    ring_push_into(rings[0], atlasTex, typed);
    for (int k = 1; k < 4; ++k) {
        ID3D11Texture2D* t = k == 1 ? maskTwinNow.Get() : k == 2 ? maskGameNow.Get() : afterLights.Get();
        if (!t)
            continue;
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        ring_push_into(rings[k], t, d.Format);
    }
    maskTwinNow.Reset();
    maskGameNow.Reset();
}

void ring_push_into(Ring& r, ID3D11Texture2D* atlasTex, DXGI_FORMAT typed) {
    ComPtr<ID3D11Texture2D>& ringTex = r.tex;
    ComPtr<ID3D11UnorderedAccessView>& ringUav = r.uav;
    UINT& ringW = r.w;
    UINT& ringH = r.h;
    uint64_t& ringPushed = r.pushed;
    std::vector<uint64_t>& ringFrameOf = r.frameOf;
    if (!device || !context1)
        return;
    D3D11_TEXTURE2D_DESC ad{};
    atlasTex->GetDesc(&ad);
    const UINT w = ad.Width / kRingScale, h = ad.Height / kRingScale;
    if (!ringCs) {
        static const char kCs[] = R"(
Texture2D<float4> Source : register(t0);
RWTexture2DArray<unorm float4> Target : register(u0);
cbuffer P : register(b0) { uint4 SizeSlice; };
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= SizeSlice.x || id.y >= SizeSlice.y)
        return;
    float4 c = Source.Load(int3(id.xy * 8 + 4, 0));
    Target[uint3(id.xy, SizeSlice.z)] = saturate(c);
}
)";
        ComPtr<ID3DBlob> code, errors;
        const D3D11_BUFFER_DESC bd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(D3DCompile(kCs, sizeof(kCs) - 1, "acc_atlas_ring", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors)) ||
            FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &ringCs)) ||
            FAILED(device->CreateBuffer(&bd, nullptr, &ringParams))) {
            ringCs.Reset();
            simqvfr::log_line("acc api focus: the atlas ring: its shader couldn't be made");
            return;
        }
    }
    if (!ringTex || ringW != w || ringH != h) {
        ringTex.Reset();
        ringUav.Reset();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = kRingFrames;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &ringTex)) ||
            FAILED(device->CreateUnorderedAccessView(ringTex.Get(), nullptr, &ringUav))) {
            ringTex.Reset();
            simqvfr::log_line("acc api focus: the atlas ring: its texture couldn't be made");
            return;
        }
        ringW = w;
        ringH = h;
        ringPushed = 0;
        ringFrameOf.assign(kRingFrames, 0);
    }
    // (the swapchain images may be typeless: a view needs a type)
    switch (typed) {
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: typed = DXGI_FORMAT_B8G8R8A8_UNORM; break;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: typed = DXGI_FORMAT_R8G8B8A8_UNORM; break;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: typed = DXGI_FORMAT_R10G10B10A2_UNORM; break;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: typed = DXGI_FORMAT_R16G16B16A16_FLOAT; break;
        default: break;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = typed;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> src;
    if (const HRESULT hr = device->CreateShaderResourceView(atlasTex, &sd, &src); FAILED(hr)) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            simqvfr::logf("acc api focus: the atlas ring: no view of the atlas (format %d, hr 0x%08lx)",
                          static_cast<int>(typed), static_cast<unsigned long>(hr));
        }
        return;
    }
    const UINT slice = static_cast<UINT>(ringPushed % kRingFrames);
    ringFrameOf[slice] = fs.frame;
    const UINT params[4] = {w, h, slice, 0};
    hooks::Bypass through;
    ID3D11ComputeShader* oldCs = nullptr;
    ID3D11ClassInstance* inst[256];
    UINT nInst = 256;
    context1->CSGetShader(&oldCs, inst, &nInst);
    ID3D11ShaderResourceView* oldSrv = nullptr;
    context1->CSGetShaderResources(0, 1, &oldSrv);
    ID3D11UnorderedAccessView* oldUav = nullptr;
    context1->CSGetUnorderedAccessViews(0, 1, &oldUav);
    ID3D11Buffer* oldCb = nullptr;
    context1->CSGetConstantBuffers(0, 1, &oldCb);
    context1->UpdateSubresource(ringParams.Get(), 0, nullptr, params, 0, 0);
    context1->CSSetShader(ringCs.Get(), nullptr, 0);
    ID3D11ShaderResourceView* s0 = src.Get();
    context1->CSSetShaderResources(0, 1, &s0);
    ID3D11UnorderedAccessView* u0 = ringUav.Get();
    context1->CSSetUnorderedAccessViews(0, 1, &u0, nullptr);
    ID3D11Buffer* b0 = ringParams.Get();
    context1->CSSetConstantBuffers(0, 1, &b0);
    context1->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    context1->CSSetShader(oldCs, inst, nInst);
    context1->CSSetShaderResources(0, 1, &oldSrv);
    context1->CSSetUnorderedAccessViews(0, 1, &oldUav, nullptr);
    context1->CSSetConstantBuffers(0, 1, &oldCb);
    if (oldCs) oldCs->Release();
    for (UINT i = 0; i < nInst; ++i)
        if (inst[i]) inst[i]->Release();
    if (oldSrv) oldSrv->Release();
    if (oldUav) oldUav->Release();
    if (oldCb) oldCb->Release();
    ++ringPushed;
}

void ring_write_one(int k);

void ring_write() {
    for (int k = 0; k < 4; ++k)
        ring_write_one(k);
}

void ring_write_one(int k) {
    Ring& r = rings[k];
    ComPtr<ID3D11Texture2D>& ringTex = r.tex;
    UINT& ringW = r.w;
    UINT& ringH = r.h;
    uint64_t& ringPushed = r.pushed;
    std::vector<uint64_t>& ringFrameOf = r.frameOf;
    if (!ringTex || !ringPushed) {
        simqvfr::logf("acc api focus: the %s ring: nothing to write (%s)", kRingNames[k], ringTex ? "no frame yet" : "not made");
        return;
    }
    hooks::Bypass through;
    D3D11_TEXTURE2D_DESC td{};
    ringTex->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&td, nullptr, &staging)))
        return;
    context1->CopyResource(staging.Get(), ringTex.Get());
    const uint64_t count = std::min<uint64_t>(ringPushed, kRingFrames);
    const uint64_t newest = ringFrameOf[(ringPushed - 1) % kRingFrames];
    const std::string nm = kRingNames[k];
    const std::wstring path = std::wstring(simqvfr::log_directory()) + L"\\captures\\acc-" +
                              std::wstring(nm.begin(), nm.end()) + L"-ring-" + std::to_wstring(newest) + L".raw";
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") || !f)
        return;
    const uint32_t head[4] = {0x41525651u, ringW, ringH, static_cast<uint32_t>(count)};
    std::fwrite(head, sizeof(head), 1, f);
    for (uint64_t ringAt = ringPushed - count; ringAt < ringPushed; ++ringAt) {
        const UINT slice = static_cast<UINT>(ringAt % kRingFrames);
        const uint64_t frameOf = ringFrameOf[slice];
        std::fwrite(&frameOf, sizeof(frameOf), 1, f);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(context1->Map(staging.Get(), slice, D3D11_MAP_READ, 0, &m))) {
            for (UINT y = 0; y < ringH; ++y)
                std::fwrite(static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch, 1, ringW * 4, f);
            context1->Unmap(staging.Get(), slice);
        }
    }
    std::fclose(f);
    simqvfr::logf("acc api focus: the last %llu frames' %s images (1/%u size) in %ls",
                  static_cast<unsigned long long>(count), kRingNames[k], kRingScale, path.c_str());
}

// The cut drew this frame's eyes in their corner (as cut_now's frame-wide conditions; not its per-draw phase)
bool cut_now_for_atlas() {
    return config.composed && (cutScale < 0.999 || roomScale > 1.001) && cutW > 16 && cutH > 16 && cut_runs() &&
           !cutSuppressed && !cutHeldOff;
}

// [experiment] acc_rt_mark (Ctrl+Alt+K: "acc mark: frame N, phase X" and this atlas's picture) and acc_rt_phase_pictures
// (one atlas picture halfway through each of the A/B's first nine phases): test packages only, off by default (no
// capture unless asked). The four views at most 640 wide each, one below the other, as one PNG in logs\captures; the
// frames they cost are left out of the A/B's counts (rtSkipFrames).
bool rtMarkOn = false, rtPhasePicturesOn = false;

std::string rtPictureWanted;  // the next atlas's picture (its file name without .png), empty: none

unsigned rtPicturesTaken = 0;

struct RtPicture {
    ComPtr<ID3D11Texture2D> tex, staging;
    ComPtr<ID3D11UnorderedAccessView> uav;
} rtPicture;

// Eye e's focus box within the eye's image, 0-1 (u0, v0, u1, v1): the gaze remap backwards (eye_texel's)
void focus_box_in_eye(int e, double (&uv)[4]) {
    const EyeFocus& ef = eyes[e];
    const double nx[2] = {(-1 - ef.now.b) / ef.now.a, (1 - ef.now.b) / ef.now.a};
    const double ny[2] = {(1 - ef.now.d) / ef.now.c, (-1 - ef.now.d) / ef.now.c};
    uv[0] = std::clamp((nx[0] + 1) / 2, 0.0, 1.0);
    uv[2] = std::clamp((nx[1] + 1) / 2, 0.0, 1.0);
    uv[1] = std::clamp((1 - ny[0]) / 2, 0.0, 1.0);
    uv[3] = std::clamp((1 - ny[1]) / 2, 0.0, 1.0);
}

void rt_atlas_picture(ID3D11Texture2D* src, const PictureRect (&rects)[settings_trace::kPictureViews]) {
    const std::string name = std::move(rtPictureWanted);
    rtPictureWanted.clear();
    if (rtPicturesTaken >= static_cast<unsigned>(rtPictureCap)) {
        simqvfr::logf("acc picture: %s not taken (%d pictures this launch already: acc_rt_picture_cap)", name.c_str(),
                      rtPictureCap);
        return;
    }
    hooks::Bypass through;
    rtSkipFrames = 3;
    // The views: the eyes, the focus views; with acc_rt_picture_full each at its own size (no 640-wide cap), the eyes
    // side by side, and beside each focus view the eye's pixels over the same box drawn at the focus view's size (the
    // same region at the same scale: the lighting compared by eye)
    constexpr int kMax = settings_trace::kPictureViews + 2;
    PictureRect view[kMax];
    UINT dx[kMax] = {}, dy[kMax] = {}, dw[kMax] = {}, dh[kMax] = {};
    int n = settings_trace::kPictureViews;
    UINT w = settings_trace::kPictureWidth, y = 0;
    for (int v = 0; v < settings_trace::kPictureViews; ++v)
        view[v] = rects[v];
    if (rtPictureFull) {
        n = kMax;
        const UINT eyesW = rects[0].w + rects[1].w, eyesH = std::max(rects[0].h, rects[1].h);
        w = std::max(eyesW, rects[2].w + rects[2].w);
        for (int e = 0; e < 2; ++e) {
            dx[e] = e ? rects[0].w : 0;
            dy[e] = 0;
            dw[e] = rects[e].w;
            dh[e] = rects[e].h;
            dx[2 + e] = 0;
            dy[2 + e] = eyesH + e * rects[2].h;
            dw[2 + e] = rects[2 + e].w;
            dh[2 + e] = rects[2 + e].h;
            double uv[4];
            focus_box_in_eye(e, uv);
            view[4 + e] = {rects[e].x + static_cast<UINT>(uv[0] * rects[e].w), rects[e].y + static_cast<UINT>(uv[1] * rects[e].h),
                           std::max(1u, static_cast<UINT>((uv[2] - uv[0]) * rects[e].w)),
                           std::max(1u, static_cast<UINT>((uv[3] - uv[1]) * rects[e].h))};
            dx[4 + e] = rects[2 + e].w;
            dy[4 + e] = dy[2 + e];
            dw[4 + e] = rects[2 + e].w;
            dh[4 + e] = rects[2 + e].h;
        }
        y = eyesH + rects[2].h + rects[3].h;
    } else {
        for (int v = 0; v < settings_trace::kPictureViews; ++v) {
            unsigned pw = 0, ph = 0;
            if (rects[v].w && rects[v].h)
                settings_trace::picture_size(rects[v].w, rects[v].h, pw, ph);
            dx[v] = 0;
            dy[v] = y;
            dw[v] = pw;
            dh[v] = ph;
            y += ph;
        }
    }
    if (!y || !w || !picture_target(device.Get(), w, y, rtPicture.tex, rtPicture.uav, rtPicture.staging) ||
        !picture_draw(device.Get(), context1.Get(), src, view, n, rtPicture.uav.Get(), dx, dy, dw, dh)) {
        simqvfr::logf("acc picture: %s not taken (the picture pass couldn't be made)", name.c_str());
        return;
    }
    context1->CopyResource(rtPicture.staging.Get(), rtPicture.tex.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context1->Map(rtPicture.staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return;
    std::vector<uint8_t> bgra(static_cast<size_t>(w) * y * 4);
    for (UINT yy = 0; yy < y; ++yy) {
        const uint8_t* row = static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(yy) * m.RowPitch;
        for (unsigned x = 0; x < w; ++x) {
            uint8_t* o = &bgra[(static_cast<size_t>(yy) * w + x) * 4];
            o[0] = row[x * 4 + 2];
            o[1] = row[x * 4 + 1];
            o[2] = row[x * 4 + 0];
            o[3] = 255;
        }
    }
    context1->Unmap(rtPicture.staging.Get(), 0);
    ++rtPicturesTaken;
    const std::wstring path = captures_path(std::wstring(name.begin(), name.end()) + L".png");
    if (rtPictureFull)
        simqvfr::logf("acc picture: %s.png (%ux%u, full size: the eyes side by side; below, each focus view | the eye over "
                      "the same box at the focus view's size) going to logs\\captures",
                      name.c_str(), w, y);
    else
        simqvfr::logf("acc picture: %s.png (the eyes, then the focus views, each at most %u wide) going to logs\\captures",
                      name.c_str(), w);
    const UINT k = rtPictureScale > 0 && rtPictureScale < 100 ? std::max(1u, static_cast<UINT>(100 / rtPictureScale)) : 1u;
    std::thread([path, bgra = std::move(bgra), w, y, k]() mutable {
        if (k > 1) {  // acc_rt_picture_scale: a k x k box average (acccpu3c: 50 = half size)
            const UINT ow = w / k, oh = y / k;
            std::vector<uint8_t> o(static_cast<size_t>(ow) * oh * 4);
            for (UINT yy = 0; yy < oh; ++yy)
                for (UINT xx = 0; xx < ow; ++xx)
                    for (int c = 0; c < 4; ++c) {
                        unsigned sum = 0;
                        for (UINT j = 0; j < k; ++j)
                            for (UINT i = 0; i < k; ++i)
                                sum += bgra[((static_cast<size_t>(yy) * k + j) * w + xx * k + i) * 4 + c];
                        o[(static_cast<size_t>(yy) * ow + xx) * 4 + c] = static_cast<uint8_t>(sum / (k * k));
                    }
            bgra = std::move(o);
            w = ow;
            y = oh;
        }
        simqvfr::write_png_bgra(path, bgra, w, y);
    }).detach();
}

ID3D11Texture2D* api_focus_atlas(ID3D11Texture2D* const (&eyesIn)[2], const XrRect2Di (&rects)[2], float (&uv)[4][4]) {
    std::lock_guard guard(mutex);
    if (GetCurrentThreadId() == renderThread)
        sticky_flush(kStickyFrameEnd);  // (acc_rt_mvr_sticky: the layer's work never under our MVR state)
    if (GetCurrentThreadId() == renderThread)
        state_put_back(kSoFrameEnd);
    if (!config.composed || !device || !context1)
        return nullptr;
    if (!haveRecord || recordFrame != fs.frame || atlasTaken == recordFrame)
        return refuse_atlas("no focus views this frame");
    if (GetCurrentThreadId() != renderThread)
        return refuse_atlas("xrEndFrame is not on the thread ACC draws on");
    if (!eyesIn[0] || !eyesIn[1] || !focusSource[0] || !focusSource[1])
        return nullptr;
    D3D11_TEXTURE2D_DESC ed{}, fd{};
    eyesIn[0]->GetDesc(&ed);
    focusSource[0]->GetDesc(&fd);
    // (acc_tone_any_final_format: a focus image of another format family is drawn in, atlas_convert)
    const bool convert = typeless_of(ed.Format) != typeless_of(fd.Format);
    if ((convert && (!fixToneAny.load(std::memory_order_relaxed) || plain_view_of(typeless_of(ed.Format)) == DXGI_FORMAT_UNKNOWN ||
                     plain_view_of(typeless_of(fd.Format)) == DXGI_FORMAT_UNKNOWN)) ||
        ed.SampleDesc.Count != 1)
        return refuse_atlas("the eyes' and the focus views' images don't copy into one texture");
    // Without ACC's DLSS but with the room (api_focus_set_room_no_dlss): its final image holds each eye at the
    // periphery's size in its corner (the cut ran to the end), eye 1 at cutW + the gap; the rest is the room.
    XrRect2Di eyeRect[2] = {rects[0], rects[1]};
    // (acc_cut_uv_rewrite: each eye's size as handed over, the O of the cut's output ratios; the map is built again when
    // it changes)
    cutOutput[0] = static_cast<float>(rects[0].extent.width);
    cutOutput[1] = static_cast<float>(rects[0].extent.height);
    // ... unless ACC upscaled its eyes after the cut (FSR: their final image at the offered size, upscaled from the cut's
    // corner, 2026-12-02 phase 5 rig room-fsr-*): the eyes then as submitted, whole
    const bool upscaledAfterCut = std::fabs(rects[0].extent.width - eyes[0].eyeSize[0]) > 1.5f && eyes[0].eyeSize[0] > 16;
    if (roomNoDlss && upscaledAfterCut && atlasUpscaledLogged++ == 0)
        simqvfr::logf("acc api focus: the eyes taken whole from their final image (%dx%d at %d and %dx%d at %d): ACC upscaled "
                      "them after the cut (its eyes drawn at %gx%g, FSR)", rects[0].extent.width, rects[0].extent.height,
                      rects[0].offset.x, rects[1].extent.width, rects[1].extent.height, rects[1].offset.x, eyes[0].eyeSize[0],
                      eyes[0].eyeSize[1]);
    if (roomNoDlss && cut_now_for_atlas() && !upscaledAfterCut) {
        for (int e = 0; e < 2; ++e) {
            eyeRect[e].offset.x = e == 0 ? 0 : cutW + cutGap;
            eyeRect[e].offset.y = 0;
            eyeRect[e].extent.width = cutW;
            eyeRect[e].extent.height = cutH;
        }
        if (atlasCornerLogged++ == 0)
            simqvfr::logf("acc api focus: the eyes taken from their final image's corner (%dx%d, eye 1 at %d; ACC submitted "
                          "%dx%d at %d and %dx%d at %d)", cutW, cutH, cutW + cutGap, rects[0].extent.width,
                          rects[0].extent.height, rects[0].offset.x, rects[1].extent.width, rects[1].extent.height,
                          rects[1].offset.x);
    }
    int eyeW = 0, eyeH = 0;
    for (int e = 0; e < 2; ++e) {
        eyeW = std::max(eyeW, static_cast<int>(eyeRect[e].extent.width));
        eyeH = std::max(eyeH, static_cast<int>(eyeRect[e].extent.height));
    }
    const int cw = std::max(eyeW, outW), ch = std::max(eyeH, outH);
    D3D11_TEXTURE2D_DESC have{};
    if (atlas)
        atlas->GetDesc(&have);
    if (!atlas || have.Width != static_cast<UINT>(2 * cw) || have.Height != static_cast<UINT>(2 * ch) ||
        have.Format != typeless_of(ed.Format) || (convert && !(have.BindFlags & D3D11_BIND_RENDER_TARGET))) {
        atlas.Reset();
        atlasRtv.Reset();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(2 * cw);
        td.Height = static_cast<UINT>(2 * ch);
        td.MipLevels = td.ArraySize = 1;
        td.Format = typeless_of(ed.Format);
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (convert ? D3D11_BIND_RENDER_TARGET : 0u);
        if (FAILED(device->CreateTexture2D(&td, nullptr, &atlas)))
            return refuse_atlas("the atlas couldn't be made");
        cell[0] = cw;
        cell[1] = ch;
        simqvfr::logf("acc api focus: the layer composes from an atlas %ux%u (format %d): eyes %dx%d, focus views %dx%d",
                      td.Width, td.Height, static_cast<int>(td.Format), eyeW, eyeH, outW, outH);
    }
    // Each focus view's image holds it at its shown size: not on a frame where it is still at the drawn size (our DLSS
    // not run yet: the first frames, a new size). 2026-11-28: at 300% the shown 3114x2500 box was copied out of a
    // 3080x1248 drawn-size image (undefined, the device lost); no composition that frame.
    for (int e = 0; e < 2; ++e) {
        D3D11_TEXTURE2D_DESC sd{};
        focusSource[e]->GetDesc(&sd);
        if (static_cast<UINT>(out_x0(e) + outW) > sd.Width || static_cast<UINT>(outH) > sd.Height)
            return refuse_atlas("the focus views' images aren't at their shown size this frame (our DLSS not run yet)");
    }
    for (int e = 0; e < 2; ++e) {
        const XrRect2Di& r = eyeRect[e];
        const D3D11_BOX eyeBox = {static_cast<UINT>(r.offset.x), static_cast<UINT>(r.offset.y), 0,
                                  static_cast<UINT>(r.offset.x + r.extent.width), static_cast<UINT>(r.offset.y + r.extent.height), 1};
        simqvfr::copy_region(context1, atlas.Get(), 0, static_cast<UINT>(e * cw), 0, 0, eyesIn[e], 0, &eyeBox, "api_focus.cpp:12953");
        const D3D11_BOX focusBox = {static_cast<UINT>(out_x0(e)), 0, 0, static_cast<UINT>(out_x0(e) + outW),
                                    static_cast<UINT>(outH), 1};
        D3D11_TEXTURE2D_DESC sd{};
        focusSource[e]->GetDesc(&sd);
        if (typeless_of(sd.Format) == typeless_of(ed.Format))
            simqvfr::copy_region(context1, atlas.Get(), 0, static_cast<UINT>(e * cw), static_cast<UINT>(ch), 0, focusSource[e].Get(), 0,
                                 &focusBox, "api_focus.cpp:12956");
        else if (!atlas_convert(focusSource[e].Get(), focusBox, static_cast<UINT>(e * cw), static_cast<UINT>(ch)))
            return refuse_atlas("the focus views' final image couldn't be drawn into the atlas in the eyes' format");
        const float aw = 2.0f * cw, ah = 2.0f * ch;
        const float outer[4] = {e * cw / aw, 0.0f, r.extent.width / aw, r.extent.height / ah};
        const float focus[4] = {e * cw / aw, ch / ah, outW / aw, outH / ah};
        std::memcpy(uv[e], outer, sizeof(outer));
        std::memcpy(uv[e + 2], focus, sizeof(focus));
    }
    atlasTaken = recordFrame;
    if (focus_trace::on) {  // phase 6: the brightness probe each second, the step pictures when asked
        PictureRect pr[settings_trace::kPictureViews];
        picture_rects(cw, ch, eyeRect, pr);
        picture_probe(atlas.Get(), pr);
        step_pictures(atlas.Get(), pr);
    }
    if (!rtPictureWanted.empty() && !fs.gateDue) {  // acc_rt_mark / acc_rt_phase_pictures (acccpu3c: never on a gate frame)
        PictureRect pr[settings_trace::kPictureViews];
        picture_rects(cw, ch, eyeRect, pr);
        rt_atlas_picture(atlas.Get(), pr);
    }
    if constexpr (simqvfr::kDevBuild)
        ring_push(atlas.Get(), ed.Format);
    dump_texture(atlas.Get(), "atlas");
    if (atlasFrames++ == 0) {
        simqvfr::logf("acc api focus: frame %llu: the first four views handed to the layer's compositor",
                      static_cast<unsigned long long>(recordFrame));
        simqvfr::gpu_marks::arm(600);  // the first composed frames
    }
    atlasRefusal = nullptr;
    return atlas.Get();
}

}  // namespace acc
