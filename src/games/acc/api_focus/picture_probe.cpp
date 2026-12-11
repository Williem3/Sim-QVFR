// ACC's API route: the picture probe and step pictures (settings resilience, phase 6).

#include "games/acc/api_focus/picture_probe.h"

#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>
#include <utility>
#include <cstdint>

#include "engine/d3d11_state_guard.h"
#include "log.h"
#include "games/acc/api_focus/atlas.h"
#include "games/acc/api_focus/focus_box.h"
#include "games/acc/api_focus/state.h"

namespace acc {

// ---- Phase 6 (accset5): the picture probe (C1) and the step pictures (C2) ---------------------------------------
// A compute pass that box-filters a rectangle of a texture into a smaller RGBA8 one (4 x 4 samples a texel), the values
// as stored (a plain view of the source: 8- or 10-bit as the eye sees them, floats clamped to 0..1). Read back:
// once a second its 64 x 64 of each of the atlas's four views (the brightness probe, without waiting: the copy read a
// frame or more later), and at a step's captures each view at 640 wide (written as PNG, waited for).
struct PictureGpu {
    ComPtr<ID3D11ComputeShader> cs;
    ComPtr<ID3D11Buffer> params;
    bool failed = false;
};

PictureGpu pictureGpu;

bool picture_gpu(ID3D11Device* dev) {
    if (pictureGpu.cs)
        return true;
    if (pictureGpu.failed)
        return false;
    static const char kCs[] = R"(
Texture2D<float4> Source : register(t0);
RWTexture2D<unorm float4> Target : register(u0);
cbuffer P : register(b0) { float4 SrcRect; uint4 DstRect; };  // source x, y, w, h (texels); target x, y, w, h
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= DstRect.z || id.y >= DstRect.w)
        return;
    float4 sum = 0;
    for (uint j = 0; j < 4; ++j)
        for (uint i = 0; i < 4; ++i) {
            float2 p = SrcRect.xy + (float2(id.xy) + (float2(i, j) + 0.5) / 4) * SrcRect.zw / float2(DstRect.zw);
            sum += Source.Load(int3(int2(p), 0));
        }
    Target[DstRect.xy + id.xy] = float4(saturate(sum.rgb / 16), 1);
}
)";
    ComPtr<ID3DBlob> code, errors;
    const D3D11_BUFFER_DESC bd = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    if (FAILED(D3DCompile(kCs, sizeof(kCs) - 1, "acc_picture", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors)) ||
        FAILED(dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &pictureGpu.cs)) ||
        FAILED(dev->CreateBuffer(&bd, nullptr, &pictureGpu.params))) {
        pictureGpu = PictureGpu{};
        pictureGpu.failed = true;
        simqvfr::log_line("acc picture: the picture probe's compute pass couldn't be made (no picture lines)");
        return false;
    }
    return true;
}

// `src`'s rectangles into `dst` (an RGBA8 UAV texture): rects[i] into (dx[i], dy[i]) (dy null: 0) at dw[i] x dh[i].
// False: not drawn.
bool picture_draw(ID3D11Device* dev, ID3D11DeviceContext* c, ID3D11Texture2D* src, const PictureRect* rects, int n,
                  ID3D11UnorderedAccessView* dst, const UINT* dx, const UINT* dy, const UINT* dw, const UINT* dh) {
    if (!picture_gpu(dev))
        return false;
    D3D11_TEXTURE2D_DESC sd{};
    src->GetDesc(&sd);
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = plain_view_of(typeless_of(sd.Format));
    if (sv.Format == DXGI_FORMAT_UNKNOWN)
        sv.Format = sd.Format;
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> srv;
    if (!(sd.BindFlags & D3D11_BIND_SHADER_RESOURCE) || sd.SampleDesc.Count != 1 ||
        FAILED(dev->CreateShaderResourceView(src, &sv, &srv)))
        return false;
    hooks::Bypass through;
    simqvfr::StateGuard guard(c);
    c->CSSetShader(pictureGpu.cs.Get(), nullptr, 0);
    ID3D11ShaderResourceView* s0 = srv.Get();
    c->CSSetShaderResources(0, 1, &s0);
    c->CSSetUnorderedAccessViews(0, 1, &dst, nullptr);
    ID3D11Buffer* cb = pictureGpu.params.Get();
    c->CSSetConstantBuffers(0, 1, &cb);
    for (int i = 0; i < n; ++i) {
        if (!rects[i].w || !rects[i].h || !dw[i] || !dh[i])
            continue;
        struct {
            float src[4];
            uint32_t dst[4];
        } prm = {{static_cast<float>(rects[i].x), static_cast<float>(rects[i].y), static_cast<float>(rects[i].w),
                  static_cast<float>(rects[i].h)},
                 {dx[i], dy ? dy[i] : 0u, dw[i], dh[i]}};
        c->UpdateSubresource(pictureGpu.params.Get(), 0, nullptr, &prm, 0, 0);
        c->Dispatch((dw[i] + 7) / 8, (dh[i] + 7) / 8, 1);
    }
    return true;
}

bool picture_target(ID3D11Device* dev, UINT w, UINT h, ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11UnorderedAccessView>& uav,
                    ComPtr<ID3D11Texture2D>& staging) {
    if (tex) {
        D3D11_TEXTURE2D_DESC d{};
        tex->GetDesc(&d);
        if (d.Width == w && d.Height == h)
            return true;
    }
    tex.Reset();
    uav.Reset();
    staging.Reset();
    D3D11_TEXTURE2D_DESC td = {w, h, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_UNORDERED_ACCESS, 0, 0};
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex)) || FAILED(dev->CreateUnorderedAccessView(tex.Get(), nullptr, &uav)))
        return false;
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &staging))) {
        tex.Reset();
        uav.Reset();
        return false;
    }
    return true;
}

struct PictureProbe {
    ComPtr<ID3D11Texture2D> tex, staging;
    ComPtr<ID3D11UnorderedAccessView> uav;
    bool pending = false;
    int lastMirror = -1;  // the last sample's frame drew the mirror View
    bool valid[settings_trace::kPictureViews] = {};
    double lastMs = -1e18;
    ComPtr<ID3D11Texture2D> pngTex, pngStaging;
    ComPtr<ID3D11UnorderedAccessView> pngUav;
} pictureProbe;

// The probe's readback as a sample (the four 64 x 64 cells side by side).
settings_trace::PictureSample picture_stats_of(const D3D11_MAPPED_SUBRESOURCE& m, const bool (&valid)[settings_trace::kPictureViews]) {
    settings_trace::PictureSample s;
    for (int v = 0; v < settings_trace::kPictureViews; ++v) {
        if (!valid[v])
            continue;
        s.valid[v] = true;
        settings_trace::picture_stats(static_cast<const uint8_t*>(m.pData) + v * kProbeCell * 4, kProbeCell, kProbeCell,
                                      m.RowPitch, false, s.luma[v], s.black[v]);
    }
    return s;
}

// The four views' rectangles in the atlas, as api_focus_atlas lays them out.
void picture_rects(int cw, int ch, const XrRect2Di (&eyeRect)[2], PictureRect (&r)[settings_trace::kPictureViews]) {
    for (int e = 0; e < 2; ++e) {
        r[e] = {static_cast<UINT>(e * cw), 0, static_cast<UINT>(eyeRect[e].extent.width), static_cast<UINT>(eyeRect[e].extent.height)};
        r[e + 2] = {static_cast<UINT>(e * cw), static_cast<UINT>(ch), static_cast<UINT>(outW), static_cast<UINT>(outH)};
    }
}

// Once a second (the trace on): the four views' 64 x 64 drawn and copied; the copy read without waiting at a later frame.
void picture_probe(ID3D11Texture2D* src, const PictureRect (&rects)[settings_trace::kPictureViews]) {
    hooks::Bypass through;  // our Map and copies are no game's: our observers (which take `mutex`, held) stay out
    PictureProbe& p = pictureProbe;
    if (p.pending) {
        D3D11_MAPPED_SUBRESOURCE m{};
        const HRESULT hr = context1->Map(p.staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
            return;
        p.pending = false;
        if (SUCCEEDED(hr)) {
            settings_trace::PictureSample sample = picture_stats_of(m, p.valid);
            sample.mirror = p.lastMirror;
            context1->Unmap(p.staging.Get(), 0);
            focus_trace::picture_sample(sample);
        }
    }
    const double now = qpc_ms();
    if (now - p.lastMs < 1000)
        return;
    // (alternately a frame with ACC's mirror View and one without, waiting up to half a second for the other kind: the
    // focus views by those frames, the mirror flicker)
    const int mirrorNow = focus_trace::mirror_this_frame() ? 1 : 0;
    if (p.lastMirror >= 0 && mirrorNow == p.lastMirror && now - p.lastMs < 1500)
        return;
    p.lastMs = now;
    p.lastMirror = mirrorNow;
    if (!picture_target(device.Get(), kProbeCell * settings_trace::kPictureViews, kProbeCell, p.tex, p.uav, p.staging))
        return;
    UINT dx[settings_trace::kPictureViews], dw[settings_trace::kPictureViews], dh[settings_trace::kPictureViews];
    for (int v = 0; v < settings_trace::kPictureViews; ++v) {
        dx[v] = v * kProbeCell;
        dw[v] = dh[v] = kProbeCell;
        p.valid[v] = rects[v].w > 0 && rects[v].h > 0;
    }
    if (!picture_draw(device.Get(), context1.Get(), src, rects, settings_trace::kPictureViews, p.uav.Get(), dx, nullptr, dw, dh))
        return;
    context1->CopyResource(p.staging.Get(), p.tex.Get());
    p.pending = true;
}

// The step pictures asked for (focus_trace::picture_wanted): the four views and, at a Mirrors step, the mirror View's
// own image, each at most 640 wide, as launchN-stepK-fixesON|OFF-VIEW.png in logs\pictures. Drawn one below the other
// into one texture and read back with one wait; the PNGs written on a thread of their own (the frame isn't held for
// them); 60 MB a launch at most (pictureBytes: their files' sizes).
std::atomic<uint64_t> pictureBytes{0};

constexpr UINT kPicturesHigh = 4096;

void step_pictures(ID3D11Texture2D* src, const PictureRect (&rects)[settings_trace::kPictureViews]) {
    std::string lead;
    bool mirror = false;
    if (!focus_trace::picture_wanted(lead, mirror))
        return;
    hooks::Bypass through;  // (as picture_probe)
    if (pictureBytes.load() >= settings_trace::kPictureBudgetBytes) {
        focus_trace::picture_line("acc picture: the launch's 60 MB of pictures reached: none for " + lead);
        return;
    }
    struct Item {
        ID3D11Texture2D* tex;
        PictureRect r;
        std::string view;
        UINT y = 0, pw = 0, ph = 0;
    };
    std::vector<Item> items;
    UINT y = 0;
    std::string missing;
    const auto add = [&](ID3D11Texture2D* t, const PictureRect& r, const char* view) {
        unsigned pw = 0, ph = 0;
        settings_trace::picture_size(r.w, r.h, pw, ph);
        if (y + ph > kPicturesHigh)
            return;
        items.push_back({t, r, view, y, pw, ph});
        y += ph;
    };
    for (int v = 0; v < settings_trace::kPictureViews; ++v)
        if (rects[v].w && rects[v].h)
            add(src, rects[v], settings_trace::kPictureFiles[v]);
    if (mirror) {
        if (ID3D11Texture2D* m = focus_trace::mirror_image()) {
            D3D11_TEXTURE2D_DESC md{};
            m->GetDesc(&md);
            add(m, PictureRect{0, 0, md.Width, md.Height}, "mirror");
        } else {
            missing = "; no mirror View's image seen (none drawn yet this launch)";
        }
    }
    PictureProbe& p = pictureProbe;
    if (items.empty() || !picture_target(device.Get(), settings_trace::kPictureWidth, kPicturesHigh, p.pngTex, p.pngUav, p.pngStaging))
        return;
    std::string notDrawn;
    for (const Item& it : items) {
        const UINT dx = 0, dy = it.y, dw = it.pw, dh = it.ph;
        if (!picture_draw(device.Get(), context1.Get(), it.tex, &it.r, 1, p.pngUav.Get(), &dx, &dy, &dw, &dh))
            notDrawn += " " + it.view;
    }
    const D3D11_BOX box = {0, 0, 0, settings_trace::kPictureWidth, y, 1};
    context1->CopySubresourceRegion(p.pngStaging.Get(), 0, 0, 0, 0, p.pngTex.Get(), 0, &box);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context1->Map(p.pngStaging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return;
    struct Png {
        std::wstring path;
        std::vector<uint8_t> bgra;
        unsigned w, h;
    };
    std::vector<Png> pngs;
    const std::filesystem::path dir = std::filesystem::path(simqvfr::log_directory()) / L"pictures";
    for (const Item& it : items) {
        Png png;
        const std::string name = lead + "-" + it.view + ".png";
        png.path = (dir / std::wstring(name.begin(), name.end())).wstring();
        png.w = it.pw;
        png.h = it.ph;
        png.bgra.resize(static_cast<size_t>(it.pw) * it.ph * 4);
        for (unsigned yy = 0; yy < it.ph; ++yy) {
            const uint8_t* row = static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(it.y + yy) * m.RowPitch;
            for (unsigned x = 0; x < it.pw; ++x) {
                uint8_t* o = &png.bgra[(static_cast<size_t>(yy) * it.pw + x) * 4];
                o[0] = row[x * 4 + 2];
                o[1] = row[x * 4 + 1];
                o[2] = row[x * 4 + 0];
                o[3] = 255;
            }
        }
        pngs.push_back(std::move(png));
    }
    context1->Unmap(p.pngStaging.Get(), 0);
    char t[240];
    std::snprintf(t, sizeof(t), "acc picture: %zu pictures %s-*.png going to logs\\pictures (the launch's pictures so far %.1f MB of 60)",
                  pngs.size(), lead.c_str(), pictureBytes.load() / 1048576.0);
    focus_trace::picture_line(std::string(t) + (notDrawn.empty() ? "" : "; not drawn:" + notDrawn) + missing);
    std::thread([dir, pngs = std::move(pngs)]() mutable {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        for (Png& png : pngs) {
            if (pictureBytes.load() >= settings_trace::kPictureBudgetBytes)
                break;
            if (!simqvfr::write_png_bgra(png.path, png.bgra, png.w, png.h))
                continue;
            const uint64_t bytes = std::filesystem::file_size(png.path, ec);
            if (!ec)
                pictureBytes += bytes;
        }
    }).detach();
}

unsigned atlasCornerLogged = 0, atlasUpscaledLogged = 0;

}  // namespace acc
