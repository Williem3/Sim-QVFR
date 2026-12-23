// The DLSS views module's depth before the transparents: the copy's command list (dlss_depth_copy_list) and its
// measurement (DlssRun::depthMeasure), taken in a pass and read at a later frame end.
#include "../dlss_views.h"
#include "state.h"

#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <vector>

#include "../../log.h"

namespace simqvfr {
namespace dlss_views_impl {

// The measurement (DlssRun::depthMeasure), every ~2 s, the eyes in turn: every 8th texel of this pass's copy (before
// its transparents) and of the depth target now (after them) into the grid, then to a staging texture read at a later
// frame end (read_depth_measure). Inside dlss_after_resolve's state guard.
void measure_depth(ID3D11DeviceContext* context, int eye, unsigned eyeW, unsigned eyeH, unsigned focusW, unsigned focusH,
                   const double terms[2]) {
    State::DepthCopy& c = d.copy;
    if (d.frame < c.nextFrame || eye != c.nextEye)
        return;
    const int k = c.taken[0].pending ? 1 : 0;
    if (c.taken[k].pending)
        return;
    const unsigned gw = (c.texW + 7) / 8, gh = (c.texH + 7) / 8;
    if (!c.grid || c.gridW != gw || c.gridH != gh) {
        c.grid.Reset();
        c.gridRtv.Reset();
        c.gridRead[0].Reset();
        c.gridRead[1].Reset();
        c.gridW = c.gridH = 0;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = gw, td.Height = gh, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_R32G32_FLOAT, td.Usage = D3D11_USAGE_STAGING, td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (!make(c.grid, gw, gh, DXGI_FORMAT_R32G32_FLOAT, D3D11_BIND_RENDER_TARGET) ||
            FAILED(d.device->CreateRenderTargetView(c.grid.Get(), nullptr, &c.gridRtv)) ||
            FAILED(d.device->CreateTexture2D(&td, nullptr, &c.gridRead[0])) ||
            FAILED(d.device->CreateTexture2D(&td, nullptr, &c.gridRead[1]))) {
            c.grid.Reset();
            c.nextFrame = ~0ull;  // not again this session
            say("the depth measurement's textures couldn't be made: not measured");
            return;
        }
        c.gridW = gw;
        c.gridH = gh;
    }
    const unsigned w = eyeW + focusW, h = (std::max)(eyeH, focusH);
    context->OMSetRenderTargets(1, c.gridRtv.GetAddressOf(), nullptr);
    ID3D11ShaderResourceView* in[2] = {c.srv.Get(), d.depthSrv.Get()};
    context->PSSetShaderResources(0, 2, in);
    draw_triangle(context, d.depthMs ? d.measureMs.Get() : d.measureSs.Get(), (w + 7) / 8, (h + 7) / 8);
    ID3D11ShaderResourceView* none[2] = {};
    context->PSSetShaderResources(0, 2, none);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    context->CopyResource(c.gridRead[k].Get(), c.grid.Get());
    State::DepthCopy::Taken& t = c.taken[k];
    t.pending = true;
    t.eye = eye;
    t.frame = d.frame;
    t.eyeW = eyeW, t.eyeH = eyeH, t.focusW = focusW, t.focusH = focusH;
    t.terms[0] = terms[0], t.terms[1] = terms[1];
    t.nearM = d.cfg.depthCopyNear;
    c.nextFrame = d.frame + 180;
    c.nextEye = 1 - eye;
}
namespace {

// One region's points (x0..x1, y0..y1 in texels) of a read measurement: what the transparents drew nearer, as a
// sentence into `out`.
void depth_measure_region(const char* name, const State::DepthCopy::Taken& t, const float* grid, unsigned pitchFloats,
                          unsigned x0, unsigned x1, unsigned y0, unsigned y1, char* out, size_t outSize) {
    std::vector<float> nearer, behind;
    unsigned points = 0, sky = 0;
    const auto metres = [&](float depth) {  // reversed depth: 0 far (the sky), larger nearer
        const double v = depth - t.terms[0];
        return v > 1e-9 ? t.terms[1] / v : 1e9;
    };
    for (unsigned y = y0 / 8; y < (y1 + 7) / 8 && y < d.copy.gridH; ++y)
        for (unsigned x = x0 / 8; x < (x1 + 7) / 8 && x < d.copy.gridW; ++x) {
            const unsigned px = x * 8 + 4, py = y * 8 + 4;
            if (px < x0 || px >= x1 || py < y0 || py >= y1)
                continue;
            const float before = grid[y * pitchFloats + x * 2], after = grid[y * pitchFloats + x * 2 + 1];
            ++points;
            if (after > before + 1e-7f + 1e-4f * before) {  // drawn nearer after the copy
                nearer.push_back(static_cast<float>(metres(after)));
                const double was = metres(before);
                sky += was >= 1e8 ? 1 : 0;
                behind.push_back(static_cast<float>((std::min)(was, 1e6)));
            }
        }
    if (!points) {
        std::snprintf(out, outSize, "%s: no points", name);
        return;
    }
    if (nearer.empty()) {
        std::snprintf(out, outSize, "%s: %u points, none drawn nearer", name, points);
        return;
    }
    const auto q = [](std::vector<float>& v, double at) {
        const size_t i = (std::min)(v.size() - 1, static_cast<size_t>(at * static_cast<double>(v.size())));
        std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(i), v.end());
        return v[i];
    };
    const size_t n = nearer.size();
    size_t beyond = 0;  // drawn nearer, but at or beyond DlssRun::depthCopyNear: left as drawn
    for (const float m : nearer)
        beyond += t.nearM > 0 && m >= t.nearM ? 1 : 0;
    const float n25 = q(nearer, 0.25), n50 = q(nearer, 0.5), n75 = q(nearer, 0.75);
    const float b25 = q(behind, 0.25), b50 = q(behind, 0.5), b75 = q(behind, 0.75);
    std::snprintf(out, outSize,
                  "%s: %.1f%% of %u points drawn nearer, at %.2f m (middle half %.2f-%.2f) where the depth before was "
                  "%.1f m (%.1f-%.1f; %.0f%% sky); %.0f%% of them %.1f m or more away (left as drawn)",
                  name, 100.0 * static_cast<double>(n) / points, points, n50, n25, n75, b50, b25, b75,
                  100.0 * sky / static_cast<double>(n), 100.0 * static_cast<double>(beyond) / static_cast<double>(n),
                  t.nearM);
}

}  // namespace

// The frame end: measurements whose copies have arrived, logged.
void read_depth_measure(ID3D11DeviceContext* context) {
    State::DepthCopy& c = d.copy;
    for (int k = 0; k < 2; ++k) {
        State::DepthCopy::Taken& t = c.taken[k];
        if (!t.pending || !c.gridRead[k] || d.frame < t.frame + 2)
            continue;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(context->Map(c.gridRead[k].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m)))
            continue;
        char eyeText[200], focusText[200] = "";
        const float* grid = static_cast<const float*>(m.pData);
        const unsigned pitch = m.RowPitch / sizeof(float);
        depth_measure_region("eye", t, grid, pitch, 0, t.eyeW, 0, t.eyeH, eyeText, sizeof(eyeText));
        if (t.focusW && t.focusH)
            depth_measure_region("; focus view", t, grid, pitch, t.eyeW, t.eyeW + t.focusW, 0, t.focusH, focusText,
                                 sizeof(focusText));
        context->Unmap(c.gridRead[k].Get(), 0);
        t.pending = false;
        say("depth before the transparents, eye %d, frame %llu (every 8th texel; the copy against the depth at the pass's "
            "end): %s%s",
            t.eye, t.frame, eyeText, focusText);
    }
}

}  // namespace dlss_views_impl

ID3D11CommandList* dlss_depth_copy_list(ID3D11DepthStencilView* depth, unsigned width, unsigned height) {
    if (!d.ready || d.off || !d.cfg.views || !depth || !width || !height)
        return nullptr;
    unsigned dw = 0, dh = 0;
    if (!depth_view(depth, dw, dh))
        return nullptr;
    State::DepthCopy& c = d.copy;
    width = (std::min)(width, dw);
    height = (std::min)(height, dh);
    if (!c.texture || c.texW != dw || c.texH != dh) {
        c.texture.Reset();
        c.rtv.Reset();
        c.srv.Reset();
        c.list.Reset();
        c.texW = c.texH = 0;
        if (!make(c.texture, dw, dh, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE) ||
            FAILED(d.device->CreateRenderTargetView(c.texture.Get(), nullptr, &c.rtv)) ||
            FAILED(d.device->CreateShaderResourceView(c.texture.Get(), nullptr, &c.srv)) ||
            (!c.deferred && FAILED(d.device->CreateDeferredContext(0, &c.deferred)))) {
            c.texture.Reset();
            c.rtv.Reset();
            c.srv.Reset();
            if (!c.refusedLogged) {
                c.refusedLogged = true;
                say("the depth's copy before the transparents couldn't be made (%ux%u): DLSS reads the depth target as it "
                    "is at the pass's end",
                    dw, dh);
            }
            return nullptr;
        }
        c.texW = dw;
        c.texH = dh;
        say("the depth's copy before the transparents made at %ux%u (the depth target's %s)", dw, dh,
            d.depthMs ? "first samples" : "texels");
    }
    if (!c.list || c.source != d.depthFor || c.w != width || c.h != height || c.ms != d.depthMs) {
        c.list.Reset();
        ID3D11DeviceContext* dc = c.deferred.Get();
        const D3D11_VIEWPORT vp{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
        dc->OMSetRenderTargets(1, c.rtv.GetAddressOf(), nullptr);
        dc->PSSetShaderResources(0, 1, d.depthSrv.GetAddressOf());
        dc->RSSetViewports(1, &vp);
        dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        dc->VSSetShader(d.vs.Get(), nullptr, 0);
        dc->PSSetShader(d.depthMs ? d.depthCopyMs.Get() : d.depthCopySs.Get(), nullptr, 0);
        dc->Draw(3, 0);
        if (FAILED(dc->FinishCommandList(FALSE, &c.list))) {
            c.list.Reset();
            return nullptr;
        }
        c.source = d.depthFor;
        c.w = width;
        c.h = height;
        c.ms = d.depthMs;
    }
    return c.list.Get();
}

}  // namespace simqvfr
