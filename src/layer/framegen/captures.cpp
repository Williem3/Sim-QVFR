// Frame generation's glitch capture (layer/framegen/state.h): the capture's and the crops' images per slot, written
// as PNGs to the logs folder's captures, and the diagnostic ring dumped to the log (framegen_dump).
#include "layer/framegen/state.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

#include "engine/context_hooks.h"
#include "probe/d3d11_capture.h"
#include "log.h"

namespace simqvfr::layer {

namespace framegen_impl {

namespace {

// The glitch capture's array for eyes of outW x outH (a sixteenth each way), in `format`: made once (or again for a new
// size).
bool snap_ready(ID3D11Device* device, unsigned outW, unsigned outH, DXGI_FORMAT format) {
    WarpPass& w = fg.warp;
    const unsigned sw = std::max(1u, (outW + 15) / 16), sh = std::max(1u, (outH + 15) / 16);
    if (w.snaps && w.snapW == sw && w.snapH == sh && w.snapFormat == format)
        return true;
    if (w.snapFailed)
        return false;
    w.snaps.Reset();
    w.snapRtvs.clear();
    D3D11_TEXTURE2D_DESC d{};
    const unsigned slots = warp_snap_slots(outW, outH);
    d.Width = 2 * sw, d.Height = sh, d.MipLevels = 1, d.ArraySize = slots * 2;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &w.snaps))) {
        w.snapFailed = true;
        logf("framegen: the glitch capture's images (%ux%u x %u) couldn't be made: numbers only", d.Width, d.Height,
             d.ArraySize);
        return false;
    }
    w.snapRtvs.resize(d.ArraySize);
    w.snapW = sw, w.snapH = sh, w.snapFormat = format, w.snapSlots = slots;
    w.snapSeq.assign(slots, UINT64_MAX);
    logf("framegen: the glitch capture: %u slots' generated eyes and frame N's at %ux%u each (a sixteenth of %ux%u), "
         "%.0f MB", slots, sw, sh, outW, outH, static_cast<double>(d.Width) * d.Height * d.ArraySize * 4 / (1024.0 * 1024.0));
    return true;
}

// copy_ps of `part` (u0, v0, du, dv) of an eye (w x h at (x, y) in `texture`) into slice `slice`'s eye `e`.
void snap_draw(ID3D11Device* device, ID3D11DeviceContext* context, WarpConstants c, ID3D11ShaderResourceView* srv,
               unsigned textureW, unsigned textureH, float x, float y, float w, float h, const float (&part)[4],
               unsigned slice, int e) {
    WarpPass& p = fg.warp;
    if (!p.snapRtvs[slice]) {
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = p.snapFormat;
        rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
        rv.Texture2DArray.FirstArraySlice = slice;
        rv.Texture2DArray.ArraySize = 1;
        if (FAILED(device->CreateRenderTargetView(p.snaps.Get(), &rv, &p.snapRtvs[slice])))
            return;
    }
    c.src[0] = x, c.src[1] = y, c.src[2] = static_cast<float>(textureW), c.src[3] = static_cast<float>(textureH);
    c.size[0] = w, c.size[1] = h;
    c.dst[0] = static_cast<float>(e * static_cast<int>(p.snapW)), c.dst[1] = 0;
    c.dsz[0] = static_cast<float>(p.snapW), c.dsz[1] = static_cast<float>(p.snapH);
    std::memcpy(c.snap, part, sizeof(c.snap));
    context->UpdateSubresource(p.constants.Get(), 0, nullptr, &c, 0, 0);
    const D3D11_VIEWPORT vp{c.dst[0], 0, c.dsz[0], c.dsz[1], 0, 1};
    context->RSSetViewports(1, &vp);
    context->OMSetRenderTargets(1, p.snapRtvs[slice].GetAddressOf(), nullptr);
    context->PSSetShaderResources(0, 1, &srv);
    context->PSSetShader(p.copyPs.Get(), nullptr, 0);
    context->Draw(3, 0);
    ID3D11ShaderResourceView* none = nullptr;
    context->PSSetShaderResources(0, 1, &none);
    context->OMSetRenderTargets(0, nullptr, nullptr);
}

// The glitch capture's full-resolution crops (kWarpCrop*), in `format`: made once (or again for a new format).
bool crop_ready(ID3D11Device* device, DXGI_FORMAT format) {
    WarpPass& w = fg.warp;
    if (w.crops && w.cropFormat == format)
        return true;
    if (w.cropFailed)
        return false;
    w.crops.Reset();
    w.cropRtvs.clear();
    D3D11_TEXTURE2D_DESC d{};
    d.Width = 2 * kWarpCropW, d.Height = kWarpCropH, d.MipLevels = 1, d.ArraySize = kWarpCropSlots * 2;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &w.crops))) {
        w.cropFailed = true;
        logf("framegen: the glitch capture's full-resolution crops (%ux%u x %u) couldn't be made: the small images only",
             d.Width, d.Height, d.ArraySize);
        return false;
    }
    w.cropRtvs.resize(d.ArraySize);
    w.cropFormat = format;
    for (uint64_t& q : w.cropSeq)
        q = UINT64_MAX;
    logf("framegen: the glitch capture's full-resolution crops: %ux%u of each eye around the focus box's centre, generated "
         "and frame N, the last %u slots, %.0f MB",
         kWarpCropW, kWarpCropH, kWarpCropSlots,
         static_cast<double>(d.Width) * d.Height * d.ArraySize * 4 / (1024.0 * 1024.0));
    return true;
}

// copy_ps of `part` of an eye (w x h at (x, y) in `texture`) at 1:1 into crop slice `slice`'s eye `e`.
void crop_draw(ID3D11Device* device, ID3D11DeviceContext* context, WarpConstants c, ID3D11ShaderResourceView* srv,
               unsigned textureW, unsigned textureH, float x, float y, float w, float h, const float (&part)[4],
               unsigned slice, int e) {
    WarpPass& p = fg.warp;
    if (!p.cropRtvs[slice]) {
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = p.cropFormat;
        rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
        rv.Texture2DArray.FirstArraySlice = slice;
        rv.Texture2DArray.ArraySize = 1;
        if (FAILED(device->CreateRenderTargetView(p.crops.Get(), &rv, &p.cropRtvs[slice])))
            return;
    }
    c.src[0] = x, c.src[1] = y, c.src[2] = static_cast<float>(textureW), c.src[3] = static_cast<float>(textureH);
    c.size[0] = w, c.size[1] = h;
    // 1:1 with the eye's pixels (a smaller eye's crop fills its own part of the slice)
    const float cw = std::min(static_cast<float>(kWarpCropW), part[2] * w), ch = std::min(static_cast<float>(kWarpCropH), part[3] * h);
    c.dst[0] = static_cast<float>(e * static_cast<int>(kWarpCropW)), c.dst[1] = 0;
    c.dsz[0] = cw, c.dsz[1] = ch;
    std::memcpy(c.snap, part, sizeof(c.snap));
    context->UpdateSubresource(p.constants.Get(), 0, nullptr, &c, 0, 0);
    const D3D11_VIEWPORT vp{c.dst[0], 0, cw, ch, 0, 1};
    context->RSSetViewports(1, &vp);
    context->OMSetRenderTargets(1, p.cropRtvs[slice].GetAddressOf(), nullptr);
    context->PSSetShaderResources(0, 1, &srv);
    context->PSSetShader(p.copyPs.Get(), nullptr, 0);
    context->Draw(3, 0);
    ID3D11ShaderResourceView* none = nullptr;
    context->PSSetShaderResources(0, 1, &none);
    context->OMSetRenderTargets(0, nullptr, nullptr);
}

// The full-resolution crops' centre in eye `s` (uv): the focus box's centre (its tangents in the eye: its turn against the
// eye is small), else the eye's centre.
void crop_centre(const KeptFrame::Source& s, float& cx, float& cy) {
    const WarpGeometry& g = s.geometry;
    cx = 0.5f, cy = 0.5f;
    if (s.focusMotion && s.focusTan[1] > s.focusTan[0] && g.outTan[1] > g.outTan[0] && g.outTan[2] > g.outTan[3]) {
        cx = (0.5f * (s.focusTan[0] + s.focusTan[1]) - g.outTan[0]) / (g.outTan[1] - g.outTan[0]);
        cy = (g.outTan[2] - 0.5f * (s.focusTan[2] + s.focusTan[3])) / (g.outTan[2] - g.outTan[3]);
    }
}

// The crops' diagnostic images (kWarpDiagImages per crop slot, RGBA8, half the crop each way): made once.
bool diag_ready(ID3D11Device* device) {
    WarpPass& w = fg.warp;
    if (w.diags)
        return true;
    if (w.diagFailed)
        return false;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = kWarpCropW, d.Height = kWarpCropH / 2, d.MipLevels = 1, d.ArraySize = kWarpCropSlots * kWarpDiagImages;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &w.diags))) {
        w.diagFailed = true;
        logf("framegen: the glitch capture's diagnostic images (%ux%u x %u) couldn't be made: the crops without them",
             d.Width, d.Height, d.ArraySize);
        return false;
    }
    w.diagRtvs.resize(d.ArraySize);
    for (uint64_t& q : w.diagSeq)
        q = UINT64_MAX;
    logf("framegen: the glitch capture's diagnostic images: per crop the game's vectors, head_vector, the push and the path "
         "map, %ux%u per eye (half the crop each way, the same part of the eye), both eyes side by side, %.0f MB",
         kWarpCropW / 2, kWarpCropH / 2, static_cast<double>(d.Width) * d.Height * d.ArraySize * 4 / (1024.0 * 1024.0));
    return true;
}

}  // namespace

// The crops' diagnostic images for eye `s` of this slot, over the same part of the eye as its frame N crop: `c` the
// warp's constants (the outer view's head), `focusC` the focus view's (null: no focus view), `in` the warp's inputs.
void diag_slot(ID3D11Device* device, ID3D11DeviceContext* context, const KeptFrame::Source& s, const WarpConstants& c,
               const WarpConstants* focusC, ID3D11ShaderResourceView* const (&in)[13]) {
    WarpPass& w = fg.warp;
    if (!diag_ready(device))
        return;
    const WarpGeometry& g = s.geometry;
    float cx, cy, part[4];
    crop_centre(s, cx, cy);
    warp_crop_part(cx, cy, g.outW, g.outH, part);
    const unsigned cs = static_cast<unsigned>(fg.ringCount % kWarpCropSlots);
    const int e = static_cast<int>(s.view & 1);
    const float vx = static_cast<float>(e * static_cast<int>(kWarpCropW / 2));
    const float vw = std::min(static_cast<float>(kWarpCropW), part[2] * g.outW) / 2;
    const float vh = std::min(static_cast<float>(kWarpCropH), part[3] * g.outH) / 2;
    ID3D11ShaderResourceView* srvs[15] = {};
    for (int i = 0; i < 13; ++i)
        srvs[i] = in[i];
    srvs[13] = s.motion.Get();
    srvs[14] = focusC ? s.focusMotion.Get() : nullptr;
    context->PSSetShaderResources(0, 15, srvs);
    const D3D11_VIEWPORT vp{vx, 0, vw, vh, 0, 1};
    context->RSSetViewports(1, &vp);
    const auto pass = [&](WarpConstants k, unsigned image, float view) {
        // the viewport's pixels onto the crop's output pixels, two each way: q = (pos - dst) * size / dsz
        k.dst[0] = vx - part[0] * g.outW / 2;
        k.dst[1] = -part[1] * g.outH / 2;
        k.dsz[0] = g.outW / 2, k.dsz[1] = g.outH / 2;
        k.react2[0] = 0;  // no tint
        k.misc[2] = image == 3 ? 3.0f : 0.0f;  // the path map: warp_ps's debug 3
        k.diag[0] = static_cast<float>(image), k.diag[1] = view;
        if (k.hmVar[2] <= 0)  // framegen_head_removal 0: head_vector shown as made (nothing subtracted)
            k.hmVar[0] = k.hmVar[1] = 1;
        context->UpdateSubresource(w.constants.Get(), 0, nullptr, &k, 0, 0);
        context->PSSetShader(image == 3 ? w.ps.Get() : w.diagPs.Get(), nullptr, 0);
        context->Draw(3, 0);
    };
    for (unsigned image = 0; image < kWarpDiagImages; ++image) {
        const unsigned slice = cs * kWarpDiagImages + image;
        if (!w.diagRtvs[slice]) {
            D3D11_RENDER_TARGET_VIEW_DESC rv{};
            rv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
            rv.Texture2DArray.FirstArraySlice = slice;
            rv.Texture2DArray.ArraySize = 1;
            if (FAILED(device->CreateRenderTargetView(w.diags.Get(), &rv, &w.diagRtvs[slice])))
                continue;
        }
        context->OMSetRenderTargets(1, w.diagRtvs[slice].GetAddressOf(), nullptr);  // (no UAV: the path map counts nothing)
        pass(c, image, 0);
        if (focusC && image < 2)  // the focus view's own vectors and head_vector over its box
            pass(*focusC, image, 1);
    }
    ID3D11ShaderResourceView* none[15] = {};
    context->PSSetShaderResources(0, 15, none);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    w.diagSeq[cs] = fg.ringCount;
}

namespace {

// A diagnostic image slice as a PNG in the logs folder's captures.
bool diag_write(ID3D11Device* device, ID3D11DeviceContext* context, unsigned slice, const std::wstring& name) {
    WarpPass& w = fg.warp;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = kWarpCropW, d.Height = kWarpCropH / 2, d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> one;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &one)))
        return false;
    context->CopySubresourceRegion(one.Get(), 0, 0, 0, 0, w.diags.Get(), slice, nullptr);
    std::vector<uint8_t> bgra;
    unsigned width = 0, height = 0;
    if (!simqvfr::d3d11_read_bgra8(one.Get(), bgra, width, height))
        return false;
    const std::filesystem::path dir = std::filesystem::path(log_directory()) / L"captures";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return simqvfr::write_png_bgra((dir / name).wstring(), bgra, width, height);
}

}  // namespace

// The glitch capture for eye `s` of this slot: its generated eye (in `target` at (x, y)) and frame N's, into this slot's
// two slices.
void snap_slot(ID3D11Device* device, ID3D11DeviceContext* context, const KeptFrame::Source& s, const WarpConstants& c,
               ID3D11ShaderResourceView* frameN, ID3D11Texture2D* target, int64_t format, int32_t x, int32_t y) {
    const WarpGeometry& g = s.geometry;
    if (!snap_ready(device, static_cast<unsigned>(g.outW), static_cast<unsigned>(g.outH), static_cast<DXGI_FORMAT>(format)))
        return;
    const Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> generated = cached_srv(device, target, format);
    if (!generated)
        return;
    D3D11_TEXTURE2D_DESC td, nd;
    target->GetDesc(&td);
    s.image->GetDesc(&nd);
    const float whole[4] = {0, 0, 1, 1};
    const unsigned base = static_cast<unsigned>(fg.ringCount % fg.warp.snapSlots) * 2;
    const int e = static_cast<int>(s.view & 1);
    snap_draw(device, context, c, generated.Get(), td.Width, td.Height, static_cast<float>(x), static_cast<float>(y),
              static_cast<float>(s.dstW), static_cast<float>(s.dstH), whole, base + 0, e);
    snap_draw(device, context, c, frameN, nd.Width, nd.Height, static_cast<float>(s.original.imageRect.offset.x),
              static_cast<float>(s.original.imageRect.offset.y), g.outW, g.outH, whole, base + 1, e);
    fg.warp.snapSeq[base / 2] = fg.ringCount;
    if (!crop_ready(device, static_cast<DXGI_FORMAT>(format)))
        return;
    float cx, cy;
    crop_centre(s, cx, cy);
    const unsigned cs = static_cast<unsigned>(fg.ringCount % kWarpCropSlots);
    float part[4];
    warp_crop_part(cx, cy, static_cast<float>(s.dstW), static_cast<float>(s.dstH), part);
    crop_draw(device, context, c, generated.Get(), td.Width, td.Height, static_cast<float>(x), static_cast<float>(y),
              static_cast<float>(s.dstW), static_cast<float>(s.dstH), part, cs * 2 + 0, e);
    warp_crop_part(cx, cy, g.outW, g.outH, part);
    crop_draw(device, context, c, frameN, nd.Width, nd.Height, static_cast<float>(s.original.imageRect.offset.x),
              static_cast<float>(s.original.imageRect.offset.y), g.outW, g.outH, part, cs * 2 + 1, e);
    fg.warp.cropSeq[cs] = fg.ringCount;
    std::memcpy(fg.warp.cropPart[cs][e], part, sizeof(part));
}

namespace {

// The glitch capture's slice as a PNG in the logs folder's captures.
bool snap_write(ID3D11Device* device, ID3D11DeviceContext* context, unsigned slice, const std::wstring& name) {
    WarpPass& w = fg.warp;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = 2 * w.snapW, d.Height = w.snapH, d.MipLevels = d.ArraySize = 1;
    d.Format = w.snapFormat;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> one;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &one)))
        return false;
    context->CopySubresourceRegion(one.Get(), 0, 0, 0, 0, w.snaps.Get(), slice, nullptr);
    std::vector<uint8_t> bgra;
    unsigned width = 0, height = 0;
    if (!simqvfr::d3d11_read_bgra8(one.Get(), bgra, width, height))
        return false;
    const std::filesystem::path dir = std::filesystem::path(log_directory()) / L"captures";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return simqvfr::write_png_bgra((dir / name).wstring(), bgra, width, height);
}

// A full-resolution crop slice as a PNG in the logs folder's captures.
bool crop_write(ID3D11Device* device, ID3D11DeviceContext* context, unsigned slice, const std::wstring& name) {
    WarpPass& w = fg.warp;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = 2 * kWarpCropW, d.Height = kWarpCropH, d.MipLevels = d.ArraySize = 1;
    d.Format = w.cropFormat;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> one;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &one)))
        return false;
    context->CopySubresourceRegion(one.Get(), 0, 0, 0, 0, w.crops.Get(), slice, nullptr);
    std::vector<uint8_t> bgra;
    unsigned width = 0, height = 0;
    if (!simqvfr::d3d11_read_bgra8(one.Get(), bgra, width, height))
        return false;
    const std::filesystem::path dir = std::filesystem::path(log_directory()) / L"captures";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return simqvfr::write_png_bgra((dir / name).wstring(), bgra, width, height);
}

}  // namespace

}  // namespace framegen_impl

// The entry points (layer/layer.h) were outside the single file's anonymous namespace and used its parts as before.
using namespace framegen_impl;

bool framegen_dump(bool sweepCapture) {
    if (!experiment.framegen)
        return false;
    const Fg12Own own(kFg12OwnDump);  // (D3D11On12: the multi-view service passes its D3D12 work through)
    std::lock_guard guard(fg.mutex);
    fg.dumpPressNs = fg_qpc_ns();  // (the stall line names a dump in its interval)
    // framegen_sweep: the files tagged with the step (sweepK; a press's sweepK-key; sweepdone once it's over)
    wchar_t sweepTag[24] = {};
    if (fg.sweep.on && fg.sweep.step >= 1) {
        if (fg.sweep.step > fg.sweep.steps)
            std::swprintf(sweepTag, 24, L"-sweepdone%s", sweepCapture ? L"" : L"-key");
        else
            std::swprintf(sweepTag, 24, L"-sweep%d%s", fg.sweep.step, sweepCapture ? L"" : L"-key");
    }
    const int n = static_cast<int>(std::min<uint64_t>(fg.ringCount, Framegen::kRing));
    logf("framegen: %s: the last %d slots between, oldest first (fraction from %s)%s%ls",
         sweepCapture ? "the sweep's automatic capture" : "the frame capture hotkey", n,
         warpSettings.gameFraction ? "the game's frame starts" : "the display times", sweepTag[0] ? "; files tagged " : "",
         sweepTag[0] ? sweepTag + 1 : L"");
    const uint64_t first = fg.ringCount - static_cast<uint64_t>(n);
    for (uint64_t q = first; q < fg.ringCount; ++q)
        log_slot("ring", fg.ring[q % Framegen::kRing]);
    {
        int skippedAfter = 0, late = 0;
        for (uint64_t q = first; q < fg.ringCount; ++q) {
            const Framegen::SlotRecord& r = fg.ring[q % Framegen::kRing];
            skippedAfter += !r.missed && r.nextPeriods > 1.5 ? 1 : 0;
            late += !r.missed && r.afterWakeMs > 10.0 ? 1 : 0;
        }
        logf("framegen: the ring's end (the hotkey pressed): %d slots with a refresh skipped right after them, %d "
             "submitted over 10 ms after their wake-up", skippedAfter, late);
    }
    // The slot that changed frame N's image most (of those read, within the images' window), and its neighbours' images.
    WarpPass& w = fg.warp;
    if (!warpSettings.capture || !w.snaps || !w.snapSlots) {
        logf("framegen: the glitch capture: no images (%s)", !warpSettings.capture ? "framegen_capture=0: the numbers only"
                                                           : "its images never made: no slot generated yet, or no memory");
        return true;
    }
    const int64_t dumpStart = fg_qpc_ns();
    const uint64_t imagesFrom = fg.ringCount > w.snapSlots ? fg.ringCount - w.snapSlots : 0;
    // Only the slots since the last press (its own stall on the game's thread made a long frame that was every later
    // press's worst: a test run's presses 21:31:24-28 wrote the same slot's images). The ring stopped if none came since.
    // (the two slots after it: the long frame the stall made and the one after it)
    const uint64_t since = w.dumpAtNs ? w.dumpRingCount + 2 : 0;
    if (w.dumpAtNs)
        logf("framegen: the glitch capture: %llu slots generated since the last press %.1f s ago (the ring %s); the "
             "images from the slots after it only (that press's own stall on the game's thread left out)",
             static_cast<unsigned long long>(fg.ringCount - std::min(fg.ringCount, w.dumpRingCount)),
             static_cast<double>(dumpStart - w.dumpAtNs) / 1e9,
             fg.ringCount > w.dumpRingCount ? "moving" : "STOPPED: no slot generated since (the game paused, or no fresh vectors)");
    uint64_t worst = UINT64_MAX;
    double worstShare = -1;
    for (uint64_t q = std::max({first, imagesFrom, since}); q < fg.ringCount; ++q) {
        const Framegen::SlotRecord& r = fg.ring[q % Framegen::kRing];
        if (r.missed || r.sampled <= 0)
            continue;
        const double share = static_cast<double>(r.changedOuter + r.changedFocus) / static_cast<double>(r.sampled);
        if (share > worstShare) {
            worstShare = share;
            worst = q;
        }
    }
    ID3D11Device* device = session_device();
    w.dumpRingCount = fg.ringCount;
    w.dumpAtNs = dumpStart;
    if (worst == UINT64_MAX || !device) {
        log_line("framegen: the glitch capture: no slot with its numbers read in the images' window (since the last press)");
        return true;
    }
    if (worst == w.dumpWorst)
        log_line("framegen: the glitch capture: the same slot as the last press (its images again)");
    w.dumpWorst = worst;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);
    const context_hooks::Bypass ours;
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t stamp[32];
    std::swprintf(stamp, 32, L"%02u%02u%02u%s", t.wHour, t.wMinute, t.wSecond, sweepTag);
    int written = 0;
    // The worst slot's generated eyes and frame N, the slots either side's generated, the next slot's frame N (N+1).
    for (int k = -2; k <= 2; ++k) {
        const int64_t q = static_cast<int64_t>(worst) + k;
        if (q < static_cast<int64_t>(imagesFrom) || q >= static_cast<int64_t>(fg.ringCount))
            continue;
        const unsigned base = static_cast<unsigned>(q % w.snapSlots) * 2;
        const auto file = [&](const wchar_t* what) {
            wchar_t n[96];
            std::swprintf(n, 96, L"framegen-%s-slot%+d-%s.png", stamp, k, what);
            return std::wstring(n);
        };
        if (w.snapSeq.size() > base / 2 && w.snapSeq[base / 2] != static_cast<uint64_t>(q)) {
            logf("framegen: the glitch capture: slot%+d's images hold slot %llu, not %lld (not drawn for it): not written",
                 k, static_cast<unsigned long long>(w.snapSeq[base / 2]), static_cast<long long>(q));
            continue;
        }
        written += snap_write(device, context.Get(), base + 0, file(L"generated")) ? 1 : 0;
        written += snap_write(device, context.Get(), base + 1, file(L"frameN")) ? 1 : 0;
    }
    // The full-resolution crops: the slot that changed frame N most of those the crops still hold, and the newest.
    int cropsWritten = 0, diagsWritten = 0;
    std::string cropNote;
    if (w.crops) {
        uint64_t cropWorst = UINT64_MAX, newest = UINT64_MAX;
        double cropShare = -1;
        for (unsigned i = 0; i < kWarpCropSlots; ++i) {
            const uint64_t q = w.cropSeq[i];
            if (q == UINT64_MAX || q >= fg.ringCount || fg.ringCount - q > Framegen::kRing || q < since)
                continue;
            if (newest == UINT64_MAX || q > newest)
                newest = q;
            const Framegen::SlotRecord& r = fg.ring[q % Framegen::kRing];
            const double share = r.sampled > 0 ? static_cast<double>(r.changedOuter + r.changedFocus) / static_cast<double>(r.sampled) : 0;
            if (share > cropShare) {
                cropShare = share;
                cropWorst = q;
            }
        }
        for (const uint64_t q : {cropWorst, newest}) {
            if (q == UINT64_MAX || (q == newest && newest == cropWorst && cropsWritten))
                continue;
            const unsigned i = static_cast<unsigned>(q % kWarpCropSlots);
            const wchar_t* label = q == cropWorst ? L"crop-worst" : L"crop-newest";
            wchar_t names[2][96];
            std::swprintf(names[0], 96, L"framegen-%s-%s-generated.png", stamp, label);
            std::swprintf(names[1], 96, L"framegen-%s-%s-frameN.png", stamp, label);
            cropsWritten += crop_write(device, context.Get(), i * 2 + 0, names[0]) ? 1 : 0;
            cropsWritten += crop_write(device, context.Get(), i * 2 + 1, names[1]) ? 1 : 0;
            // Its diagnostic images (the same part of each eye, half the size each way), when drawn for that slot.
            if (w.diags && w.diagSeq[i] == q) {
                for (unsigned image = 0; image < kWarpDiagImages; ++image) {
                    wchar_t name[112];
                    std::swprintf(name, 112, L"framegen-%s-%s-%s.png", stamp, label, kWarpDiagNames[image]);
                    diagsWritten += diag_write(device, context.Get(), i * kWarpDiagImages + image, name) ? 1 : 0;
                }
            }
            char line[256];
            std::snprintf(line, sizeof(line), "%s%ls: %llu slots before the press, changed %.2f%%, left eye's crop at uv %.3f,%.3f, "
                          "right eye's %.3f,%.3f",
                          cropNote.empty() ? "" : "; ", label, static_cast<unsigned long long>(fg.ringCount - q),
                          100.0 * std::max(0.0, q == cropWorst ? cropShare : 0.0), w.cropPart[i][0][0], w.cropPart[i][0][1],
                          w.cropPart[i][1][0], w.cropPart[i][1][1]);
            cropNote += line;
        }
    }
    log_slot("worst", fg.ring[worst % Framegen::kRing]);
    if (w.diags)
        logf("framegen: the glitch capture's diagnostic images: %d, framegen-%ls-crop-*-{vectors,head,push,path}.png, the "
             "same part of each eye as its crop at half the size each way, both eyes side by side. vectors (the game's, "
             "as made) and head (head_vector as subtracted, framegen_head_removal %d: %s; 0 shows it as made): red 0.5 + "
             "x/32, green 0.5 + y/32 in output px (x right, y down, towards N-1; +-16 px at the ends; grey-yellow 0.5,0.5 "
             "is still), blue the texel's distance (1 under 1.5 m: car-attached, 0.5 between, 0 past 20 m or the sky); "
             "the focus view's own inside its box. push (what the warp moved, the slot's fraction, head taken out): red "
             "0.5 + x/16, green 0.5 + y/16, blue its length/16. path: grey still (frame N's pixel), green gathered "
             "along its push (dark green under 0.1 px), magenta a depth edge's two layers, red the gather unsettled or "
             "surfaces apart (blended with frame N's), cyan the colour check (frame N's held), blue the glass mask held, "
             "yellow the reactive flags held, white the game's UI; mixed by their weights",
             diagsWritten, stamp, warpSettings.headRemoval, kWarpHeadRemovalNames[warpSettings.headRemoval]);
    const std::wstring dir = (std::filesystem::path(log_directory()) / L"captures").wstring();
    logf("framegen: the glitch capture's full-resolution crops (%ux%u of each eye around the focus box's centre, both eyes "
         "side by side): %d images, framegen-%ls-crop-*.png%s%s",
         kWarpCropW, kWarpCropH, cropsWritten, stamp, cropNote.empty() ? " (none: no slot in the crops since the last press)" : ": ",
         cropNote.c_str());
    logf("framegen: the glitch capture: %d images around the slot that changed frame N most (%.2f%% of counted pixels; "
         "slot+0), saved to %ls as framegen-%ls-slot*.png (-2..+2: the generated eyes and that slot's frame N, both eyes "
         "side by side, a sixteenth of their size)%s",
         written, 100.0 * worstShare, dir.c_str(), stamp, written ? "" : " (none written: see the lines above)");
    logf("framegen: the glitch capture took %.0f ms on the game's thread (a stall of its own: the next press leaves the "
         "slots before it out)",
         static_cast<double>(fg_qpc_ns() - dumpStart) / 1e6);
    return true;
}

}  // namespace simqvfr::layer
