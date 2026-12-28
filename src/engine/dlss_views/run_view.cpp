// The DLSS views module's one view: its depth and vectors drawn, the gate, the upscaler's evaluation and the result
// put back in place; a focus view stretched when it wasn't upscaled, and its rows outside a DLAA band.
#include "../dlss_views.h"
#include "state.h"

#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "../../log.h"
#include "../d3d11_state.h"
#include "../dlss_math.h"
#include "../fsr_upscale.h"
#include "../ngx_dlss.h"
#include "../nvof_flow.h"
#include "../nr_math.h"
#include "../nr_views.h"

namespace simqvfr {
namespace dlss_views_impl {
namespace {

void to_floats(const M4& m, float* out) {
    for (int i = 0; i < 16; ++i)
        out[i] = static_cast<float>(m[i]);
}

}  // namespace

// The eye's jitter as it reached the projection: the third row's step from the frame before against the step asked for.
void note_projection(int eye, const M4& projection, const Jitter& asked) {
    if (d.signDecided || d.jitterDead)
        return;
    const double third[2] = {projection[8], projection[9]};
    const double want[2] = {asked.on ? asked.cx : 0, asked.on ? asked.cy : 0};
    if (d.haveThird[eye] && (asked.on || d.lastAsked[eye][0] != 0 || d.lastAsked[eye][1] != 0)) {
        for (int a = 0; a < 2; ++a) {
            const double moved = third[a] - d.lastThird[eye][a], step = want[a] - d.lastAsked[eye][a];
            d.signSame[a] += (moved - step) * (moved - step);
            d.signOpposite[a] += (moved + step) * (moved + step);
            d.signMoved[a] += moved * moved;
        }
        ++d.signSamples;
    }
    d.haveThird[eye] = true;
    for (int a = 0; a < 2; ++a) {
        d.lastThird[eye][a] = third[a];
        d.lastAsked[eye][a] = want[a];
    }
    if (d.signSamples < 64)
        return;
    if (d.signMoved[0] < 1e-14 && d.signMoved[1] < 1e-14) {
        d.jitterDead = true;
        say("the located FOV's jitter doesn't reach the game's projection (its third row stood still "
                      "over %d frames): jitter off",
                      d.signSamples);
        return;
    }
    d.signDecided = true;
    for (int a = 0; a < 2; ++a)
        d.sign[a] = d.signSame[a] <= d.signOpposite[a] ? 1 : -1;
    say("the jitter reaches the game's projection: x %s (misfit %.3g as asked, %.3g negated), y %s (%.3g, "
                  "%.3g), over %d frames",
                  d.sign[0] > 0 ? "as asked" : "NEGATED", d.signSame[0], d.signOpposite[0],
                  d.sign[1] > 0 ? "as asked" : "NEGATED", d.signSame[1], d.signOpposite[1], d.signSamples);
}

// The immediate context's state the module's draws and NGX's evaluation may change, read before the work and put back
// after it, call by call (d3d11_state.h). (Not a context state swap, ID3D11DeviceContext1::SwapDeviceContextState: in
// a run the multi-view pass tracker then saw each eye pass end right after its resolve and no
// focus view was made.) Everything here happens inside the caller's window, in which its hooks pass calls through.
// Every slot NGX's evaluation could bind: all API constant buffer and sampler slots, all vertex buffers; 32 of the 128
// resource slots and feature level 11.0's 8 UAV slots. Ours and NGX's inputs and outputs off first (unbindFirst).
d3d11_state::Spec full_state() {
    using G = D3D11StateGuard;
    d3d11_state::Spec s;
    s.parts = d3d11_state::kAll;
    s.vsCb = s.psCb = s.csCb = {0, G::kCbs};
    s.vsSrv = s.psSrv = s.csSrv = {0, G::kSrvs};
    s.vsSamplers = s.psSamplers = s.csSamplers = {0, G::kSamplers};
    s.csUavs = {0, G::kUavs};
    s.instances = true;
    s.emptyRects = true;
    s.unbindFirst = true;
    return s;
}

// Screens' change marks (DlssPass::objectMarkBit, engine/screen_changes.h): after frame generation's, the gate's, the
// optical flow's and the glow's use of the true vectors, right before the upscaler reads them. Not under FSR (untested).
// DLSS-NR after the upscaler gets the true vectors back (a copy kept here, put back after the evaluation): true when the
// view's vectors must be put back.
bool screen_marks(ID3D11DeviceContext* context, Slot& s, const DlssPass& pass, int index, unsigned x, unsigned y,
                  unsigned w, unsigned h, bool history) {
    if (!pass.objectMarkBit || !pass.objectSlots || !history || !d.cfg.vectors) return false;
    if (s.fsrView) {
        if (!d.marksFsrSaid) {
            d.marksFsrSaid = true;
            say("screen marks: not under AMD FSR (untested): its history kept on the screens, as before");
        }
        return false;
    }
    if (!d.marks.usable(context)) return false;  // (its failure said once by the pass)
    // DLSS-NR after the upscaler reads these vectors too: theirs kept as they are. A copy that couldn't be made is
    // remembered at its size (said once): DLSS-NR then reads the far vectors there.
    bool keep = false;
    if (index >= 0 && index < 8 && nr_view_wanted(index) && !nr_before_dlss()) {
        D3D11_TEXTURE2D_DESC vd{}, kd{};
        s.vectors->GetDesc(&vd);
        if (d.marksTrue[index]) d.marksTrue[index]->GetDesc(&kd);
        const bool fits =
            d.marksTrue[index] && kd.Width == vd.Width && kd.Height == vd.Height && kd.Format == vd.Format;
        const bool failedHere = d.marksTrueFailed[index][0] == vd.Width && d.marksTrueFailed[index][1] == vd.Height;
        if (!fits && !failedHere) {
            ComPtr<ID3D11Device> device;
            context->GetDevice(&device);
            vd.BindFlags = 0, vd.MiscFlags = 0, vd.CPUAccessFlags = 0, vd.Usage = D3D11_USAGE_DEFAULT;
            d.marksTrue[index].Reset();
            if (FAILED(device->CreateTexture2D(&vd, nullptr, &d.marksTrue[index]))) {
                d.marksTrue[index].Reset();
                d.marksTrueFailed[index][0] = vd.Width, d.marksTrueFailed[index][1] = vd.Height;
                say("screen marks: view %d (%ux%u): no copy of its true vectors for DLSS-NR after the upscaler "
                    "(it reads the far ones at the screens' changes)",
                    index, vd.Width, vd.Height);
            }
        }
        keep = d.marksTrue[index] != nullptr && !failedHere;
        if (keep) context->CopyResource(d.marksTrue[index].Get(), s.vectors.Get());
    }
    MarkVectorsInputs in;
    in.indirect = pass.objectMarkArgs;
    in.slots = pass.objectSlots;
    in.x = x, in.y = y, in.width = w, in.height = h;
    in.vectors = s.vectorsRtv.Get();
    in.markBit = pass.objectMarkBit;
    if (!d.marks.apply(context, in)) return false;
    ++d.markViews;
    if (!d.marksSaid) {
        d.marksSaid = true;
        say("screen marks: view %d (%ux%u): the vectors of the pixels marked changed point %.0f px off the view, so "
            "the upscaler drops its history there on the frame of the change (frame generation's keep the true motion)",
            index, w, h, screen_far_vector(w));
    }
    return keep;
}

void draw_triangle(ID3D11DeviceContext* context, ID3D11PixelShader* ps, unsigned w, unsigned h) {
    const D3D11_VIEWPORT vp{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
    context->RSSetViewports(1, &vp);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(d.vs.Get(), nullptr, 0);
    context->PSSetShader(ps, nullptr, 0);
    context->PSSetConstantBuffers(0, 1, d.constants.GetAddressOf());
    context->Draw(3, 0);
}
namespace {

// The gate: this frame against the one before, where it stood and where the vectors say it was (its depth and its
// colour), read back and logged.
// `given`: the vectors are the game's side's (DlssPass::vectorsScene), read from the view's vectors texture.
void check_vectors(ID3D11DeviceContext* context, Slot& s, int index, bool car, bool given = false) {
    ID3D11RenderTargetView* rtvs[4] = {d.checkRtv[0].Get(), d.checkRtv[1].Get(), d.checkRtv[2].Get(), d.checkRtv[3].Get()};
    context->OMSetRenderTargets(4, rtvs, nullptr);
    ID3D11ShaderResourceView* srvs[5] = {s.colourSrv[s.colourAt].Get(), s.colourSrv[1 - s.colourAt].Get(), s.depthSrv.Get(),
                                         s.depthBeforeSrv.Get(), given ? s.vectorsSrv.Get() : nullptr};
    context->PSSetShaderResources(0, 5, srvs);
    context->PSSetSamplers(0, 1, d.linearClamp.GetAddressOf());
    draw_triangle(context, given ? d.checkVec.Get() : d.check.Get(), 64, 64);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    ID3D11ShaderResourceView* none[5] = {};
    context->PSSetShaderResources(0, 5, none);
    double sum[4][4] = {};
    for (int t = 0; t < 4; ++t) {
        context->CopyResource(d.checkRead[t].Get(), d.checkTarget[t].Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(context->Map(d.checkRead[t].Get(), 0, D3D11_MAP_READ, 0, &m)))
            return;
        for (int y = 0; y < 64; ++y) {
            const auto* row = reinterpret_cast<const float*>(static_cast<const std::uint8_t*>(m.pData) + y * m.RowPitch);
            for (int x = 0; x < 64 * 4; ++x)
                sum[t][x & 3] += row[x];
        }
        context->Unmap(d.checkRead[t].Get(), 0);
    }
    // [0]: the world, [1]: what is taken for the player's car: colour difference standing, along the vectors, a pixel
    // off them, the points; [2]: the world's summed vector length, depth agreeing along the vectors, standing, the car's
    // summed length; [3]: the car's depth agreeing along the vectors, standing, the points depth judged (within 1 km),
    // the world's and the car's.
    char text[2][400];
    for (int t = 0; t < 2; ++t) {
        const double n = sum[t][3];
        if (n < 1) {
            std::snprintf(text[t], sizeof(text[t]), "no points");
            continue;
        }
        const double still = sum[t][0] / n, along = sum[t][1] / n, off = sum[t][2] / n;
        const double length = (t ? sum[2][3] : sum[2][0]) / n;
        const double judged = t ? sum[3][3] : sum[3][2];
        char depth[160];
        if (judged < 1) {
            std::snprintf(depth, sizeof(depth), "depth: none within 1 km");
        } else {
            const double depthAlong = (t ? sum[3][0] : sum[2][1]) / judged, depthStill = (t ? sum[3][1] : sum[2][2]) / judged;
            std::snprintf(depth, sizeof(depth), "depth (%.0f within 1 km) agrees along the vectors at %.1f%%, standing %.1f%%%s",
                          judged, 100 * depthAlong, 100 * depthStill, dlss::gate_depth_verdict(depthStill, depthAlong));
        }
        std::snprintf(text[t], sizeof(text[t]),
                      "%.0f points (mean %.2f px); %s; colour difference %.5f standing, %.5f along the vectors, %.5f a "
                      "pixel off them%s",
                      n, length, depth, still, along, off, dlss::gate_verdict(still, along, off));
    }
    if (given)
        say("gate: frame %llu view %d (%ux%u), the game's side's vectors: beyond 8 m: %s; nearer (the cab): %s", d.frame,
            index, s.width, s.height, text[0], text[1]);
    else if (car)
        say("gate: frame %llu view %d (%ux%u): the world: %s; the car (its box, moved with the head "
                      "alone): %s",
                      d.frame, index, s.width, s.height, text[0], text[1]);
    else
        say("gate: frame %llu view %d (%ux%u): the world beyond 8 m: %s; nearer (the car, the world's "
                      "vectors): %s",
                      d.frame, index, s.width, s.height, text[0], text[1]);
}

}  // namespace

// One view: its depth and vectors drawn, its part of the resolved scene (w x h at (x, y)) through DLSS and back into
// place at ow x oh (DLAA: the same). False: not done (the view as it was drawn).
bool run_view(ID3D11DeviceContext* context, ID3D11Resource* resolved, DXGI_FORMAT format, int index, unsigned x, unsigned y,
              unsigned w, unsigned h, unsigned ow, unsigned oh, const M4 rendered[2], const M4 unjittered[2],
              const Jitter& jitter, double shiftX, double shiftY, bool inverted, const double depthTerms[2], CarTest car,
              const DlssPass& pass, const Camera& camera, unsigned bandHeightOfView,
              const float* flowRemap) {
    Slot& s = d.slots[index];
    const GlowStep step = glow_step();  // the lights' glow this frame (DlssRun::lightGlow, the cycle)
    if (!ensure(context, s, index, w, h, ow, oh, format, inverted)) {
        if (!s.waiting)  // a size settling isn't a failure (counted as resizeWaits)
            ++d.failures;
        return false;
    }
    const bool history = s.haveBefore && s.beforeFrame + 1 == d.frame;
    const int use = 0;  // [0] through the world's view, [1] through the head's (the car)
    // The car's box needs this view's clip -> tracking space: the inverse of the head's view x projection as rendered.
    car.on = car.on && dlss::invert(rendered[1], car.clipToTracking);
    M4 r[2] = {dlss::identity(), dlss::identity()};
    bool ok = history;
    for (int k = 0; k < 2 && ok; ++k)
        ok = dlss::reprojection(rendered[k], s.beforeUnjittered[k], r[k]);
    if (!ok)
        r[0] = r[1] = dlss::identity();
    Constants c{};
    to_floats(r[use], c.r);
    to_floats(r[1 - use], c.r2);
    // Without history the vectors come out as the jitter alone (nothing moved).
    c.js[0] = ok ? static_cast<float>(jitter.on ? shiftX : 0) : 0;
    c.js[1] = ok ? static_cast<float>(jitter.on ? shiftY : 0) : 0;
    c.js[2] = static_cast<float>(w);
    c.js[3] = static_cast<float>(h);
    c.origin[0] = static_cast<float>(x);
    c.origin[1] = static_cast<float>(y);
    c.origin[2] = static_cast<float>(depthTerms[0]);  // depth = [0] + [1] / distance
    c.origin[3] = static_cast<float>(depthTerms[1]);
    c.extra[0] = car.on ? 1.0f : 0.0f;
    c.extra[3] = s.plain ? (inverted ? 1.0f : -1.0f) : 0.0f;  // vectors only: the nearest of a multisample depth's samples
    c.extra[1] = static_cast<float>(s.beforeShift[0]);  // the gate: the frame before's colour sits at its own jitter
    c.extra[2] = static_cast<float>(s.beforeShift[1]);
    to_floats(car.clipToTracking, c.t);
    for (int i = 0; i < 3; ++i)
        c.head[i] = static_cast<float>(car.head[i]);
    // The box in the tracking space's axes: x right, y up, z back (forward is -z).
    c.boxMin[0] = static_cast<float>(-d.cfg.carBox[0]);
    c.boxMax[0] = static_cast<float>(d.cfg.carBox[1]);
    c.boxMin[1] = static_cast<float>(-d.cfg.carBox[2]);
    c.boxMax[1] = static_cast<float>(d.cfg.carBox[3]);
    c.boxMin[2] = static_cast<float>(-d.cfg.carBox[4]);
    c.boxMax[2] = static_cast<float>(d.cfg.carBox[5]);
    // Moving objects: with the frame before's view, each object surface's point goes back with its object's motion.
    M4 inv = dlss::identity();
    const bool objects = ok && pass.objectSlots && pass.objectMotion && pass.objectCount &&
                         dlss::invert(rendered[use], inv);
    to_floats(inv, c.inv);
    to_floats(objects ? s.beforeUnjittered[use] : dlss::identity(), c.before);
    c.objects[0] = objects ? static_cast<float>(pass.objectCount) : 0.0f;
    // A band of the view's rows (y its top): the pixels' place in the whole view, and the band's move since the frame
    // before (the frame before's pixel sits that many rows lower in its band).
    if (bandHeightOfView) {
        c.band[0] = static_cast<float>(y);
        c.band[1] = static_cast<float>(bandHeightOfView);
        c.band[2] = history ? static_cast<float>(static_cast<int>(y) - static_cast<int>(s.beforeBandTop)) : 0.0f;
    }
    if (objects)
        ++d.objectViews;
    // Vectors only at half size: the texel's pixels each way, negative with depth 0 near (the nearest wins its block).
    c.band[3] = s.plain && s.half > 1 ? static_cast<float>(s.half) * (inverted ? 1.0f : -1.0f) : 0.0f;
    const unsigned drawW = s.plain ? s.texW : w, drawH = s.plain ? s.texH : h;
    context->UpdateSubresource(d.constants.Get(), 0, nullptr, &c, 0, 0);
    ID3D11RenderTargetView* rtvs[2] = {s.depthRtv.Get(), s.vectorsRtv.Get()};
    context->OMSetRenderTargets(2, rtvs, nullptr);
    ID3D11ShaderResourceView* inputs[3] = {d.depthIn, objects ? pass.objectSlots : nullptr,
                                           objects ? pass.objectMotion : nullptr};
    context->PSSetShaderResources(0, 3, inputs);
    // The depth target's own samples with the scene's slots; our copy (single-sample) beside multisample slots; or both
    // single-sample.
    draw_triangle(context, d.depthInMs ? d.vectorsMs.Get() : d.depthMs ? d.vectorsCopyMs.Get() : d.vectorsSs.Get(), drawW,
                  drawH);
    if (!ok || !d.cfg.vectors) {
        const float zero[4] = {};
        context->ClearRenderTargetView(s.vectorsRtv.Get(), zero);
    }
    // The game's side's vectors over ours (ours still gave DLSS its depth above).
    const bool given = pass.vectorsScene != nullptr && d.cfg.vectors;
    if (given) {
        const D3D11_BOX box{x, y, 0, x + w, y + h, 1};
        context->CopySubresourceRegion(s.vectors.Get(), 0, 0, 0, 0, pass.vectorsScene, 0, &box);
    }
    context->OMSetRenderTargets(0, nullptr, nullptr);
    ID3D11ShaderResourceView* none[3] = {};
    context->PSSetShaderResources(0, 3, none);

    // Frame generation's vectors (the eyes'): the vectors less the head's motion, before the optical flow merges into
    // DLSS's (frame generation copies pixels along them: the flow's blocks that missed flickered).
    if (index < 4 && s.fgVectorsRtv && d.framegenVectors) {
        if (ok) {
            context->UpdateSubresource(d.constants.Get(), 0, nullptr, &c, 0, 0);
            context->OMSetRenderTargets(1, s.fgVectorsRtv.GetAddressOf(), nullptr);
            ID3D11ShaderResourceView* fgIn[2] = {s.vectorsSrv.Get(), s.depthSrv.Get()};
            context->PSSetShaderResources(0, 2, fgIn);
            draw_triangle(context, d.framegenVectors.Get(), drawW, drawH);
            ID3D11ShaderResourceView* fgNone[2] = {};
            context->PSSetShaderResources(0, 2, fgNone);
            context->OMSetRenderTargets(0, nullptr, nullptr);
        } else {  // no frame before: nothing moved
            const float zero[4] = {};
            context->ClearRenderTargetView(s.fgVectorsRtv.Get(), zero);
        }
        s.fgFrame = d.frame;
        s.fgDepthTerms[0] = depthTerms[0];
        s.fgDepthTerms[1] = depthTerms[1];
        s.fgHead = car.on;
        // The view's jitter in its texels (the clip shift: +x right, +y up; texels down): with DLSS on the scene's
        // depth sits that far off the upscaled (unjittered) image the warp moves.
        const double texelsX = s.plain && s.half > 1 ? 1.0 / s.half : 1.0, texelsY = texelsX;
        s.fgJitter[0] = jitter.on ? static_cast<float>(shiftX * 0.5 * w * texelsX) : 0.0f;
        s.fgJitter[1] = jitter.on ? static_cast<float>(-shiftY * 0.5 * h * texelsY) : 0.0f;
    }

    // NVIDIA's optical flow (nvof_flow.h): an eye's own flow between its image and the last frame's, its vectors as the
    // hints; every view's vectors (a focus view's through its remap into the eye) merged with its eye's. Before DLSS and
    // DLSS-NR change the scene's colour.
    if (ok && d.cfg.vectors && flow::wanted()) {
        const double nowX = jitter.on ? shiftX : 0, nowY = jitter.on ? shiftY : 0;
        if (index < 2) {
            flow::EyeFrame ef;
            ef.eye = index;
            ef.scene = resolved;
            ef.format = format;
            ef.x = x, ef.y = y, ef.w = w, ef.h = h;
            ef.vectors = s.vectorsSrv.Get();
            // The clip shifts as image shifts in pixels (x right, y down), as the vectors' shader takes them.
            ef.jitterNow[0] = nowX * 0.5 * w;
            ef.jitterNow[1] = -nowY * 0.5 * h;
            ef.jitterBefore[0] = s.beforeShift[0] * 0.5 * w;
            ef.jitterBefore[1] = -s.beforeShift[1] * 0.5 * h;
            ef.history = history;
            flow::run_eye(context, ef);
        }
        flow::Merge fm;
        fm.index = index;
        fm.eye = index & 1;
        fm.vectors = s.vectors.Get();
        fm.vectorsSrv = s.vectorsSrv.Get();
        fm.depth = s.depthSrv.Get();
        fm.w = w, fm.h = h;
        if (bandHeightOfView) {
            fm.bandTop = y;
            fm.viewHeight = bandHeightOfView;
            fm.bandMove = c.band[2];
        }
        if (flowRemap)
            for (int i = 0; i < 4; ++i)
                fm.remap[i] = flowRemap[i];
        fm.depthTerms[0] = depthTerms[0];
        fm.depthTerms[1] = depthTerms[1];
        // What stood still keeps the reprojection: the world's (the cockpit is nearer than the flow's reach).
        std::memcpy(fm.reprojection, c.r, sizeof(fm.reprojection));
        fm.beforeShift[0] = s.beforeShift[0];
        fm.beforeShift[1] = s.beforeShift[1];
        fm.depthBefore = s.depthBeforeSrv && s.depthBeforeFrame + 1 == d.frame ? s.depthBeforeSrv.Get() : nullptr;
        flow::merge(context, fm);  // its own line every 900 frames counts them
        if (!d.cfg.gate && s.depthBefore) {  // this frame's depth for the next frame's test (the gate keeps its own)
            context->CopyResource(s.depthBefore.Get(), s.depth.Get());
            s.depthBeforeFrame = d.frame;
        }
    }

    if (s.plain) {  // vectors only: nothing evaluated
        ++d.plainPasses;
        if (!flow::wanted() && s.depthBefore)
            context->CopyResource(s.depthBefore.Get(), s.depth.Get());
        ++s.runs;
        s.beforeUnjittered[0] = unjittered[0];
        s.beforeUnjittered[1] = unjittered[1];
        s.beforeShift[0] = s.beforeShift[1] = 0;
        s.beforeFrame = d.frame;
        s.haveBefore = true;
        s.beforeBandTop = y;
        return true;
    }

    if (d.cfg.gate) {  // the frame as the game made it, kept for the next frame's check
        s.colourAt = 1 - s.colourAt;
        const D3D11_BOX box{x, y, 0, x + w, y + h, 1};
        context->CopySubresourceRegion(s.colour[s.colourAt].Get(), 0, 0, 0, 0, resolved, 0, &box);
        s.colourFrame[s.colourAt] = d.frame;
        // The 60th frame of the view (a second into the scene), then every 300th.
        if (ok && (index == 0 || index == 2) && (s.runs == 60 || (s.runs > 60 && s.runs % 300 == 0)) &&
            s.colourFrame[1 - s.colourAt] + 1 == d.frame && s.depthBeforeFrame + 1 == d.frame) {
            check_vectors(context, s, index, car.on, given);
        }
        context->CopyResource(s.depthBefore.Get(), s.depth.Get());  // this frame's depth, for the next frame's check
        s.depthBeforeFrame = d.frame;
    }

    // DLSS-NR (nr_views.h) on the view's colour as it is in the scene now, cw x ch from (x, y): before DLSS on the view
    // as drawn, else on DLSS's output. An eye's view takes its focus view's place from the remap.
    const auto neural = [&](unsigned cw, unsigned ch) {
        NrView nv;
        nv.index = index;
        nv.scene = resolved;
        nv.format = format;
        nv.x = x, nv.y = y, nv.width = cw, nv.height = ch;
        nv.depth = s.depthSrv.Get();
        nv.vectors = s.vectorsSrv.Get();
        nv.guideWidth = w, nv.guideHeight = h;
        nv.depthInverted = inverted;
        nv.reset = !history;
        if (index < 2 && pass.focus)
            nv.focusKnown = nr::focus_centre(pass.remap, nv.focusU, nv.focusV);
        nr_run_view(context, nv);
    };
    if (nr_view_wanted(index) && nr_before_dlss())
        neural(w, h);

    // The lights' glow (DLSS only): the view as drawn kept, the meter (the eyes' brightness, lights left out), the
    // knee's compressed input; under the cycle the mask of texels another car uncovered (and the car coverage for the
    // next frame) for its measure.
    const bool study = !s.fsrView && s.feature && (step.meter || step.method != 0) && glow_study_ready() &&
                       ensure_glow_study(s, w, h, ow, oh, format);
    bool maskMade = false;
    if (study) {
        const D3D11_BOX box{x, y, 0, x + w, y + h, 1};
        context->CopySubresourceRegion(s.gtDrawn.Get(), 0, 0, 0, 0, resolved, 0, &box);
        d.gtFrameRan = true;
        if (index < 2 && w >= 8 && h >= 8) {  // the meter: every 8th texel each way, those above the knee left out
            ID3D11ShaderResourceView* in[1] = {s.gtDrawnSrv.Get()};
            glow_pass(context, d.sceneMeter.Get(), 0, nullptr, 1, in, 8, static_cast<float>((std::min)(step.knee, 6e4)), 0,
                      0, 0, w / 8, h / 8, d.gtMeterUav.Get());
        }
        const int cur = 1 - s.gtCoverAt;
        if (d.cfg.glowTrailCycle > 0 && pass.objectSlots) {
            const bool before = history && s.gtCoverFrame && s.gtCoverFrame + 1 == d.frame;
            ID3D11RenderTargetView* rt[2] = {s.gtMaskRtv.Get(), s.gtCoverRtv[cur].Get()};
            ID3D11ShaderResourceView* in[4] = {pass.objectSlots, s.vectorsSrv.Get(), s.gtCoverSrv[s.gtCoverAt].Get(),
                                               s.gtDrawnSrv.Get()};
            glow_pass(context, d.depthInMs || d.depthMs ? d.trailMaskMs.Get() : d.trailMaskSs.Get(), 2, rt, 4, in, 1,
                      static_cast<float>(d.cfg.highlightFloor), before ? 1.0f : 0.0f, x, y, w, h);
            s.gtCoverAt = cur;
            s.gtCoverFrame = d.frame;
            maskMade = true;
        } else if (d.cfg.glowTrailCycle > 0) {
            const float zero[4] = {};
            context->ClearRenderTargetView(s.gtMaskRtv.Get(), zero);
            context->ClearRenderTargetView(s.gtCoverRtv[s.gtCoverAt].Get(), zero);
        }
        if (step.method == 1) {
            ID3D11RenderTargetView* rt[1] = {s.gtKneeInRtv.Get()};
            ID3D11ShaderResourceView* in[1] = {s.gtDrawnSrv.Get()};
            glow_pass(context, d.knee.Get(), 1, rt, 1, in, static_cast<float>(step.knee),
                      static_cast<float>(d.cfg.kneeSlope), 0, x, y, w, h);
        }
    }

    const bool marksKept = screen_marks(context, s, pass, index, x, y, w, h, history);

    ++s.runs;
    // The jitter in render pixels, as it reached the projection (x right, y down): NGX's and FSR's convention alike
    // (FSR's sample puts it in as the clip shift 2 jx / w, -2 jy / h: dlss::clip_shift_for's).
    const float jx = jitter.on ? static_cast<float>(d.cfg.flipX ? -jitter.sx : jitter.sx) : 0;
    const float jy = jitter.on ? static_cast<float>(d.cfg.flipY ? -jitter.sy : jitter.sy) : 0;
    unsigned result = 0;
    bool done = false;
    if (s.fsrView) {
        // FSR reads no sub-rectangle of the scene: the view's colour copied into its own texture (the one copy DLSS
        // doesn't make; depth and vectors were drawn into FSR's textures above).
        const D3D11_BOX box{x, y, 0, x + w, y + h, 1};
        context->CopySubresourceRegion(s.colourIn.Get(), 0, 0, 0, 0, resolved, 0, &box);
        fsr::Evaluation fe;
        if (s.reactive && pass.biasMaskScene) {  // the pass's mask as FSR's reactive mask (same place as the colour)
            context->CopySubresourceRegion(s.reactive.Get(), 0, 0, 0, 0, pass.biasMaskScene, 0, &box);
            fe.reactive = true;
        }
        fe.width = w;
        fe.height = h;
        fe.jitterX = jx;
        fe.jitterY = jy;
        fe.reset = !history;
        fe.cameraNear = camera.nearM;
        fe.cameraFar = camera.farM;
        fe.fovY = camera.fovY;
        fe.frameMs = static_cast<float>(d.frameMs);
        done = fsr::evaluate(context, s.fsrView, fe, result);
        if (d.cfg.lightGlow > 0 && d.cfg.lightGlow <= 100 && !d.glowFsrSaid) {  // Low / High (Bright lights runs)
            d.glowFsrSaid = true;
            say("the lights' glow: not under AMD FSR (its auto exposure has no scale): the views as FSR makes them");
        }
    } else {
        ngx::Evaluation e;
        const bool knee = study && step.method == 1;
        e.colour = knee ? static_cast<ID3D11Resource*>(s.gtKneeIn.Get()) : resolved;  // the knee's: its own texture
        e.colourX = knee ? 0 : x;
        e.colourY = knee ? 0 : y;
        e.depth = s.depth.Get();
        e.vectors = s.vectors.Get();
        e.output = s.output.Get();
        e.width = w;
        e.height = h;
        e.jitterX = jx;
        e.jitterY = jy;
        e.reset = !history;
        e.biasMask = pass.biasMaskScene;
        e.maskX = x;
        e.maskY = y;
        // Colour in 0..1 (the SCS games' TAA image, DlssRun::ldrInput): no exposure of NGX's to scale.
        e.exposureScale = d.cfg.ldrInput ? 1.0f : static_cast<float>(step.scale);
        done = ngx::evaluate(context, s.feature, e, result);
        if (done && e.exposureScale != 1) {
            ++d.glowViews;
            ++d.glowViewsTotal;
        }
    }
    if (done) {
        ID3D11ShaderResourceView* finalSrv = study ? s.gtOutputSrv.Get() : nullptr;
        if (study && step.method == 1) {  // the knee: the output expanded back
            ID3D11RenderTargetView* rt[1] = {s.gtKneeOutRtv.Get()};
            ID3D11ShaderResourceView* in[1] = {s.gtOutputSrv.Get()};
            glow_pass(context, d.knee.Get(), 1, rt, 1, in, static_cast<float>(step.knee),
                      static_cast<float>(d.cfg.kneeSlope), 1, x, y, ow, oh);
            context->CopySubresourceRegion(resolved, 0, x, y, 0, s.gtKneeOut.Get(), 0, nullptr);
            finalSrv = s.gtKneeOutSrv.Get();
        } else if (!keep_highlights(context, s, resolved, format, x, y, w, h, ow, oh)) {
            context->CopySubresourceRegion(resolved, 0, x, y, 0, s.output.Get(), 0, nullptr);  // ow x oh, from (x, y)
        }
        if (study && d.cfg.glowTrailCycle > 0 && ow == w && oh == h && index >= 0 && index < 4) {
            // The cycle's measure: the trail and the cars' own error, and (the eyes) the bloom, per frame.
            ID3D11ShaderResourceView* in[4] = {s.gtMaskSrv.Get(), s.gtDrawnSrv.Get(), finalSrv,
                                               s.gtCoverSrv[s.gtCoverAt].Get()};
            glow_pass(context, d.trailMeasure.Get(), 0, nullptr, 4, in, static_cast<float>(index * kGtWords * 4),
                      static_cast<float>(d.cfg.highlightFloor), index < 2 ? static_cast<float>(d.cfg.kneeLevel) : 0.0f,
                      x, y, w, h, nullptr,
                      d.gtMeterUav.Get());
            ++d.gtWindowViews;
        }
        if (marksKept)  // DLSS-NR after the upscaler: the true vectors, not the screens' far ones
            context->CopyResource(s.vectors.Get(), d.marksTrue[index].Get());
        if (nr_view_wanted(index) && !nr_before_dlss())
            neural(ow, oh);
        ++d.evaluations;
        ++d.evaluationsTotal;
    } else {
        if (d.failures < 5)
            say("frame %llu view %d: the evaluation failed (%s 0x%08x)", d.frame, index, s.fsrView ? "FSR" : "NGX", result);
        ++d.failures;
    }
    s.beforeUnjittered[0] = unjittered[0];
    s.beforeUnjittered[1] = unjittered[1];
    s.beforeShift[0] = jitter.on ? shiftX : 0;
    s.beforeShift[1] = jitter.on ? shiftY : 0;
    s.beforeFrame = d.frame;
    s.haveBefore = true;
    s.beforeBandTop = y;
    return done;
}

// A focus view drawn smaller (w x h at (x, 0)) that DLSS didn't upscale this frame: stretched over its region (ow x oh
// from there), so the post and the headset get it in place, soft, not a small image in the region's corner with the
// last frame's around it. Under its own state guard (the game's state back after it).
void stretch_focus(ID3D11DeviceContext* context, ID3D11Resource* resolved, unsigned x, unsigned w, unsigned h, unsigned ow,
                   unsigned oh) {
    if (!d.device || !d.vs || !d.stretch || !d.constants || !d.linearClamp || !resolved || !w || !h)
        return;
    ComPtr<ID3D11Texture2D> scene;
    if (FAILED(resolved->QueryInterface(IID_PPV_ARGS(&scene))))
        return;
    D3D11_TEXTURE2D_DESC sd;
    scene->GetDesc(&sd);
    if (sd.SampleDesc.Count != 1 || x + ow > sd.Width || oh > sd.Height || w > ow || h > oh)
        return;
    const unsigned size[4] = {w, h, ow, oh};
    if (std::memcmp(size, d.stretchSize, sizeof(size)) != 0 || d.stretchFormat != sd.Format) {
        std::memcpy(d.stretchSize, size, sizeof(size));
        d.stretchFormat = sd.Format;
        d.stretchSrv.Reset();
        d.stretchRtv.Reset();
        if (!make(d.stretchIn, w, h, sd.Format, D3D11_BIND_SHADER_RESOURCE) ||
            !make(d.stretchOut, ow, oh, sd.Format, D3D11_BIND_RENDER_TARGET) ||
            FAILED(d.device->CreateShaderResourceView(d.stretchIn.Get(), nullptr, &d.stretchSrv)) ||
            FAILED(d.device->CreateRenderTargetView(d.stretchOut.Get(), nullptr, &d.stretchRtv))) {
            d.stretchSrv.Reset();
            d.stretchRtv.Reset();
            if (!d.stretchRefusedLogged)
                say("a focus view's stretch (%ux%u to %ux%u, format %d) couldn't be made", w, h, ow, oh,
                    static_cast<int>(sd.Format));
            d.stretchRefusedLogged = true;
        }
    }
    if (!d.stretchSrv || !d.stretchRtv)
        return;
    const D3D11StateGuard guard(context, full_state());
    context->GSSetShader(nullptr, nullptr, 0);
    context->HSSetShader(nullptr, nullptr, 0);
    context->DSSetShader(nullptr, nullptr, 0);
    context->RSSetState(nullptr);
    context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    context->OMSetDepthStencilState(nullptr, 0);
    const D3D11_BOX box{x, 0, 0, x + w, h, 1};
    context->CopySubresourceRegion(d.stretchIn.Get(), 0, 0, 0, 0, resolved, 0, &box);
    Constants c{};
    c.js[2] = static_cast<float>(ow);
    c.js[3] = static_cast<float>(oh);
    context->UpdateSubresource(d.constants.Get(), 0, nullptr, &c, 0, 0);
    context->OMSetRenderTargets(1, d.stretchRtv.GetAddressOf(), nullptr);
    context->PSSetShaderResources(0, 1, d.stretchSrv.GetAddressOf());
    context->PSSetSamplers(0, 1, d.linearClamp.GetAddressOf());
    draw_triangle(context, d.stretch.Get(), ow, oh);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    ID3D11ShaderResourceView* none = nullptr;
    context->PSSetShaderResources(0, 1, &none);
    context->CopySubresourceRegion(resolved, 0, x, 0, 0, d.stretchOut.Get(), 0, nullptr);
    ++d.stretched;
    ++d.stretchedTotal;
}

// A focus view (fw x fh at (x, 0)) after DLSS, where the game drew only part of it at full quality (DlssPass::focusKeep,
// focusBandTop): what isn't kept takes the eye's image (the top-left eyeW x eyeH, DLSS's output) through the focus view's
// clip remap without jitter (remap: a, b, c, d), blended in by the eye's share. Drawn into the scene itself where it
// takes a render target view, else through a copy of the focus view. Inside dlss_after_resolve's state guard. False:
// not drawn (the focus view as DLSS left it).
bool band_outside(ID3D11DeviceContext* context, ID3D11Resource* resolved, DXGI_FORMAT format, unsigned eyeW, unsigned eyeH,
                  unsigned x, unsigned fw, unsigned fh, unsigned top, unsigned bandH, const double remap[4],
                  const DlssPass& pass) {
    if (!d.bandOutside || !d.bandBlend || std::fabs(remap[0]) < 1e-9 || std::fabs(remap[2]) < 1e-9)
        return false;
    // The eye's region under the focus view: its corners through the remap's inverse, 2 pixels wider, in the eye.
    const double ex0 = (-1 - remap[1]) / remap[0], ex1 = (1 - remap[1]) / remap[0];
    const double ey0 = (-1 - remap[3]) / remap[2], ey1 = (1 - remap[3]) / remap[2];
    const auto px = [&](double e) { return (e + 1) * 0.5 * eyeW; };
    const auto py = [&](double e) { return (1 - e) * 0.5 * eyeH; };
    const int left = (std::max)(0, static_cast<int>(std::floor((std::min)(px(ex0), px(ex1)))) - 2);
    const int right = (std::min)(static_cast<int>(eyeW), static_cast<int>(std::ceil((std::max)(px(ex0), px(ex1)))) + 2);
    const int upper = (std::max)(0, static_cast<int>(std::floor((std::min)(py(ey0), py(ey1)))) - 2);
    const int lower = (std::min)(static_cast<int>(eyeH), static_cast<int>(std::ceil((std::max)(py(ey0), py(ey1)))) + 2);
    if (right <= left || lower <= upper)
        return false;
    const unsigned rw = static_cast<unsigned>(right - left), rh = static_cast<unsigned>(lower - upper);
    // The scene as a render target, where it is one (made once per scene texture).
    if (resolved != d.bandScene) {
        d.bandScene = resolved;
        d.bandSceneRtv.Reset();
        ComPtr<ID3D11Texture2D> scene;
        D3D11_TEXTURE2D_DESC sd{};
        if (SUCCEEDED(resolved->QueryInterface(IID_PPV_ARGS(&scene))))
            scene->GetDesc(&sd);
        if (scene && (sd.BindFlags & D3D11_BIND_RENDER_TARGET) && sd.SampleDesc.Count == 1 &&
            FAILED(d.device->CreateRenderTargetView(resolved, nullptr, &d.bandSceneRtv)))
            d.bandSceneRtv.Reset();
    }
    const bool direct = d.bandSceneRtv != nullptr;
    const unsigned size[4] = {rw, rh, direct ? 0u : fw, direct ? 0u : fh};
    if (std::memcmp(size, d.bandSize, sizeof(size)) != 0 || d.bandFormat != format) {
        std::memcpy(d.bandSize, size, sizeof(size));
        d.bandFormat = format;
        d.bandSrv.Reset();
        d.bandRtv.Reset();
        d.bandOut.Reset();
        if (!make(d.bandIn, rw, rh, format, D3D11_BIND_SHADER_RESOURCE) ||
            FAILED(d.device->CreateShaderResourceView(d.bandIn.Get(), nullptr, &d.bandSrv)) ||
            (!direct && (!make(d.bandOut, fw, fh, format, D3D11_BIND_RENDER_TARGET) ||
                         FAILED(d.device->CreateRenderTargetView(d.bandOut.Get(), nullptr, &d.bandRtv))))) {
            d.bandSrv.Reset();
            d.bandRtv.Reset();
            if (!d.bandRefusedLogged)
                say("a focus view's composition after DLSS (%ux%u from the eye's %ux%u, format %d) couldn't be made", fw,
                    fh, rw, rh, static_cast<int>(format));
            d.bandRefusedLogged = true;
        }
    }
    if (!d.bandSrv || (!direct && !d.bandRtv))
        return false;
    const D3D11_BOX box{static_cast<UINT>(left), static_cast<UINT>(upper), 0, static_cast<UINT>(right),
                        static_cast<UINT>(lower), 1};
    context->CopySubresourceRegion(d.bandIn.Get(), 0, 0, 0, 0, resolved, 0, &box);
    if (!direct) {  // the focus view as DLSS left it, blended over in our copy
        const D3D11_BOX focusBox{x, 0, 0, x + fw, fh, 1};
        context->CopySubresourceRegion(d.bandOut.Get(), 0, 0, 0, 0, resolved, 0, &focusBox);
    }
    Constants c{};
    c.r[0] = direct ? static_cast<float>(x) : 0.0f;
    c.r[1] = static_cast<float>(top);
    c.r[2] = static_cast<float>(bandH);
    c.r[3] = pass.focusKeepFeather;
    const bool keep = pass.focusKeep && pass.focusKeepWidth && pass.focusKeepHeight;
    c.r[4] = static_cast<float>(pass.focusKeepWidth);
    c.r[5] = static_cast<float>(pass.focusKeepHeight);
    c.r[6] = keep ? 1.0f : 0.0f;
    c.r[7] = pass.focusStamps ? 1.0f : 0.0f;
    std::memcpy(&c.r[8], &pass.focusStamp, sizeof(pass.focusStamp));
    c.r[9] = pass.focusKeepTint ? 1.0f : 0.0f;
    c.js[0] = static_cast<float>(eyeW);
    c.js[1] = static_cast<float>(eyeH);
    c.js[2] = static_cast<float>(fw);
    c.js[3] = static_cast<float>(fh);
    c.origin[0] = static_cast<float>(left);
    c.origin[1] = static_cast<float>(upper);
    c.origin[2] = static_cast<float>(rw);
    c.origin[3] = static_cast<float>(rh);
    for (int i = 0; i < 4; ++i)
        c.extra[i] = static_cast<float>(remap[i]);
    context->UpdateSubresource(d.constants.Get(), 0, nullptr, &c, 0, 0);
    ID3D11RenderTargetView* target = direct ? d.bandSceneRtv.Get() : d.bandRtv.Get();
    context->OMSetRenderTargets(1, &target, nullptr);
    ID3D11ShaderResourceView* inputs[3] = {d.bandSrv.Get(), keep ? pass.focusKeep : nullptr, pass.focusStamps};
    context->PSSetShaderResources(0, 3, inputs);
    context->PSSetSamplers(0, 1, d.linearClamp.GetAddressOf());
    context->OMSetBlendState(d.bandBlend.Get(), nullptr, 0xffffffff);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(d.vs.Get(), nullptr, 0);
    context->PSSetShader(d.bandOutside.Get(), nullptr, 0);
    context->PSSetConstantBuffers(0, 1, d.constants.GetAddressOf());
    const D3D11_VIEWPORT vp{direct ? static_cast<float>(x) : 0.0f, 0, static_cast<float>(fw), static_cast<float>(fh), 0, 1};
    context->RSSetViewports(1, &vp);
    context->Draw(3, 0);
    context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    ID3D11ShaderResourceView* none[3] = {};
    context->PSSetShaderResources(0, 3, none);
    if (!direct)
        context->CopySubresourceRegion(resolved, 0, x, 0, 0, d.bandOut.Get(), 0, nullptr);
    d.bandDirect += direct ? 1 : 0;
    return true;
}

}  // namespace dlss_views_impl
}  // namespace simqvfr
