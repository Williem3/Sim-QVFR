// ACC's API route: the per-eye pass census and the cut's trace (log only).

#include "games/acc/api_focus/eye_census.h"

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <utility>
#include <cstdint>

#include "engine/d3d11_copy_guard.h"
#include "games/acc/periphery_dlaa.h"
#include "games/acc/api_focus_trace.h"
#include "engine/gpu_marks.h"
#include "games/acc/api_focus/batch.h"
#include "games/acc/api_focus/cut_bindings.h"
#include "games/acc/api_focus/dlaa_dump.h"
#include "games/acc/api_focus/eye_reissue.h"
#include "games/acc/api_focus/eye_resample.h"
#include "games/acc/api_focus/focus_gates.h"
#include "games/acc/api_focus/pass_compare.h"
#include "games/acc/api_focus/room.h"
#include "games/acc/api_focus/tone.h"
#include "games/acc/api_focus/twins.h"

namespace acc {

namespace api_focus_impl {

// ---- The per-eye pass census (log only) ---------------------------------------------------------------------------

// Every draw and dispatch of a census frame from the base pass on: what each binds (an eye's View, other constant
// buffers holding the eye's rectangle, targets, UAVs and screen inputs by size class), for the per-eye passes' design.
// logs\acc-focus-eye-census-<frame>.txt; summary `acc api focus: eye census`.

// A development switch flipped (under `mutex`): 1 the AO resample, 2 the reflections' resample, 3 the reflection filter
// from the unfiltered tracing image.
void flip_switch(int which) {
    if (which == 2) {  // the reflections: hybrid -> the eye's image alone -> traced again in the eye's screen -> hybrid
        if (config.traceUpscale && config.traceHybrid) {
            config.traceHybrid = false;
        } else if (config.traceUpscale) {
            config.traceUpscale = false;
        } else {
            config.traceUpscale = config.traceHybrid = true;
        }
    } else {
        if (which == 3 && config.traceUpscale && config.traceHybrid) {
            // The hybrid's filter: the game's own -> our blur 6 -> 12 -> none -> the game's own.
            if (config.hybridGameFilter) {
                config.hybridGameFilter = false;
                config.reflectionBlur = 6;
            } else if (config.reflectionBlur == 0) {
                config.hybridGameFilter = true;
                config.reflectionBlur = 6;
            } else {
                config.reflectionBlur = config.reflectionBlur < 12 ? 12 : 0;
            }
        } else {
            bool* value = which == 1 ? &config.aoUpscale : which == 3 ? &config.filterFromTrace : nullptr;
            if (!value)
                return;
            *value = !*value;
        }
    }
    simqvfr::logf("acc api focus: switch %d: the hybrid reflections' filter: %s (blur %u focus pixels each way)", which,
                  config.hybridGameFilter ? "the GAME'S OWN, dispatched for the focus view" : "our blur", config.reflectionBlur);
    simqvfr::logf("acc api focus: switch %d (frame %llu): the AO from the eye's image %s; the reflections %s; the reflection "
                  "filter from the eye's %s image", which, static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)),
                  config.aoUpscale ? "ON" : "off",
                  !config.traceUpscale ? "TRACED AGAIN in the eye's screen (the old way)"
                  : config.traceHybrid ? "HYBRID (the focus view's own over the eye's image)" : "the EYE'S IMAGE alone",
                  config.filterFromTrace ? "UNFILTERED" : "filtered");
}

Census census;

// Size class of a texture against the eye pair's targets: E (their size), H (half: UE's 3464x1392), "" other.
const char* size_class(UINT w, UINT h) {
    if (std::fabs(w - eyeBuffer[0]) < 0.5f && std::fabs(h - eyeBuffer[1]) < 0.5f)
        return "E";
    if (std::fabs(2.0f * w - eyeBuffer[0]) <= 2.5f && std::fabs(2.0f * h - eyeBuffer[1]) <= 2.5f)
        return "H";
    return "";
}

void describe_resource(ID3D11View* v, std::string& out) {
    char b[96];
    if (!v) {
        out += "-";
        return;
    }
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    D3D11_RESOURCE_DIMENSION dim{};
    r->GetType(&dim);
    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
        D3D11_TEXTURE2D_DESC d{};
        static_cast<ID3D11Texture2D*>(r.Get())->GetDesc(&d);
        // The view's mip (HZB-style chains are built and read mip by mip): @n a target's/UAV's slice, v<first>+<count>
        // a shader resource's range; m<n> / a<n> the texture's mips and array size when not 1.
        char mip[48] = "";
        ComPtr<ID3D11ShaderResourceView> srv;
        ComPtr<ID3D11RenderTargetView> rtv;
        ComPtr<ID3D11UnorderedAccessView> uav;
        if (SUCCEEDED(v->QueryInterface(IID_PPV_ARGS(&srv)))) {
            D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
            srv->GetDesc(&vd);
            if (vd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D && d.MipLevels > 1)
                std::snprintf(mip, sizeof(mip), " v%u+%d", vd.Texture2D.MostDetailedMip,
                              static_cast<int>(vd.Texture2D.MipLevels));
        } else if (SUCCEEDED(v->QueryInterface(IID_PPV_ARGS(&rtv)))) {
            D3D11_RENDER_TARGET_VIEW_DESC vd{};
            rtv->GetDesc(&vd);
            if (vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D && vd.Texture2D.MipSlice)
                std::snprintf(mip, sizeof(mip), " @%u", vd.Texture2D.MipSlice);
        } else if (SUCCEEDED(v->QueryInterface(IID_PPV_ARGS(&uav)))) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC vd{};
            uav->GetDesc(&vd);
            if (vd.ViewDimension == D3D11_UAV_DIMENSION_TEXTURE2D && vd.Texture2D.MipSlice)
                std::snprintf(mip, sizeof(mip), " @%u", vd.Texture2D.MipSlice);
        }
        char shape[32] = "";
        if (d.MipLevels > 1 || d.ArraySize > 1)
            std::snprintf(shape, sizeof(shape), "%s%u%s%u", d.MipLevels > 1 ? " m" : "", d.MipLevels > 1 ? d.MipLevels : 0,
                          d.ArraySize > 1 ? " a" : "", d.ArraySize > 1 ? d.ArraySize : 0);
        std::snprintf(b, sizeof(b), "%ux%u f%d%s%s%s%s%s", d.Width, d.Height, static_cast<int>(d.Format), shape, mip,
                      d.SampleDesc.Count > 1 ? " ms" : "", *size_class(d.Width, d.Height) ? " " : "",
                      size_class(d.Width, d.Height));
    } else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
        D3D11_TEXTURE3D_DESC d{};
        static_cast<ID3D11Texture3D*>(r.Get())->GetDesc(&d);
        std::snprintf(b, sizeof(b), "3d %ux%ux%u f%d", d.Width, d.Height, d.Depth, static_cast<int>(d.Format));
    } else if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        D3D11_BUFFER_DESC d{};
        static_cast<ID3D11Buffer*>(r.Get())->GetDesc(&d);
        std::snprintf(b, sizeof(b), "buf %u", d.ByteWidth);
    } else {
        std::snprintf(b, sizeof(b), "dim %d", static_cast<int>(dim));
    }
    out += b;
}

// The eye geometry values looked for in a constant buffer's floats (and as integers).
struct GeomValue {
    double v;
    const char* name;
    bool integer;
};

std::vector<GeomValue> geom_values() {
    const double w = eyes[0].eyeSize[0], h = eyes[0].eyeSize[1], x1 = eyes[1].eyeRectMin[0], bw = eyeBuffer[0],
                 bh = eyeBuffer[1];
    std::vector<GeomValue> v = {
        {w, "W", true},          {h, "H", true},          {x1, "X1", true},          {bw, "BW", true},
        {bh, "BH", true},        {std::floor(w / 2), "W/2", true}, {std::ceil(h / 2), "H/2", true},
        {1 / bw, "1/BW", false}, {1 / bh, "1/BH", false}, {1 / w, "1/W", false},     {1 / h, "1/H", false},
        {w / bw, "W/BW", false}, {h / bh, "H/BH", false}, {(x1 + w) / bw, "(X1+W)/BW", false},
        {2 / bw, "2/BW", false}, {2 / bh, "2/BH", false}, {w / 2 / bw, "W/2BW", false}};
    // X1/BW (0.5) left out: it is everywhere. The HZB's UV factors once its size is known.
    if (hzbSize[0] && hzbSize[1]) {
        const double hw = 2.0 * hzbSize[0], hh = 2.0 * hzbSize[1];
        v.push_back({w / hw, "W/2HZB", false});
        v.push_back({h / hh, "H/2HZB", false});
        v.push_back({hw / w, "2HZB/W", false});
        v.push_back({hh / h, "2HZB/H", false});
        v.push_back({w / (2 * hw), "W/4HZB", false});  // UE's AO: HZBRemapping, half the UV factor
        v.push_back({h / (2 * hh), "H/4HZB", false});
    }
    // UE's AO again: the projection's x scale (InvTanHalfFov), the noise texture's UV scale (extent / 64).
    if (eyes[0].valid && std::fabs(eyes[0].proj[0] - 1.0f) > 1e-3f)
        v.push_back({eyes[0].proj[0], "Pxx", false});
    v.push_back({bw / 64, "BW/64", false});
    v.push_back({bh / 64, "BH/64", false});
    v.push_back({bw / 128, "BW/128", false});
    v.push_back({bh / 128, "BH/128", false});
    v.push_back({w / 64, "W/64", false});
    v.push_back({h / 64, "H/64", false});
    v.push_back({w / h, "W/H", false});
    v.push_back({bw / w, "BW/W", false});
    v.push_back({bh / h, "BH/H", false});
    v.push_back({h / (2 * bh), "H/2BH", false});
    v.push_back({(x1 + w / 2) / bw, "(X1+W/2)/BW", false});
    return v;
}

// A census frame's parameter buffers written out once each (their first floats: every value of the eye's a pass's
// own parameters hold shows, known to the value map or not). Keyed by buffer and its copy's generation.
std::unordered_map<ID3D11Buffer*, std::pair<uint64_t, unsigned>> censusDumped;

unsigned censusDumps = 0;

void dump_cb(const char* stage, int slot, ID3D11Buffer* b, std::string& out) {
    const auto s = shadows.find(b);
    if (s == shadows.end() || shadow_view(s->second) || s->second.floats.size() * 4 != buffer_bytes(b))
        return;
    char t[64];
    auto& seen = censusDumped[b];
    if (seen.second && seen.first == s->second.generation) {
        std::snprintf(t, sizeof(t), "    ~ %s%d = #%u\n", stage, slot, seen.second);
        out += t;
        return;
    }
    seen = {s->second.generation, ++censusDumps};
    std::snprintf(t, sizeof(t), "    ~ %s%d #%u:", stage, slot, censusDumps);
    out += t;
    size_t n = std::min<size_t>(s->second.floats.size(), 192);
    while (n > 0 && s->second.floats[n - 1] == 0)
        --n;
    for (size_t i = 0; i < n; ++i) {
        const float f = s->second.floats[i];
        uint32_t u;
        std::memcpy(&u, &f, 4);
        if (u != 0 && u < 0x00800000u)  // a small integer, not a float
            std::snprintf(t, sizeof(t), " i%u", u);
        else
            std::snprintf(t, sizeof(t), " %.7g", f);
        out += t;
    }
    out += "\n";
}

void describe_cb(const char* stage, int slot, ID3D11Buffer* b, std::string& out, bool& hasRect) {
    const unsigned bytes = buffer_bytes(b);
    char t[160];
    const auto s = shadows.find(b);
    if (s != shadows.end() && shadow_view(s->second)) {
        const float* rect = vec(s->second.floats, fv::kViewRectMin);
        const float* size = vec(s->second.floats, fv::kViewSizeAndInvSize);
        std::snprintf(t, sizeof(t), " %s%d:View(%g,%g %gx%g)", stage, slot, rect[0], rect[1], size[0], size[1]);
        out += t;
        return;
    }
    if (s == shadows.end() || s->second.floats.size() * 4 != bytes) {
        std::snprintf(t, sizeof(t), " %s%d:%uB?", stage, slot, bytes);
        out += t;
        ++census.unknownCbs;
        return;
    }
    std::snprintf(t, sizeof(t), " %s%d:%uB", stage, slot, bytes);
    out += t;
    const std::vector<GeomValue> values = geom_values();
    int found = 0;
    std::string hits;
    for (size_t i = 0; i < s->second.floats.size() && found < 16; ++i) {
        const float f = s->second.floats[i];
        uint32_t u;
        std::memcpy(&u, &f, 4);
        for (const GeomValue& g : values) {
            const bool asFloat = f != 0 && std::fabs(f - g.v) <= 1e-4 * std::fabs(g.v);
            const bool asInt = g.integer && u != 0 && static_cast<double>(u) == g.v;
            if (asFloat || asInt) {
                std::snprintf(t, sizeof(t), "%s%zu=%s%s", found ? "," : "[", i, g.name, asInt ? "i" : "");
                hits += t;
                ++found;
                break;
            }
        }
    }
    if (found) {
        out += hits + "]";
        hasRect = true;
    }
}

// ---- The cut's trace (development builds: the cut's census frames, Ctrl+Alt+D while cut) ----------------------------
// Each census line says whether the cut took the call (and the viewport or groups it gave it); every eye-size or
// half-size target or UAV the frame writes before ACC's DLSS is copied at ACC's first evaluation and written at the
// frame's end: logs\captures\acctrace-<frame>-<n>.raw (n in the order first written; the census line that first wrote
// it in the index acctrace-<frame>.txt). One run shows which pass leaves an eye's corner wrong.
std::string cutNote;  // the cut's decision for the draw being recorded (on_draw_before -> census_record)

struct TraceTarget {
    ComPtr<ID3D11Texture2D> texture;
    unsigned firstRecord = 0;
    ComPtr<ID3D11Texture2D> staging;
    D3D11_TEXTURE2D_DESC desc{};
};

std::vector<TraceTarget> traceTargets;

uint64_t traceFrame = 0;

bool traceCopied = false;

bool trace_frame() { return censusNow && fs.frame && (fs.frame == cutCensusAt[0] || fs.frame == cutCensusAt[1]); }

void trace_note(ID3D11View* v) {
    if (!v || !trace_frame() || traceCopied)
        return;
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    ComPtr<ID3D11Texture2D> t;
    if (FAILED(r.As(&t)))
        return;
    for (const TraceTarget& x : traceTargets)
        if (x.texture.Get() == t.Get())
            return;
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    // The eye pair's targets and their halves, quarters (UE's lower levels), and the per-eye ones (motion vectors)
    bool eyeish = false;
    for (int k = 0; k <= 2 && !eyeish; ++k) {
        const double bw = halved(eyeBuffer[0], k), bh = halved(eyeBuffer[1], k);
        const double ew = halved(eyes[0].eyeSize[0], k), eh = halved(eyes[0].eyeSize[1], k);
        eyeish = (std::fabs(d.Width - bw) < 1.5 && std::fabs(d.Height - bh) < 1.5) ||
                 (std::fabs(d.Width - ew) < 1.5 && std::fabs(d.Height - eh) < 1.5);
    }
    eyeish = eyeish || mipTwinEye.count(t.Get()) != 0;  // and the eyes' HZBs (mip 0 is copied)
    if (!eyeish || d.SampleDesc.Count != 1 || traceTargets.size() >= 40)
        return;
    traceFrame = fs.frame;
    traceTargets.push_back({t, census.records, nullptr, d});
}

// At ACC's first DLSS evaluation of a trace frame: copies (no waits here).
void trace_copy(ID3D11DeviceContext* c) {
    if (traceCopied || traceTargets.empty() || traceFrame != fs.frame)
        return;
    traceCopied = true;
    hooks::Bypass through;
    size_t bytes = 0;
    for (TraceTarget& x : traceTargets) {
        D3D11_TEXTURE2D_DESC sd = x.desc;
        const UINT bpp = format_bytes(sd.Format);
        if (!bpp)
            continue;
        bytes += static_cast<size_t>(sd.Width) * sd.Height * bpp;
        if (bytes > (900u << 20))
            break;  // (system memory: a cap)
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = 0;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        if (SUCCEEDED(device->CreateTexture2D(&sd, nullptr, &x.staging)))
            simqvfr::copy_region(c, x.staging.Get(), 0, 0, 0, 0, x.texture.Get(), 0, nullptr, "api_focus.cpp:2852");
    }
}

// At the trace frame's end: written out.
void trace_write() {
    if (!traceTargets.empty() && !traceCopied && traceFrame != fs.frame) {
        traceTargets.clear();  // its frame had no DLSS evaluation: nothing copied
        return;
    }
    if (traceTargets.empty() || !traceCopied)
        return;
    hooks::Bypass through;
    const std::wstring dir = std::wstring(simqvfr::log_directory()) + L"\\captures\\";
    std::string index;
    int n = 0;
    for (TraceTarget& x : traceTargets) {
        ++n;
        char line[160];
        std::snprintf(line, sizeof(line), "%d first written by census line %u: %ux%u format %d%s\n", n, x.firstRecord,
                      x.desc.Width, x.desc.Height, static_cast<int>(x.desc.Format), x.staging ? "" : " (not copied)");
        index += line;
        if (!x.staging)
            continue;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(context1->Map(x.staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
            const std::wstring path = dir + L"acctrace-" + std::to_wstring(traceFrame) + L"-" + std::to_wstring(n) + L".raw";
            FILE* f = nullptr;
            if (_wfopen_s(&f, path.c_str(), L"wb") == 0 && f) {
                const uint32_t head[5] = {0x57525651u, x.desc.Width, x.desc.Height, static_cast<uint32_t>(x.desc.Format),
                                          m.RowPitch};
                std::fwrite(head, sizeof(head), 1, f);
                std::fwrite(m.pData, m.RowPitch, x.desc.Height, f);
                std::fclose(f);
            }
            context1->Unmap(x.staging.Get(), 0);
        }
    }
    const std::wstring ipath = dir + L"acctrace-" + std::to_wstring(traceFrame) + L".txt";
    FILE* f = nullptr;
    if (_wfopen_s(&f, ipath.c_str(), L"wb") == 0 && f) {
        std::fwrite(index.data(), 1, index.size(), f);
        std::fclose(f);
    }
    simqvfr::logf("acc api focus: the cut's trace frame %llu: %zu targets written (index %ls)",
                  static_cast<unsigned long long>(traceFrame), traceTargets.size(), ipath.c_str());
    traceTargets.clear();
    traceCopied = false;
}

void census_record(ID3D11DeviceContext* c, const char* kind, UINT a, UINT b, UINT d, bool compute) {
    // From the prepass on (UE builds the HZB and other per-eye inputs between the prepass and the base pass).
    if (!censusNow || !(fs.prepass > 0 || fs.base > 0) || !focusW || census.lines >= 8000)
        return;
    census.frame = fs.frame;
    ++census.records;
    std::string line;
    char t[200];
    std::snprintf(t, sizeof(t), "%u %s %u %u %u |", census.records, kind, a, b, d);
    line += t;
    bool hasRect = false;
    int viewEye = -1;
    const auto cbs = [&](const char* stage, ID3D11Buffer* const (&in)[kSlots]) {
        for (int i = 0; i < kSlots; ++i)
            if (in[i]) {
                const auto s = shadows.find(in[i]);
                if (s != shadows.end() && shadow_view(s->second)) {
                    const float* rect = vec(s->second.floats, fv::kViewRectMin);
                    const float* size = vec(s->second.floats, fv::kViewSizeAndInvSize);
                    for (int e = 0; e < 2; ++e)
                        if (eyes[e].valid && std::fabs(rect[0] - eyes[e].eyeRectMin[0]) < 0.5f &&
                            std::fabs(size[0] - eyes[e].eyeSize[0]) < 0.5f && std::fabs(size[1] - eyes[e].eyeSize[1]) < 0.5f)
                            viewEye = viewEye == -1 || viewEye == e ? e : 2;  // 2: both (a two-eye draw)
                }
                describe_cb(stage, i, in[i], line, hasRect);
            }
    };
    ID3D11Buffer* vs[kSlots] = {};
    ID3D11Buffer* ps[kSlots] = {};
    ID3D11Buffer* cs[kSlots] = {};
    ID3D11ShaderResourceView* srvs[32] = {};
    bool dump = compute;  // parameter values: compute passes and draws at an eye's rectangle
    if (compute) {
        c->CSGetConstantBuffers(0, kSlots, cs);
        c->CSGetShaderResources(0, 32, srvs);
        cbs("CS", cs);
        ID3D11UnorderedAccessView* uavs[8] = {};
        c->CSGetUnorderedAccessViews(0, 8, uavs);
        line += " | uav";
        for (int i = 0; i < 8; ++i)
            if (uavs[i]) {
                std::snprintf(t, sizeof(t), " u%d:", i);
                line += t;
                describe_resource(uavs[i], line);
                trace_note(uavs[i]);
                if (line.size() >= 2 && line.compare(line.size() - 2, 2, " H") == 0)
                    ++census.half;
            }
        release_all(reinterpret_cast<ID3D11View* const*>(uavs), 8);
        ++census.compute;
    } else {
        c->VSGetConstantBuffers(0, kSlots, vs);
        c->PSGetConstantBuffers(0, kSlots, ps);
        c->PSGetShaderResources(0, 32, srvs);
        cbs("VS", vs);
        cbs("PS", ps);
        D3D11_VIEWPORT vp{};
        UINT n = 1;
        c->RSGetViewports(&n, &vp);
        std::snprintf(t, sizeof(t), " | vp %g,%g %gx%g | rt", vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height);
        line += t;
        bool halfVp = false;
        // ... and every pass after the scene (the post chain at output resolution: tone mapping, bloom).
        dump = n && fs.base > 0 && (eye_of_viewport(vp, halfVp) >= 0 || fs.lightDone);
        for (int e = 0; e < 2; ++e)
            if (n && eyes[e].valid && std::fabs(vp.TopLeftX - eyes[e].eyeRectMin[0]) < 0.5f &&
                std::fabs(vp.Width - eyes[e].eyeSize[0]) < 0.5f)
                ++census.eyeViewport[e];
        ID3D11RenderTargetView* rtvs[8] = {};
        ID3D11DepthStencilView* dsv = nullptr;
        c->OMGetRenderTargets(8, rtvs, &dsv);
        for (int i = 0; i < 8; ++i)
            if (rtvs[i]) {
                std::snprintf(t, sizeof(t), " %d:", i);
                line += t;
                describe_resource(rtvs[i], line);
                trace_note(rtvs[i]);
                if (line.size() >= 2 && line.compare(line.size() - 2, 2, " H") == 0)
                    ++census.half;
            }
        line += " ds:";
        describe_resource(dsv, line);
        release_all(reinterpret_cast<ID3D11View* const*>(rtvs), 8);
        if (dsv)
            dsv->Release();
    }
    line += " | srv";
    int eyeSrvs = 0, halfSrvs = 0, otherSrvs = 0;
    for (int i = 0; i < 32; ++i)
        if (srvs[i]) {
            std::string d2;
            describe_resource(srvs[i], d2);
            const bool e = d2.size() >= 2 && d2.compare(d2.size() - 2, 2, " E") == 0;
            const bool h = d2.size() >= 2 && d2.compare(d2.size() - 2, 2, " H") == 0;
            eyeSrvs += e;
            halfSrvs += h;
            otherSrvs += !e && !h;
            std::snprintf(t, sizeof(t), " t%d:", i);  // every input (2026-11-15 10:32: the light gate's misses read others)
            line += t + d2;
        }
    std::snprintf(t, sizeof(t), " (+%d others)", otherSrvs);
    line += t;
    release_all(reinterpret_cast<ID3D11View* const*>(srvs), 32);
    std::string dumps;
    if (dump && census.text.size() < 3u << 20)
        for (int i = 0; i < kSlots; ++i) {
            if (vs[i])
                dump_cb("VS", i, vs[i], dumps);
            if (ps[i])
                dump_cb("PS", i, ps[i], dumps);
            if (cs[i])
                dump_cb("CS", i, cs[i], dumps);
        }
    for (ID3D11Buffer* x : vs)
        if (x)
            x->Release();
    for (ID3D11Buffer* x : ps)
        if (x)
            x->Release();
    for (ID3D11Buffer* x : cs)
        if (x)
            x->Release();
    if (viewEye == 0 || viewEye == 1)
        ++census.withView[viewEye];
    if (hasRect)
        ++census.withRect;
    std::snprintf(t, sizeof(t), " | eye %s%s", viewEye == -1 ? "-" : viewEye == 2 ? "both" : viewEye == 0 ? "0" : "1",
                  hasRect ? " RECT" : "");
    line += t;
    if (!compute && trace_frame()) {  // the cut's decision for this draw
        line += " | " + (cutNote.empty() ? std::string("cut ?") : cutNote);
        cutNote.clear();
    }
    census.text += line + "\n" + dumps;
    ++census.lines;
}

void census_write() {
    if (census.text.empty())
        return;
    const std::filesystem::path path =
        std::filesystem::path(simqvfr::log_directory()) / (L"acc-focus-eye-census-" + std::to_wstring(census.frame) + L".txt");
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") == 0 && f) {
        const char* head =
            "# ACC per-eye pass census (acc api focus): every single-eye draw and dispatch of the frame from the prepass on.\n"
            "# n kind count/x instances/y start/z | constant buffers: stage+slot: View(rect size) or size, [float index="
            "eye value (i: as an integer)] (W/H the eye's size, X1 the right eye's x, BW/BH the targets') | viewport | "
            "targets (E eye pair size, H half) ds: depth | srv (eye/half-size ones) | eye: whose View it binds; RECT: "
            "another buffer holds the eye's geometry\n"
            "# ~ lines: a compute pass's, eye-rectangle draw's or post pass's parameter buffers, their first 192 floats (iN: an "
            "integer), each written once (#id; = #id: the same contents as before)\n";
        std::fwrite(head, 1, std::strlen(head), f);
        std::fwrite(census.text.data(), 1, census.text.size(), f);
        std::fclose(f);
    }
    simqvfr::logf("acc api focus: eye census frame %llu: %u single-eye draws/dispatches from the prepass on (%u compute); eye 0's "
                  "View %u, eye 1's %u; at eye 0's viewport %u, eye 1's %u; %u with the eye's geometry in another "
                  "constant buffer, %u targets/UAVs half size, %u constant buffers not seen written; in %ls",
                  static_cast<unsigned long long>(census.frame), census.records, census.compute, census.withView[0],
                  census.withView[1], census.eyeViewport[0], census.eyeViewport[1], census.withRect, census.half,
                  census.unknownCbs, path.c_str());
    ++censusesWritten;
    totals.censusRecords += census.records;
    totals.censusWithRect += census.withRect;
    census = Census{};
    censusDumped.clear();
    censusDumps = 0;
    // The other constant buffers' copies were for the census only.
    for (auto it = shadows.begin(); it != shadows.end();)
        it = shadowed_size(static_cast<unsigned>(it->second.floats.size() * 4)) ? std::next(it) : shadows.erase(it);
}

void on_dispatch(ID3D11DeviceContext* c, UINT x, UINT y, UINT z) {
    simqvfr::gpu_marks::mark(c, "before game dispatch", ++marksDispatches);
    if (state_left()) {  // (acc_rt_state_once: NGX's dispatches inside ACC's DLSS too)
        std::lock_guard guard(mutex);
        state_put_back(kSoDispatch);
    }
    if (periphery_dlaa_in_eval())
        return;  // NGX's own calls inside ACC's DLSS
    std::lock_guard guard(mutex);
    ObserverClock clock(windowObserverMs);
    drawClassNow = rt::kClassDispatch;
    new_frame_if_needed();
    if (focus_trace::on)
        focus_trace::pass_begin(c, true, x, y, z, -1);
    room_post_geometry();
    if (mvrActive)
        room_to_twins();
    flush_batch(3);
    if (fs.abOff)
        return;
    copy_dlaa_into_outputs(c);  // after ACC's DLSS for the right eye
    census_record(c, x || y || z ? "CS" : "CSind", x, y, z, true);
    if ((!fs.dlaaDone || fs.gateDue) && config.dlaa && fs.base > 0 && fs.eyeDraws + fs.eyeDispatches >= 2) {
        ID3D11UnorderedAccessView* u = nullptr;
        c->CSGetUnorderedAccessViews(0, 1, &u);
        if (past_scene(u)) {
            if (!fs.dlaaDone && focus_trace::on)
                focus_trace::scene_end(scene_end_rule(u));
            if (!fs.dlaaDone)
                run_focus_dlaa(c);
            if (fs.gateDue) {  // the game's own output-size vectors (RG16F), for the gate
                ComPtr<ID3D11Resource> hold;
                D3D11_TEXTURE2D_DESC d{};
                if (ID3D11Texture2D* t = texture_of(u, hold)) {
                    t->GetDesc(&d);
                    if (d.Format == DXGI_FORMAT_R16G16_FLOAT)
                        gameVectors = t;
                }
            }
        }
        if (u)
            u->Release();
    }
    if (fs.gateDue && !fs.lightDone) {
        ID3D11UnorderedAccessView* u = nullptr;
        c->CSGetUnorderedAccessViews(0, 1, &u);
        light_gate_if_due(u);
        if (u)
            u->Release();
    }
    reissue_eye_dispatch(c, x, y, z);
}

}  // namespace api_focus_impl

}  // namespace acc
