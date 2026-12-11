// ACC's API route: [experiment] baseline=1, ACC as it is with its draws counted.

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <string>
#include <map>
#include <mutex>
#include <utility>
#include <cstdint>

#include "log.h"
#include "games/acc/room_census.h"
#include "games/acc/api_focus/common.h"
#include "games/acc/api_focus/rt_cpu_logs.h"
#include "games/acc/api_focus/tone.h"

namespace acc {

// ---- [experiment] baseline=1 with acc_baseline_draws (acccpu3): ACC as it is, its draws counted -----------------------
// The QVFR-on run's "acc rt per 1000 draws:" divides the hooks' time by the game's draws; the baseline counts the same
// draws (every direct draw the API path's draw hook sees: DrawIndexed, Draw, DrawIndexedInstanced, DrawInstanced) so the
// two runs' traffic can be matched (the same track, grid and moment). Only the draw entries are hooked; the observer
// counts and returns (no lock, no state read).
std::atomic<uint64_t> baseDraws{0}, basePairs{0}, baseOneEye{0};

uint64_t baseFrames = 0, baseDrawsSeen = 0, basePairsSeen = 0, baseOneSeen = 0, baseWindowFrames = 0;

uint64_t baseMin = ~0ull, baseMax = 0, baseFrameStart = 0;

bool baselineOn = false;

// [experiment] acc_native_probe (baseline=1 only, acccpu3): ACC's own scene targets against its eyes' viewports, one frame
// every 300 ("acc native room probe:" every 900 frames; room_census.h). The draw hook reads the bound targets and
// viewports only in a sampled frame (probeNow, set and cleared at the frames' ends); otherwise it counts as before.
bool probeOn = false;

std::atomic<bool> probeNow{false};

std::mutex probeMutex;

acc::room::NativeProbe nativeProbe;

void probe_draw(ID3D11DeviceContext* c, UINT instances) {
    ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
    acc::room::ProbeTargetRef refs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT + 1];
    ComPtr<ID3D11Resource> holds[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT + 1];
    unsigned n = 0;
    const auto add = [&](ID3D11View* v, bool depth) {
        if (ID3D11Texture2D* t = texture_of(v, holds[n])) {
            D3D11_TEXTURE2D_DESC d{};
            t->GetDesc(&d);
            refs[n++] = {t, {d.Width, d.Height, static_cast<int>(d.Format), d.SampleDesc.Count}, depth};
        }
    };
    for (ID3D11RenderTargetView* v : rtvs)
        add(v, false);
    add(dsv, true);
    D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT nvp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    c->RSGetViewports(&nvp, vps);
    acc::room::Viewport v[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    for (UINT i = 0; i < nvp; ++i)
        v[i] = {vps[i].TopLeftX, vps[i].TopLeftY, vps[i].Width, vps[i].Height};
    {
        std::lock_guard guard(probeMutex);
        nativeProbe.draw(refs, n, v, nvp, instances);
    }
    release_all(reinterpret_cast<ID3D11View* const*>(rtvs), D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
    if (dsv)
        dsv->Release();
}

// acccpu3c: the eyes as ACC draws them (its own DLSS draws them smaller than offered): one frame in 900 (frame 450 of
// each window) the two-eye draws' viewports are counted, the most common logged with the QVFR run's cut eyes
// ([experiment] baseline_match=WxH, the launch file's) as MATCH or DIFFER: "acc baseline drawn eyes:"
std::atomic<bool> baseSizeNow{false};

std::mutex baseSizeMutex;

std::map<std::pair<int, int>, unsigned> baseSizes;

int baseMatchW = 0, baseMatchH = 0;

void baseline_size_draw(ID3D11DeviceContext* c) {
    D3D11_VIEWPORT vp{};
    UINT nvp = 1;
    c->RSGetViewports(&nvp, &vp);
    if (!nvp || vp.Width < 64 || vp.Height < 64)
        return;
    std::lock_guard guard(baseSizeMutex);
    ++baseSizes[{static_cast<int>(vp.Width + 0.5f), static_cast<int>(vp.Height + 0.5f)}];
}

void baseline_draw(ID3D11DeviceContext* c, hooks::Entry, UINT, UINT instances) {
    baseDraws.fetch_add(1, std::memory_order_relaxed);
    (instances >= 2 ? basePairs : baseOneEye).fetch_add(1, std::memory_order_relaxed);
    if (probeNow.load(std::memory_order_relaxed) && c)
        probe_draw(c, instances);
    if (instances >= 2 && c && baseSizeNow.load(std::memory_order_relaxed))
        baseline_size_draw(c);
}

void baseline_size_line() {
    std::lock_guard guard(baseSizeMutex);
    if (baseSizes.empty())
        return;
    auto best = baseSizes.begin();
    unsigned all = 0;
    for (auto it = baseSizes.begin(); it != baseSizes.end(); ++it) {
        all += it->second;
        if (it->second > best->second)
            best = it;
    }
    const int pw = best->first.first, ph = best->first.second, ew = pw / 2;  // (two-eye draws: both eyes side by side)
    const bool known = baseMatchW > 0 && baseMatchH > 0;
    const bool same = known && std::abs(ew - baseMatchW) <= std::max(2, baseMatchW / 100) &&
                      std::abs(ph - baseMatchH) <= std::max(2, baseMatchH / 100);  // (within 1%: UE rounds its render size)
    simqvfr::logf("acc baseline drawn eyes: the two-eye draws' most common viewport %dx%d (%u of %u), each eye %dx%d drawn; "
                  "the QVFR run's cut eyes %dx%d: %s",
                  pw, ph, best->second, all, ew, ph, baseMatchW, baseMatchH,
                  !known ? "no QVFR size given (baseline_match)" : same ? "MATCH" : "DIFFER (not the same pixels drawn)");
    baseSizes.clear();
}

void api_focus_baseline_config(const wchar_t* ini) {
    wchar_t m[32] = {};
    GetPrivateProfileStringW(L"experiment", L"baseline_match", L"", m, 32, ini);
    if (swscanf_s(m, L"%dx%d", &baseMatchW, &baseMatchH) != 2)
        baseMatchW = baseMatchH = 0;
}

// The probe's start line: the eye size asked and UE's scene target cvars in ACC's Engine.ini ([SystemSettings], written
// by "ACC native room probe (QVFR off).cmd": the targets kept at their largest size, the eyes drawn in their corner)
void native_probe_start_line(const wchar_t* ini) {
    const UINT scale = GetPrivateProfileIntW(L"experiment", L"baseline_eye_scale", 0, ini);
    wchar_t local[MAX_PATH] = {};
    std::wstring engine;
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH))
        engine = std::wstring(local) + L"\\AC2\\Saved\\Config\\WindowsNoEditor\\Engine.ini";
    const auto cvar = [&](const wchar_t* name) {
        wchar_t v[32] = {};
        if (!engine.empty())
            GetPrivateProfileStringW(L"SystemSettings", name, L"(not set)", v, 32, engine.c_str());
        std::string s;
        for (const wchar_t* q = v; *q; ++q)
            s += static_cast<char>(*q < 128 ? *q : L'?');
        return s;
    };
    simqvfr::logf("acc native room probe: on (baseline=1, acc_native_probe=1): one frame in 300 sampled, every draw's targets "
                  "and viewports; baseline_eye_scale=%u; ACC's Engine.ini [SystemSettings] r.SceneRenderTargetResizeMethod=%s, "
                  "r.SceneRenderTargetResizeMethodForceOverride=%s",
                  scale, cvar(L"r.SceneRenderTargetResizeMethod").c_str(),
                  cvar(L"r.SceneRenderTargetResizeMethodForceOverride").c_str());
}

void api_focus_baseline_probe(const wchar_t* ini) {
    probeOn = true;
    native_probe_start_line(ini);
}

bool api_focus_baseline_start(ID3D11Device* d) {
    ComPtr<ID3D11DeviceContext> ctx;
    d->GetImmediateContext(&ctx);
    hooks::Observers o;
    o.draw = &baseline_draw;
    using E = hooks::Entry;
    uint32_t wanted = 0;
    for (const E e : {E::kDrawIndexed, E::kDraw, E::kDrawIndexedInstanced, E::kDrawInstanced})
        wanted |= 1u << e;
    baselineOn = ctx && hooks::install(ctx.Get(), wanted, o);
    simqvfr::logf("acc baseline draws: %s (baseline=1, acc_baseline_draws=1: the game's direct draws counted, nothing else; "
                  "\"acc baseline draws:\" every 900 frames)",
                  baselineOn ? "on" : "the draw hooks couldn't be installed: off");
    return baselineOn;
}

void api_focus_baseline_frame_end() {
    if (!baselineOn)
        return;
    hooks::rescan();
    const uint64_t now = baseDraws.load(std::memory_order_relaxed);
    const uint64_t frameDraws = now - baseFrameStart;
    baseFrameStart = now;
    ++baseFrames;
    if (baseFrames > 1) {  // (the first frame end: draws since the hooks went on, not a frame)
        ++baseWindowFrames;
        baseMin = std::min(baseMin, frameDraws);
        baseMax = std::max(baseMax, frameDraws);
    }
    baseSizeNow.store(baseWindowFrames == 450, std::memory_order_relaxed);  // (the next frame: one in 900 counted)
    if (probeOn) {  // acc_native_probe: the frame from this end to the next sampled (frames 150, 450, 750, ...)
        if (probeNow.load(std::memory_order_relaxed)) {
            probeNow.store(false, std::memory_order_relaxed);
            std::lock_guard guard(probeMutex);
            nativeProbe.frame_end();
        } else if (baseFrames % 300 == 150) {
            std::lock_guard guard(probeMutex);
            nativeProbe.frame_begin();
            probeNow.store(true, std::memory_order_relaxed);
        }
    }
    if (baseWindowFrames < 900)
        return;
    if (probeOn) {
        std::lock_guard guard(probeMutex);
        log_long(nativeProbe.line(static_cast<unsigned long long>(baseFrames)));
        nativeProbe.window_reset();
    }
    const uint64_t pairs = basePairs.load(std::memory_order_relaxed), one = baseOneEye.load(std::memory_order_relaxed);
    const double n = static_cast<double>(baseWindowFrames);
    simqvfr::logf("acc baseline draws: %.1f draws a frame (%.1f two-eye: 2+ instances, %.1f one-eye; least %llu, most %llu) "
                  "over %llu frames (frame %llu); QVFR off: match with the QVFR run's \"acc rt per 1000 draws:\" game draws a "
                  "frame",
                  static_cast<double>(now - baseDrawsSeen) / n, static_cast<double>(pairs - basePairsSeen) / n,
                  static_cast<double>(one - baseOneSeen) / n, static_cast<unsigned long long>(baseMin),
                  static_cast<unsigned long long>(baseMax), static_cast<unsigned long long>(baseWindowFrames),
                  static_cast<unsigned long long>(baseFrames));
    baseline_size_line();
    baseDrawsSeen = now;
    basePairsSeen = pairs;
    baseOneSeen = one;
    baseWindowFrames = 0;
    baseMin = ~0ull;
    baseMax = 0;
}

void api_focus_baseline_stop() {
    probeNow.store(false, std::memory_order_relaxed);
    if (baselineOn)
        hooks::uninstall();
    baselineOn = false;
}

}  // namespace acc
