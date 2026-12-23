// Frame generation's breadcrumbs (layer/framegen/state.h): the reactive mask's and the head removal check's frames,
// copied to staging textures and read back a few slots later without waiting.
#include "layer/framegen/state.h"

#include <algorithm>
#include <cmath>

#include "log.h"

namespace simqvfr::layer {

namespace framegen_impl {

// The reactive mask's breadcrumb: eye `e`'s first mask copied whole into a staging texture in this slot (its texture
// acquired for the slot), read back a few slots on without waiting (reactive_probe_read); once per eye a session.
void reactive_probe(ID3D11Device* device, ID3D11DeviceContext* context, int e, ID3D11ShaderResourceView* srv) {
    WarpPass::ReactiveProbe& p = fg.warp.reactiveProbe[e];
    if (!warpSettings.diag || p.done || p.pending)  // framegen_diag
        return;
    p.done = true;  // (made again only by a new session)
    Microsoft::WRL::ComPtr<ID3D11Resource> r;
    srv->GetResource(&r);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> t;
    D3D11_TEXTURE2D_DESC d{};
    if (r && SUCCEEDED(r.As(&t)))
        t->GetDesc(&d);
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    srv->GetDesc(&sv);
    D3D11_TEXTURE2D_DESC sd{};
    sd.Width = d.Width, sd.Height = d.Height, sd.MipLevels = sd.ArraySize = 1;
    sd.Format = d.Format;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (!t || d.SampleDesc.Count != 1 || FAILED(device->CreateTexture2D(&sd, nullptr, &p.staging))) {
        logf("framegen: reactive mask, eye %d: not read back (%s): its nonzero share unknown", e,
             !t ? "not a 2D texture" : d.SampleDesc.Count != 1 ? "multisampled" : "no staging texture");
        return;
    }
    context->CopySubresourceRegion(p.staging.Get(), 0, 0, 0, 0, t.Get(), 0, nullptr);
    p.format = sv.Format;
    p.w = d.Width, p.h = d.Height;
    p.pending = true;
}

// The probes' read-backs (DO_NOT_WAIT: tried each slot, given up after 300): the mask's share of nonzero texels, over
// the threshold, its largest value and mean, logged once per eye.
void reactive_probe_read(ID3D11DeviceContext* context) {
    for (int e = 0; e < 2; ++e) {
        WarpPass::ReactiveProbe& p = fg.warp.reactiveProbe[e];
        if (!p.pending)
            continue;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (context->Map(p.staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m) != S_OK) {
            if (++p.tries > 300) {
                p.pending = false;
                p.staging.Reset();
                logf("framegen: reactive mask, eye %d: its read-back never came (300 slots): its nonzero share unknown", e);
            }
            continue;
        }
        uint64_t nonzero = 0, over = 0, decoded = 0;
        uint64_t byteCount[256] = {};  // its texels' bytes (an 8-bit unorm mask's value x 255: its flags)
        double sum = 0;
        float largest = 0;
        unsigned bytes = 0;
        float v = 0;
        bool known = true;
        const int bits = reactive_bits();
        for (unsigned y = 0; y < p.h && known; ++y) {
            const auto* row = static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch;
            for (unsigned x = 0; x < p.w; ++x) {
                if (!warp_mask_texel(p.format, row + static_cast<size_t>(x) * (bytes ? bytes : 1), v, bytes)) {
                    known = false;
                    break;
                }
                ++decoded;
                nonzero += v != 0 ? 1 : 0;
                const unsigned b = static_cast<unsigned>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
                ++byteCount[b];
                over += bits == kWarpReactiveThresholdMode ? (warp_reactive_weight(v, warpSettings.reactiveThreshold) > 0 ? 1 : 0)
                                                           : static_cast<uint64_t>(warp_reactive_bit_hold(b, bits));
                sum += v;
                largest = std::max(largest, v);
            }
        }
        context->Unmap(p.staging.Get(), 0);
        p.pending = false;
        p.staging.Reset();
        const double n = decoded ? static_cast<double>(decoded) : 1.0;
        const char* which = p.reads++ ? "read back" : "first read back";
        if (!known) {
            logf("framegen: reactive mask, eye %d, %s: %ux%u, format %d not decoded here: its share unknown", e, which, p.w,
                 p.h, static_cast<int>(p.format));
            continue;
        }
        char held[96];
        if (bits == kWarpReactiveThresholdMode)
            std::snprintf(held, sizeof(held), "over the threshold %.2f", warpSettings.reactiveThreshold);
        else if (bits == 0)
            std::snprintf(held, sizeof(held), "held (framegen_reactive_bits 0: nothing held)");
        else
            std::snprintf(held, sizeof(held), "with one of the bits 0x%02x (held)", bits);
        logf("framegen: reactive mask, eye %d, %s (%d slots on): %ux%u format %d: %.2f%% of its texels nonzero, %.2f%% %s; "
             "its largest %.3f, mean %.4f; its bytes: %s%s",
             e, which, p.tries, p.w, p.h, static_cast<int>(p.format), 100.0 * static_cast<double>(nonzero) / n,
             100.0 * static_cast<double>(over) / n, held, largest, sum / n,
             warp_mask_top_bytes(byteCount, decoded, 8).c_str(),
             nonzero ? "" : " (all zero in this frame: nothing held until the game marks particles)");
        p.tries = 0;
    }
}

namespace {

// The head's turn (deg) and move (mm) between the two real frames of a WarpHead.
void head_amount(const WarpHead& h, float& turnDeg, float& moveMm) {
    const float trace = h.turn[0] + h.turn[4] + h.turn[8];
    turnDeg = static_cast<float>(std::acos(std::clamp((trace - 1.0) / 2.0, -1.0, 1.0)) * 57.29577951308232);
    moveMm = 1000.0f * std::sqrt(h.move[0] * h.move[0] + h.move[1] * h.move[1] + h.move[2] * h.move[2]);
}

}  // namespace

// The head removal check's frame for view `view` (0-1 an eye's outer view, 2-3 its focus view): when due (once a stats
// window, a frame whose head moved over 0.2 deg or 2 mm between its two real frames, so head_vector has something to
// show), its vectors and depth copied whole into staging textures (acquired for the slot), with what head_vector is made
// from; read back a few slots on (head_probe_read).
void head_probe(ID3D11Device* device, ID3D11DeviceContext* context, int view, ID3D11ShaderResourceView* vectors,
                ID3D11ShaderResourceView* depth, const WarpHead& head, const WarpHead& swapped, const float (&tan)[4],
                float vecW, float vecH, float jx, float jy, const KeptFrame::Source& s) {
    WarpPass::HeadProbe& p = fg.warp.headProbe[view];
    if (!warpSettings.diag || p.done || p.pending || !head.on || !vectors || !depth)  // framegen_diag
        return;
    float turn, move;
    head_amount(head, turn, move);
    if (turn < 0.2f && move < 2.0f) {
        ++p.still;
        return;
    }
    p.done = true;  // (again next window)
    const auto texture = [](ID3D11ShaderResourceView* v, D3D11_TEXTURE2D_DESC& d, DXGI_FORMAT& viewFormat) {
        Microsoft::WRL::ComPtr<ID3D11Resource> r;
        v->GetResource(&r);
        Microsoft::WRL::ComPtr<ID3D11Texture2D> t;
        if (r && SUCCEEDED(r.As(&t)))
            t->GetDesc(&d);
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        v->GetDesc(&sv);
        viewFormat = sv.Format;
        return t;
    };
    D3D11_TEXTURE2D_DESC vd{}, dd{};
    DXGI_FORMAT vf = DXGI_FORMAT_UNKNOWN, df = DXGI_FORMAT_UNKNOWN;
    const Microsoft::WRL::ComPtr<ID3D11Texture2D> vt = texture(vectors, vd, vf), dt = texture(depth, dd, df);
    const auto staging = [&](Microsoft::WRL::ComPtr<ID3D11Texture2D>& out, const D3D11_TEXTURE2D_DESC& d) {
        if (out) {
            D3D11_TEXTURE2D_DESC have{};
            out->GetDesc(&have);
            if (have.Width == d.Width && have.Height == d.Height && have.Format == d.Format)
                return true;
            out.Reset();
        }
        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = d.Width, sd.Height = d.Height, sd.MipLevels = sd.ArraySize = 1;
        sd.Format = d.Format;
        sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        return SUCCEEDED(device->CreateTexture2D(&sd, nullptr, &out));
    };
    if (!vt || !dt || vd.SampleDesc.Count != 1 || dd.SampleDesc.Count != 1 || vd.Width != dd.Width ||
        vd.Height != dd.Height || !staging(p.vec, vd) || !staging(p.depth, dd)) {
        logf("framegen: head removal check: view %d not read back (%s)", view,
             !vt || !dt                                                   ? "not 2D textures"
             : vd.SampleDesc.Count != 1 || dd.SampleDesc.Count != 1       ? "multisampled"
             : vd.Width != dd.Width || vd.Height != dd.Height             ? "the vectors and depth of different sizes"
                                                                          : "no staging textures");
        return;
    }
    context->CopySubresourceRegion(p.vec.Get(), 0, 0, 0, 0, vt.Get(), 0, nullptr);
    context->CopySubresourceRegion(p.depth.Get(), 0, 0, 0, 0, dt.Get(), 0, nullptr);
    p.vecFormat = vf != DXGI_FORMAT_UNKNOWN ? vf : vd.Format;
    p.depthFormat = df != DXGI_FORMAT_UNKNOWN ? df : dd.Format;
    p.w = vd.Width, p.h = vd.Height;
    p.head = head, p.swapped = swapped;
    std::memcpy(p.tan, tan, sizeof(p.tan));
    p.vecW = vecW, p.vecH = vecH, p.jx = jx, p.jy = jy;
    p.t0 = s.depthTerms[0], p.t1 = s.depthTerms[1], p.reversed = s.depthReversed;
    p.turnDeg = turn, p.moveMm = move;
    p.mode = warpSettings.headRemoval;
    p.pending = true;
    p.tries = 0;
}

// The head removal check's read-backs (DO_NOT_WAIT, tried each slot, given up after 300): per view, over a grid of its
// texels, car-attached (nearer than 1.5 m) and the world (past 20 m): the game's vector, head_vector, and the residual
// under each convention (kWarpHeadRemovalNames), medians and 90th percentiles; three lines per view.
void head_probe_read(ID3D11DeviceContext* context) {
    static const char* const shortName[kWarpHeadRemovalModes] = {"off", "as made", "y flipped", "x flipped",
                                                                 "halved", "doubled", "poses swapped"};
    for (int view = 0; view < 4; ++view) {
        WarpPass::HeadProbe& p = fg.warp.headProbe[view];
        if (!p.pending)
            continue;
        D3D11_MAPPED_SUBRESOURCE mv{}, md{};
        if (context->Map(p.vec.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mv) != S_OK) {
            if (++p.tries > 300) {
                p.pending = false;
                logf("framegen: head removal check: view %d's read-back never came (300 slots)", view);
            }
            continue;
        }
        if (context->Map(p.depth.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &md) != S_OK) {
            context->Unmap(p.vec.Get(), 0);
            if (++p.tries > 300) {
                p.pending = false;
                logf("framegen: head removal check: view %d's depth read-back never came (300 slots)", view);
            }
            continue;
        }
        p.pending = false;
        const unsigned vb = warp_vector_texel_bytes(p.vecFormat);
        float probe = 0;
        unsigned db = 0;
        const bool depthKnown =
            p.w && p.h && warp_depth_texel(p.depthFormat, static_cast<const uint8_t*>(md.pData), probe, db);
        if (!vb || !depthKnown) {
            context->Unmap(p.vec.Get(), 0);
            context->Unmap(p.depth.Get(), 0);
            logf("framegen: head removal check: view %d: vectors format %d or depth format %d not read here", view,
                 static_cast<int>(p.vecFormat), static_cast<int>(p.depthFormat));
            continue;
        }
        // about 40000 texels of the view, evenly
        const unsigned step =
            std::max(1u, static_cast<unsigned>(std::sqrt(static_cast<double>(p.w) * p.h / 40000.0)));
        std::vector<WarpHeadSample> nearS, farS;
        size_t sampled = 0;
        const float sx = p.vecW / static_cast<float>(p.w), sy = p.vecH / static_cast<float>(p.h);
        for (unsigned ty = step / 2; ty < p.h; ty += step) {
            const auto* vrow = static_cast<const uint8_t*>(mv.pData) + static_cast<size_t>(ty) * mv.RowPitch;
            const auto* drow = static_cast<const uint8_t*>(md.pData) + static_cast<size_t>(ty) * md.RowPitch;
            for (unsigned tx = step / 2; tx < p.w; tx += step) {
                float d = 0, gx = 0, gy = 0;
                unsigned bytes = 0;
                warp_depth_texel(p.depthFormat, drow + static_cast<size_t>(tx) * db, d, bytes);
                warp_vector_texel(p.vecFormat, vrow + static_cast<size_t>(tx) * vb, gx, gy);
                if (!std::isfinite(gx) || !std::isfinite(gy) || !std::isfinite(d))
                    continue;
                ++sampled;
                const float z = warp_distance_of(d, p.t0, p.t1, p.reversed);
                const bool isNear = z < kWarpHeadCheckNearM, isFar = z > kWarpHeadCheckFarM;
                if (!isNear && !isFar)
                    continue;
                // the shader's head_vector at this texel's centre (push_ps: pos.xy), the jitter taken off
                const float x = (static_cast<float>(tx) + 0.5f - p.jx) * sx;
                const float y = (static_cast<float>(ty) + 0.5f - p.jy) * sy;
                const Vec2 h = warp_head_vector(p.head, p.tan, p.vecW, p.vecH, x, y, z);
                const Vec2 hs = warp_head_vector(p.swapped, p.tan, p.vecW, p.vecH, x, y, z);
                (isNear ? nearS : farS).push_back({gx, gy, h.x, h.y, hs.x, hs.y});
            }
        }
        context->Unmap(p.vec.Get(), 0);
        context->Unmap(p.depth.Get(), 0);
        static const char* const viewName[4] = {"eye 0, outer", "eye 1, outer", "eye 0, focus", "eye 1, focus"};
        logf("framegen: head removal check: view %d (%s, %ux%u, render %.0fx%.0f px): the head turned %.2f deg and moved "
             "%.1f mm between real frames N-1 and N; %zu texels sampled (every %u each way), %zu car-attached (< %.1f m), "
             "%zu world (> %.0f m); framegen_head_removal %d then (%s); vectors in the view's render px, x right, y down, "
             "towards N-1 (%u frames this window passed over with the head still)",
             view, viewName[view], p.w, p.h, p.vecW, p.vecH, p.turnDeg, p.moveMm, sampled, step, nearS.size(),
             kWarpHeadCheckNearM, farS.size(), kWarpHeadCheckFarM, p.mode, kWarpHeadRemovalNames[p.mode],
             static_cast<unsigned>(p.still));
        p.still = 0;
        for (int k = 0; k < 2; ++k) {
            const WarpHeadClass c = warp_head_class(k == 0 ? nearS : farS);
            const char* what = k == 0 ? "car-attached" : "world";
            if (!c.n) {
                logf("framegen: head removal check: view %d %s: no texels", view, what);
                continue;
            }
            std::string variants;
            for (int m = 0; m < kWarpHeadRemovalModes; ++m) {
                char one[64];
                std::snprintf(one, sizeof(one), "%s%s %.2f/%.2f", m ? ", " : "", shortName[m], c.med[m], c.p90[m]);
                variants += one;
            }
            logf("framegen: head removal check: view %d %s (%zu): game x %.2f y %.2f (|g| p90 %.2f); head_vector x %.2f y "
                 "%.2f (|h| p90 %.2f); residual g - h x %.2f y %.2f; |residual| median/p90: %s; smallest: %s (%.2f px, as "
                 "made %.2f)%s",
                 view, what, c.n, c.gx, c.gy, c.gP90, c.hx, c.hy, c.hP90, c.rx, c.ry, variants.c_str(), shortName[c.best],
                 c.med[c.best], c.med[1],
                 k == 0 ? " (car-attached: the right convention leaves ~0)" : " (the world: the car's own motion remains)");
        }
    }
}

}  // namespace framegen_impl

}  // namespace simqvfr::layer
