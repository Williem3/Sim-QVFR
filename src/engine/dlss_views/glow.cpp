// The DLSS views module's lights' glow: Bright lights (keep_highlights), Low / High (the scene's brightness, the
// knee) and the glow trail's study (glowTrailCycle: its passes, the meter, the frame end's readings and table).
#include "../dlss_views.h"
#include "state.h"

#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include "../../log.h"
#include "../dlss_views_shaders.h"

namespace simqvfr {
namespace dlss_views_impl {

// Bright lights (DlssRun::lightGlow kLightGlowBrightLights; PR 41, fabz011): the view's upscaled output (s.output, ow x
// oh, DLSS's or AMD FSR's) merged with the view as the game drew it (w x h at (x, y) of `resolved`, still there: the
// upscaler wrote its own texture) and the merge put in the output's place. Its textures follow the sizes this pass
// hands over (live resolution, focus views, multi-view layouts, bands). Inside dlss_after_resolve's state guard, as
// run_view. False: not done (another choice, or its shader or textures couldn't be made: the caller copies the output
// as it is).
bool keep_highlights(ID3D11DeviceContext* context, Slot& s, ID3D11Resource* resolved, DXGI_FORMAT format, unsigned x,
                     unsigned y, unsigned w, unsigned h, unsigned ow, unsigned oh) {
    if (d.cfg.lightGlow != kLightGlowBrightLights || !s.output || d.cfg.highlightStrength <= 0 || d.cfg.ldrInput)
        return false;
    if (!d.highlights && !d.highlightsRefused) {  // its first use this session
        const auto code = compile(kHighlightShader, "ps", "ps_5_0", nullptr);
        d.highlightsRefused = !code || FAILED(d.device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(),
                                                                           nullptr, &d.highlights));
        if (d.highlightsRefused)
            say("Bright lights: its shader couldn't be made: the views as the upscaler made them");
    }
    if (!d.highlights)
        return false;
    const unsigned size[4] = {w, h, ow, oh};
    if (std::memcmp(size, s.hlSize, sizeof(size)) != 0 || s.hlFormat != format || s.hlFor != s.output.Get()) {
        release_highlights(s);
        std::memcpy(s.hlSize, size, sizeof(size));
        s.hlFormat = format;
        s.hlFor = s.output.Get();
        s.hlRefused = !(make(s.hlDrawn, w, h, format, D3D11_BIND_SHADER_RESOURCE) &&
                        make(s.hlMerged, ow, oh, format, D3D11_BIND_RENDER_TARGET) &&
                        SUCCEEDED(d.device->CreateShaderResourceView(s.hlDrawn.Get(), nullptr, &s.hlDrawnSrv)) &&
                        SUCCEEDED(d.device->CreateShaderResourceView(s.output.Get(), nullptr, &s.hlOutputSrv)) &&
                        SUCCEEDED(d.device->CreateRenderTargetView(s.hlMerged.Get(), nullptr, &s.hlMergedRtv)));
        if (s.hlRefused) {
            say("Bright lights: a view's textures (%ux%u to %ux%u, format %d) couldn't be made: copied as the upscaler "
                "left it",
                w, h, ow, oh, static_cast<int>(format));
            s.hlDrawn.Reset();
            s.hlMerged.Reset();
            s.hlDrawnSrv.Reset();
            s.hlOutputSrv.Reset();
            s.hlMergedRtv.Reset();
        } else {
            say("Bright lights: a view's textures made (%ux%u drawn, %ux%u output, format %d, %s)", w, h, ow, oh,
                static_cast<int>(format), s.fsrView ? "AMD FSR" : "NVIDIA DLSS");
        }
    }
    if (s.hlRefused)
        return false;
    const D3D11_BOX box{x, y, 0, x + w, y + h, 1};
    context->CopySubresourceRegion(s.hlDrawn.Get(), 0, 0, 0, 0, resolved, 0, &box);
    Constants c{};
    c.js[0] = static_cast<float>(w);
    c.js[1] = static_cast<float>(h);
    c.js[2] = static_cast<float>(ow);
    c.js[3] = static_cast<float>(oh);
    c.extra[0] = static_cast<float>(d.cfg.highlightFloor);
    c.extra[1] = static_cast<float>(d.cfg.highlightRatio);
    c.extra[2] = static_cast<float>(d.cfg.highlightStrength);
    context->UpdateSubresource(d.constants.Get(), 0, nullptr, &c, 0, 0);
    context->RSSetState(nullptr);
    context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    context->OMSetDepthStencilState(nullptr, 0);
    context->GSSetShader(nullptr, nullptr, 0);
    context->HSSetShader(nullptr, nullptr, 0);
    context->DSSetShader(nullptr, nullptr, 0);
    context->OMSetRenderTargets(1, s.hlMergedRtv.GetAddressOf(), nullptr);
    ID3D11ShaderResourceView* srvs[2] = {s.hlOutputSrv.Get(), s.hlDrawnSrv.Get()};
    context->PSSetShaderResources(0, 2, srvs);
    draw_triangle(context, d.highlights.Get(), ow, oh);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    ID3D11ShaderResourceView* none[2] = {};
    context->PSSetShaderResources(0, 2, none);
    context->CopySubresourceRegion(resolved, 0, x, y, 0, s.hlMerged.Get(), 0, nullptr);
    ++d.brightViews;
    ++d.brightViewsTotal;
    return true;
}

// ---- The lights' glow at Low / High (DlssRun::lightGlow) and its study (glowTrailCycle) ----

namespace {

constexpr const char* kGlowStepNames[2] = {"A: OFF", "B: HIGH"};
const char* glow_step_name(int k) { return k < 0 ? "as set" : kGlowStepNames[k % 2]; }

// Low / High (DlssRun::lightGlow 50 / 100): from the scene's brightness (the meter: the eyes' mean luminance as drawn,
// lights left out, smoothed over ~2 s), DLSS's exposure lowered to the night's scale (glowScaleLow / glowScaleHigh) at
// adaptNight or darker, not at all from adaptDay (log-linear between), with the knee at kneeLevel or kneeRelative times
// the brightness, whichever is higher (above the scene's own surfaces: only the lights squeezed). In daylight nothing:
// as Off. Before the meter's first reading: as Off.
void adaptive_glow(GlowStep& g, double night) {
    g.meter = true;
    if (!d.gtMeterHave)
        return;
    const double lm = d.gtLogMean, ln = std::log2((std::max)(1e-6, d.cfg.adaptNight)),
                 ld = std::log2((std::max)(d.cfg.adaptNight * 1.01, d.cfg.adaptDay));
    const double t = std::clamp((lm - ln) / (ld - ln), 0.0, 1.0);  // 0 night, 1 day
    g.knee = (std::max)(d.cfg.kneeLevel, d.cfg.kneeRelative * std::exp2(lm));
    if (t >= 1)
        return;  // daylight: as Off (the meter still runs)
    g.method = 1;
    g.scale = std::exp2((1 - t) * std::log2(std::clamp(night, 1e-4, 1.0)));
}

}  // namespace

// The cycle (glowTrailCycle > 0, a test): its frames counted only while views go through the glow (on track), A Off
// and B High as it ships in turn, whatever light_glow says.
GlowStep glow_step() {
    GlowStep g;
    int glow = d.cfg.lightGlow;
    if (d.cfg.glowTrailCycle > 0) {
        g.step = static_cast<int>((d.gtStudyFrames / static_cast<unsigned long long>(d.cfg.glowTrailCycle)) % 2);
        glow = g.step == 0 ? 0 : 100;
        g.meter = true;  // both steps (A's brightness logged too)
    }
    const double night = dlss_light_glow_scale(glow, d.cfg.glowScaleLow, d.cfg.glowScaleHigh);
    if (night != 1)
        adaptive_glow(g, night);
    else if (g.meter && d.gtMeterHave)
        g.knee = (std::max)(d.cfg.kneeLevel, d.cfg.kneeRelative * std::exp2(d.gtLogMean));  // the meter's (A)
    return g;
}

// The study's shaders, the measure's sums and the meter's, made at first use (false: they couldn't be, said once).
bool glow_study_ready() {
    if (d.gtShadersTried)
        return d.gtShadersOk;
    d.gtShadersTried = true;
    const D3D_SHADER_MACRO ms[] = {{"MS", "1"}, {nullptr, nullptr}};
    const auto knee = compile(kKneeShader, "ps", "ps_5_0", nullptr);
    const auto maskMs = compile(kTrailMaskShader, "ps", "ps_5_0", ms);
    const auto maskSs = compile(kTrailMaskShader, "ps", "ps_5_0", nullptr);
    const auto measure = compile(kTrailMeasureShader, "ps", "ps_5_0", nullptr);
    const auto meter = compile(kSceneMeterShader, "ps", "ps_5_0", nullptr);
    const auto made = [&](const ComPtr<ID3DBlob>& code, ComPtr<ID3D11PixelShader>& ps) {
        return code && SUCCEEDED(d.device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &ps));
    };
    bool ok = made(knee, d.knee) && made(maskMs, d.trailMaskMs) && made(maskSs, d.trailMaskSs) &&
              made(measure, d.trailMeasure) && made(meter, d.sceneMeter);
    const auto raw = [&](UINT bytes, ComPtr<ID3D11Buffer>& b, ComPtr<ID3D11UnorderedAccessView>& u, ComPtr<ID3D11Buffer>* read,
                         int reads) {
        D3D11_BUFFER_DESC bd{bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0,
                             D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
        bool k = SUCCEEDED(d.device->CreateBuffer(&bd, nullptr, &b));
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R32_TYPELESS;
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = bytes / 4;
        ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        k = k && SUCCEEDED(d.device->CreateUnorderedAccessView(b.Get(), &ud, &u));
        D3D11_BUFFER_DESC sd{bytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        for (int i = 0; i < reads; ++i)
            k = k && SUCCEEDED(d.device->CreateBuffer(&sd, nullptr, &read[i]));
        return k;
    };
    ok = ok && raw(sizeof(uint32_t) * kGtWords * 4, d.gtSums, d.gtSumsUav, d.gtSumsRead, 3) &&
         raw(16, d.gtMeter, d.gtMeterUav, d.gtMeterRead, kGtMeterReads);
    d.gtShadersOk = ok;
    say(ok ? "the lights' glow: its meter and knee on%s"
           : "the lights' glow: its meter's or knee's shaders or buffers couldn't be made%s: as Off",
        d.cfg.glowTrailCycle > 0 ? " (the A/B cycle)" : "");
    if (ok) {
        ComPtr<ID3D11DeviceContext> context;
        d.device->GetImmediateContext(&context);
        const UINT zero[4] = {};
        context->ClearUnorderedAccessViewUint(d.gtSumsUav.Get(), zero);
        context->ClearUnorderedAccessViewUint(d.gtMeterUav.Get(), zero);
    }
    return ok;
}

// A view's study textures for this size and format (made again when they change; false: couldn't be, said once).
bool ensure_glow_study(Slot& s, unsigned w, unsigned h, unsigned ow, unsigned oh, DXGI_FORMAT format) {
    const unsigned size[4] = {w, h, ow, oh};
    if (std::memcmp(size, s.gtSize, sizeof(size)) == 0 && s.gtFormat == format && s.gtFor == s.output.Get())
        return !s.gtRefused;
    std::memcpy(s.gtSize, size, sizeof(size));
    s.gtFormat = format;
    s.gtFor = s.output.Get();
    s.gtCoverFrame = 0;
    const UINT rs = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    bool ok = s.output && make(s.gtDrawn, w, h, format, D3D11_BIND_SHADER_RESOURCE) && make(s.gtKneeIn, w, h, format, rs) &&
              make(s.gtKneeOut, ow, oh, format, rs) && make(s.gtMask, w, h, DXGI_FORMAT_R8_UNORM, rs) &&
              make(s.gtCover[0], w, h, DXGI_FORMAT_R8_UNORM, rs) && make(s.gtCover[1], w, h, DXGI_FORMAT_R8_UNORM, rs);
    const auto srv = [&](ID3D11Resource* r, ComPtr<ID3D11ShaderResourceView>& v) {
        return SUCCEEDED(d.device->CreateShaderResourceView(r, nullptr, &v));
    };
    const auto rtv = [&](ID3D11Resource* r, ComPtr<ID3D11RenderTargetView>& v) {
        return SUCCEEDED(d.device->CreateRenderTargetView(r, nullptr, &v));
    };
    ok = ok && srv(s.gtDrawn.Get(), s.gtDrawnSrv) && srv(s.output.Get(), s.gtOutputSrv) &&
         srv(s.gtKneeOut.Get(), s.gtKneeOutSrv) && srv(s.gtMask.Get(), s.gtMaskSrv) &&
         srv(s.gtCover[0].Get(), s.gtCoverSrv[0]) && srv(s.gtCover[1].Get(), s.gtCoverSrv[1]) &&
         rtv(s.gtKneeIn.Get(), s.gtKneeInRtv) && rtv(s.gtKneeOut.Get(), s.gtKneeOutRtv) && rtv(s.gtMask.Get(), s.gtMaskRtv) &&
         rtv(s.gtCover[0].Get(), s.gtCoverRtv[0]) && rtv(s.gtCover[1].Get(), s.gtCoverRtv[1]);
    s.gtRefused = !ok;
    if (!ok)
        say("glow trail study: a view's textures (%ux%u to %ux%u, format %d) couldn't be made: as released", w, h, ow, oh,
            static_cast<int>(format));
    return ok;
}

// A full-view pass of the study: `ps` into `rtvs` (none: into `uav`, the measure's sums by default) from `srvs`, with
// extra = e0..e2 and the view's top-left and size.
void glow_pass(ID3D11DeviceContext* context, ID3D11PixelShader* ps, UINT nRtv, ID3D11RenderTargetView* const* rtvs,
               UINT nSrv, ID3D11ShaderResourceView* const* srvs, float e0, float e1, float e2, unsigned x, unsigned y,
               unsigned w, unsigned h, ID3D11UnorderedAccessView* uav,
               ID3D11UnorderedAccessView* uav2) {
    Constants c{};
    c.js[2] = static_cast<float>(w);
    c.js[3] = static_cast<float>(h);
    c.origin[0] = static_cast<float>(x);
    c.origin[1] = static_cast<float>(y);
    c.extra[0] = e0, c.extra[1] = e1, c.extra[2] = e2;
    context->UpdateSubresource(d.constants.Get(), 0, nullptr, &c, 0, 0);
    context->RSSetState(nullptr);
    context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    context->OMSetDepthStencilState(nullptr, 0);
    context->GSSetShader(nullptr, nullptr, 0);
    context->HSSetShader(nullptr, nullptr, 0);
    context->DSSetShader(nullptr, nullptr, 0);
    if (nRtv) {
        context->OMSetRenderTargets(nRtv, rtvs, nullptr);
    } else {
        ID3D11UnorderedAccessView* u[2] = {uav ? uav : d.gtSumsUav.Get(), uav2};
        context->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, uav2 ? 2 : 1, u, nullptr);
    }
    context->PSSetShaderResources(0, nSrv, srvs);
    draw_triangle(context, ps, w, h);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    ID3D11ShaderResourceView* none[4] = {};
    context->PSSetShaderResources(0, 4, none);
}

// The headset's label for the cycle's step (dlss_glow_study_label): set by the render thread, read by the layer's.
std::mutex gtLabelMutex;
unsigned gtLabelSeq = 0;
std::wstring gtLabelTitle, gtLabelLine;

namespace {

void glow_label(int step) {
    if (step < 0)
        return;
    wchar_t line[160];
    if (step % 2 == 0)
        std::swprintf(line, std::size(line), L"Light glow Off, %d s", d.cfg.glowTrailCycle / 90);
    else
        std::swprintf(line, std::size(line), L"Light glow High as it would ship (at night DLSS x%.3f, knee %.1f), %d s",
                      d.cfg.glowScaleHigh, d.cfg.kneeLevel, d.cfg.glowTrailCycle / 90);
    std::lock_guard guard(gtLabelMutex);
    ++gtLabelSeq;
    gtLabelTitle = step % 2 == 0 ? L"A: OFF" : L"B: HIGH";
    gtLabelLine = line;
}

}  // namespace

// After every frame a view went through the glow (dlss_frame_end): the meter's sums of three frames before read (the
// scene's brightness, smoothed over ~2 s of the frames' own time; under the cycle the eyes' bloom, drawn and kept); the
// cycle's frame counted; every 90 counted frames the measure's sums copied out and cleared, those of two windows
// before read and logged, their step's totals kept; at each step's change the headset's label, and after a whole
// cycle the session's table so far.
void glow_study_frame_end(ID3D11DeviceContext* context) {
    if (!d.gtShadersOk || !d.gtSums || !d.gtFrameRan)
        return;
    d.gtFrameRan = false;
    {  // the meter (this frame's; read three frames on, without waiting)
        const unsigned at = d.gtMeterAt % kGtMeterReads;
        context->CopyResource(d.gtMeterRead[at].Get(), d.gtMeter.Get());
        d.gtMeterPending[at] = true;
        const UINT zero[4] = {};
        context->ClearUnorderedAccessViewUint(d.gtMeterUav.Get(), zero);
        const unsigned old = (d.gtMeterAt + 1) % kGtMeterReads;
        ++d.gtMeterAt;
        D3D11_MAPPED_SUBRESOURCE m;
        if (d.gtMeterPending[old] &&
            SUCCEEDED(context->Map(d.gtMeterRead[old].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) {
            uint32_t w[4];
            std::memcpy(w, m.pData, sizeof(w));
            context->Unmap(d.gtMeterRead[old].Get(), 0);
            d.gtMeterPending[old] = false;
            if (w[1]) {
                const double lm = w[0] / 64.0 / w[1] - 24;  // the mean of log2 luminance (lights left out)
                const double a = std::clamp(d.frameMs / 2000.0, 0.002, 0.25);  // ~2 s
                d.gtLogMean = d.gtMeterHave ? d.gtLogMean + a * (lm - d.gtLogMean) : lm;
                d.gtMeterHave = true;
            }
            if (d.cfg.glowTrailCycle > 0 && w[2]) {  // the bloom: the eyes' light above the floor, drawn and output
                const double drawn = w[2] / 4.0, kept = w[3] / 4.0;
                d.gtWindowBloomDrawn += drawn;
                d.gtWindowBloomFinal += kept;
                if (d.gtLastBloomFinal >= 0)
                    d.gtWindowBloomChange += std::abs(kept - d.gtLastBloomFinal);
                d.gtLastBloomFinal = kept;
                ++d.gtWindowBloomFrames;
            }
        }
    }
    const GlowStep g = glow_step();
    const int step = g.step;
    d.gtWindowLogMean += d.gtMeterHave ? d.gtLogMean : 0;
    d.gtWindowScale += std::log2(g.scale);
    d.gtWindowKnee += std::log2((std::min)(g.knee, 1e6));
    ++d.gtWindowFrames;
    if (step >= 0 && d.gtWindowFrames == 1)
        d.gtWindowStep = step;
    ++d.gtStudyFrames;
    if (d.cfg.glowTrailCycle <= 0) {
        if (d.gtStudyFrames % 900 == 0) {  // Low / High without the cycle: what the meter chose, now and then
            say("the lights' glow: brightness %.4f, DLSS exposure x%.4f%s, knee %.2f", std::exp2(d.gtWindowLogMean / d.gtWindowFrames),
                std::exp2(d.gtWindowScale / d.gtWindowFrames), g.method ? "" : " (daylight: as Off)",
                std::exp2(d.gtWindowKnee / d.gtWindowFrames));
            d.gtWindowLogMean = d.gtWindowScale = d.gtWindowKnee = 0;
            d.gtWindowFrames = 0;
        }
        return;
    }
    {
        const int next = glow_step().step;  // the next frame's
        if (next != d.gtLastStep) {
            say("glow trail: study frame %llu (frame %llu): step %d, %s", d.gtStudyFrames, d.frame, next,
                glow_step_name(next));
            glow_label(next);
            if (d.gtLastStep >= 0 && next == 0) {  // a whole cycle behind: the table so far
                for (int k = 0; k < 2; ++k) {
                    const unsigned long long road = d.gtStepTexels[k] - (std::min)(d.gtStepTexels[k], d.gtStepOff[k]);
                    const double windows = static_cast<double>((std::max)(1ull, d.gtStepBloomWindows[k]));
                    say("glow trail so far: %-8s %llu view-frames, road uncovered %.1f texels a view, error %.3f, %.2f%% a "
                        "lamp's smear; cars %.0f texels a view, error %.3f; bloom kept %.0f%%, frame to frame %.1f%%; "
                        "brightness %.4f",
                        glow_step_name(k), d.gtStepViews[k],
                        d.gtStepViews[k] ? static_cast<double>(d.gtStepTexels[k]) / d.gtStepViews[k] : 0.0,
                        road ? d.gtStepError[k] / 256.0 / road : 0.0,
                        d.gtStepTexels[k] ? 100.0 * d.gtStepOff[k] / d.gtStepTexels[k] : 0.0,
                        d.gtStepViews[k] ? static_cast<double>(d.gtStepCar[k]) / d.gtStepViews[k] : 0.0,
                        d.gtStepCar[k] ? d.gtStepCarError[k] / 256.0 / d.gtStepCar[k] : 0.0,
                        100 * d.gtStepBloomKept[k] / windows, 100 * d.gtStepBloomChange[k] / windows,
                        d.gtStepWindows[k] ? std::exp2(d.gtStepLogMean[k] / d.gtStepWindows[k]) : 0.0);
                }
            }
            d.gtLastStep = next;
        }
    }
    if (d.gtStudyFrames % 90 != 0)
        return;
    const unsigned at = d.gtWindow % 3;
    context->CopyResource(d.gtSumsRead[at].Get(), d.gtSums.Get());
    d.gtReadStep[at] = d.gtWindowStep;
    d.gtReadPending[at] = true;
    d.gtReadViews[at] = d.gtWindowViews;
    const double frames = static_cast<double>((std::max)(1ull, d.gtWindowFrames));
    d.gtReadLogMean[at] = d.gtWindowLogMean / frames;
    d.gtReadScale[at] = std::exp2(d.gtWindowScale / frames);
    d.gtReadKnee[at] = std::exp2(d.gtWindowKnee / frames);
    // The bloom: the light kept over the light drawn; its frame-to-frame change over its mean (the window's frames).
    d.gtReadBloomKept[at] = d.gtWindowBloomDrawn > 0 ? d.gtWindowBloomFinal / d.gtWindowBloomDrawn : 0;
    d.gtReadBloomChange[at] = d.gtWindowBloomFinal > 0 && d.gtWindowBloomFrames > 1
                                  ? d.gtWindowBloomChange / (d.gtWindowBloomFrames - 1) /
                                        (d.gtWindowBloomFinal / d.gtWindowBloomFrames)
                                  : 0;
    d.gtWindowLogMean = d.gtWindowScale = d.gtWindowKnee = 0;
    d.gtWindowFrames = 0;
    d.gtWindowBloomDrawn = d.gtWindowBloomFinal = d.gtWindowBloomChange = 0;
    d.gtWindowBloomFrames = 0;
    const UINT zero[4] = {};
    context->ClearUnorderedAccessViewUint(d.gtSumsUav.Get(), zero);
    d.gtWindowViews = 0;
    const unsigned old = (d.gtWindow + 1) % 3;  // copied two windows ago
    ++d.gtWindow;
    if (!d.gtReadPending[old])
        return;
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(context->Map(d.gtSumsRead[old].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m)))
        return;  // not there yet: read next window (its numbers then lost: counted as none)
    uint32_t w[kGtWords * 4];
    std::memcpy(w, m.pData, sizeof(w));
    context->Unmap(d.gtSumsRead[old].Get(), 0);
    d.gtReadPending[old] = false;
    const int k = d.gtReadStep[old];
    // [0] the eyes (views 0, 1), [1] the focus views (2, 3).
    unsigned long long texels[2], error[2], off[2], car[2], carError[2];
    for (int v = 0; v < 2; ++v) {
        const uint32_t* a = w + (2 * v) * kGtWords;
        const uint32_t* b = w + (2 * v + 1) * kGtWords;
        texels[v] = a[0] + b[0], error[v] = a[1] + b[1], off[v] = a[2] + b[2], car[v] = a[3] + b[3];
        carError[v] = a[4] + b[4];
    }
    const auto road_error = [&](int v) {
        return texels[v] > off[v] ? error[v] / 256.0 / (texels[v] - off[v]) : 0.0;
    };
    const auto car_error = [&](int v) { return car[v] ? carError[v] / 256.0 / car[v] : 0.0; };
    say("glow trail: %s: eyes road %llu uncovered texels, error %.3f, %.2f%% a lamp's smear, cars %llu texels, error "
        "%.3f; focus views road %llu, error %.3f, cars %llu, error %.3f; bloom kept %.0f%%, frame to frame %.1f%%; "
        "brightness %.4f, DLSS exposure x%.4f, knee %.2f",
        glow_step_name(k), texels[0], road_error(0), texels[0] ? 100.0 * off[0] / texels[0] : 0.0, car[0], car_error(0),
        texels[1], road_error(1), car[1], car_error(1), 100 * d.gtReadBloomKept[old], 100 * d.gtReadBloomChange[old],
        std::exp2(d.gtReadLogMean[old]), d.gtReadScale[old], d.gtReadKnee[old]);
    if (k >= 0 && k < 2) {
        d.gtStepTexels[k] += texels[0] + texels[1];
        d.gtStepError[k] += error[0] + error[1];
        d.gtStepOff[k] += off[0] + off[1];
        d.gtStepCar[k] += car[0] + car[1];
        d.gtStepCarError[k] += carError[0] + carError[1];
        d.gtStepViews[k] += d.gtReadViews[old];
        d.gtStepLogMean[k] += d.gtReadLogMean[old];
        ++d.gtStepWindows[k];
        d.gtStepBloomKept[k] += d.gtReadBloomKept[old];
        d.gtStepBloomChange[k] += d.gtReadBloomChange[old];
        ++d.gtStepBloomWindows[k];
    }
}

}  // namespace dlss_views_impl
}  // namespace simqvfr
