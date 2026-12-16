// See focus_dlaa.h.
#include "focus_dlaa.h"
#include "periphery_dlaa.h"
#include "engine/gpu_marks.h"

#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

#include "../../engine/d3d11_state_guard.h"
#include "../../engine/ngx_dlss.h"
#include "../../engine/upscaler_owner.h"
#include "../../log.h"

namespace acc {
namespace {

using Microsoft::WRL::ComPtr;
namespace ngx = simqvfr::ngx;

struct Slot {
    ngx::Feature* feature = nullptr;
    ComPtr<ID3D11Texture2D> depth, vectors, output;
    ComPtr<ID3D11UnorderedAccessView> depthUav, vectorsUav;
    bool inputs = false;     // its depth and vectors were made at least once
    bool evaluated = false;  // has a history
};

struct State {
    bool inputsTried = false, inputsOff = false;
    bool ngxTried = false, ngxOff = false;  // NGX: tried to start; given up for the session
    unsigned width = 0, height = 0, outWidth = 0, outHeight = 0;
    int preset = 0;
    DXGI_FORMAT colourFormat = DXGI_FORMAT_UNKNOWN, outFormat = DXGI_FORMAT_UNKNOWN;
    Slot slots[2];
    ComPtr<ID3D11ComputeShader> inputs;
    ComPtr<ID3D11Buffer> params;
    FocusDlaaTotals totals;
} d;

// A view's depth copied out and its motion vectors made, in one pass.
const char kInputs[] = R"(
Texture2D<float> Depth : register(t0);
Texture2D<float4> Velocity : register(t1);
RWTexture2D<float> DepthOut : register(u0);
RWTexture2D<float2> VectorsOut : register(u1);
cbuffer Params : register(b0) {
    row_major float4x4 ClipToPrevClip;
    uint2 Origin;
    uint2 Size;
    uint HasVelocity;
    uint3 Unused;
};
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= Size.x || id.y >= Size.y)
        return;
    uint2 p = id.xy + Origin;
    float depth = Depth[p];
    DepthOut[id.xy] = depth;
    float2 ndc = (id.xy + 0.5) / Size * float2(2, -2) + float2(-1, 1);
    float2 motion;  // this frame's clip position less the last frame's
    float4 encoded = HasVelocity ? Velocity[p] : 0;
    if (encoded.x > 0) {
        motion = (encoded.xy - 32767.0 / 65535.0) / (0.499 * 0.5);
    } else {
        float4 before = mul(float4(ndc, depth, 1), ClipToPrevClip);
        motion = ndc - before.xy / before.w;
    }
    VectorsOut[id.xy] = motion * float2(-0.5, 0.5) * Size;  // pixels, to where the point was (y down)
}
)";

struct Params {
    float clipToPrevClip[16];
    UINT origin[2], size[2];
    UINT hasVelocity, unused[3];
};

void ngx_off(const char* why) {
    d.ngxOff = true;
    simqvfr::logf("acc focus dlaa: no DLAA this session: %s", why);
}

bool make(ID3D11Device* device, ComPtr<ID3D11Texture2D>& t, unsigned w, unsigned h, DXGI_FORMAT format, UINT bind) {
    const D3D11_TEXTURE2D_DESC td = {w, h, 1, 1, format, {1, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0};
    t.Reset();
    return SUCCEEDED(device->CreateTexture2D(&td, nullptr, &t));
}

DXGI_FORMAT typed(DXGI_FORMAT f);
}  // namespace
DXGI_FORMAT focus_dlaa_output_format(DXGI_FORMAT colour, DXGI_FORMAT asked) {
    return typed(asked != DXGI_FORMAT_UNKNOWN ? asked : colour);
}
namespace {
DXGI_FORMAT typed(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        default: return f;
    }
}

void release_slots() {
    for (Slot& s : d.slots) {
        if (s.feature)
            ngx::release(s.feature);
        s = Slot{};
    }
}

// The input pass compiled and both views' textures at this size (any GPU). False: not makeable.
bool ensure_inputs(ID3D11Device* device, const FocusDlaaFrame& f) {
    if (d.inputsOff)
        return false;
    if (!d.inputsTried) {
        d.inputsTried = true;
        ComPtr<ID3DBlob> code, errors;
        const D3D11_BUFFER_DESC bd = {sizeof(Params), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(D3DCompile(kInputs, sizeof(kInputs) - 1, "acc_focus_dlaa_inputs", nullptr, nullptr, "main", "cs_5_0", 0, 0,
                              &code, &errors)) ||
            FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &d.inputs)) ||
            FAILED(device->CreateBuffer(&bd, nullptr, &d.params))) {
            d.inputsOff = true;
            simqvfr::log_line("acc focus dlaa: off for this session: its input pass didn't compile");
            return false;
        }
    }
    D3D11_TEXTURE2D_DESC cd{};
    f.colour->GetDesc(&cd);
    const DXGI_FORMAT format = typed(cd.Format), outFormat = focus_dlaa_output_format(cd.Format, f.outFormat);
    const unsigned ow = f.outWidth ? f.outWidth : f.width, oh = f.outHeight ? f.outHeight : f.height;
    if (d.width == f.width && d.height == f.height && d.outWidth == ow && d.outHeight == oh && d.preset == f.preset &&
        d.colourFormat == format && d.outFormat == outFormat && d.slots[0].depth && d.slots[1].depth)
        return true;
    release_slots();  // a new size, mode or preset: new features (no history)
    d.width = f.width;
    d.height = f.height;
    d.outWidth = ow;
    d.outHeight = oh;
    d.preset = f.preset;
    d.colourFormat = format;
    d.outFormat = outFormat;
    const UINT rw = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    for (Slot& s : d.slots)
        if (!make(device, s.depth, f.width, f.height, DXGI_FORMAT_R32_FLOAT, rw) ||
            !make(device, s.vectors, f.width, f.height, DXGI_FORMAT_R16G16_FLOAT, rw) ||
            !make(device, s.output, ow, oh, outFormat, rw | D3D11_BIND_RENDER_TARGET) ||
            FAILED(device->CreateUnorderedAccessView(s.depth.Get(), nullptr, &s.depthUav)) ||
            FAILED(device->CreateUnorderedAccessView(s.vectors.Get(), nullptr, &s.vectorsUav))) {
            d.inputsOff = true;
            simqvfr::log_line("acc focus dlaa: off for this session: its textures weren't made");
            release_slots();
            return false;
        }
    return true;
}

// NGX started (ours, beside the game's own) and each view's feature at this size. False: no DLAA (logged once).
bool ensure_features(ID3D11Device* device, ID3D11DeviceContext* context, const FocusDlaaFrame& f) {
    if (d.ngxOff)
        return false;
    if (!d.ngxTried) {
        d.ngxTried = true;
        if (!ngx::built_in()) {
            ngx_off("this build has no NGX SDK");
            return false;
        }
        const std::wstring data = (std::filesystem::path(simqvfr::log_directory()) / L"ngx").wstring();
        std::error_code ec;
        std::filesystem::create_directories(data, ec);
        std::string why;
        if (!simqvfr::upscaler_owner::claim(simqvfr::upscaler_owner::kDlssViews)) {  // kept: NGX stays started
            ngx_off("NGX is held by the upscaler service (a mod's) in this process");
            return false;
        }
        if (!ngx::start(device, L"", data.c_str(), why)) {
            ngx_off(why.c_str());
            return false;
        }
        d.totals.started = true;
        simqvfr::log_line("acc focus dlaa: NGX started on the game's device, beside the game's own DLSS");
    }
    for (int e = 0; e < 2; ++e) {
        Slot& s = d.slots[e];
        if (s.feature)
            continue;
        unsigned result = 0;
        LARGE_INTEGER t0, t1, hz;
        QueryPerformanceFrequency(&hz);
        QueryPerformanceCounter(&t0);
        s.feature = ngx::create(context, f.width, f.height, d.outWidth, d.outHeight, true, d.preset, result);
        QueryPerformanceCounter(&t1);
        if (!s.feature) {
            char why[96];
            std::snprintf(why, sizeof(why), "NGX refused view %d's feature at %ux%u -> %ux%u (0x%08x)", e, f.width, f.height,
                          d.outWidth, d.outHeight, result);
            ngx_off(why);
            return false;
        }
        ++d.totals.featuresMade;
        simqvfr::logf("acc focus dlaa: view %d's feature made: %s %ux%u -> %ux%u, preset %d, colour format %d, output format "
                      "%d, reversed depth (%.0f ms)", e, f.width == d.outWidth && f.height == d.outHeight ? "DLAA" : "super resolution", f.width,
                      f.height, d.outWidth, d.outHeight, d.preset, static_cast<int>(d.colourFormat), static_cast<int>(d.outFormat),
                      (t1.QuadPart - t0.QuadPart) * 1000.0 / hz.QuadPart);
        if (e == 1)
            simqvfr::logf("acc focus dlaa: nvngx_dlss.dll in use: %ls",
                          ngx::loaded_dll().empty() ? L"(none named)" : ngx::loaded_dll().c_str());
    }
    return true;
}

}  // namespace

bool focus_dlaa_run(ID3D11Device* device, ID3D11DeviceContext* context, const FocusDlaaFrame& f) {
    if (!device || !context || !f.colour || !f.depth || !f.width || !f.height)
        return false;
    PeripheryDlaaOwnScope own;  // our NGX calls past the periphery DLAA hooks (periphery_dlaa.h)
    simqvfr::StateGuard guard(context);  // the game's state back when this returns
    if (!ensure_inputs(device, f))
        return false;
    const bool features = f.evaluate && ensure_features(device, context, f);
    D3D11_TEXTURE2D_DESC dd{};
    f.depth->GetDesc(&dd);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = dd.Format == DXGI_FORMAT_R32G8X24_TYPELESS || dd.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT
                    ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS
                    : DXGI_FORMAT_R32_FLOAT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> depthSrv, velocitySrv;
    if (FAILED(device->CreateShaderResourceView(f.depth, &sd, &depthSrv)))
        return false;
    if (f.velocity)
        device->CreateShaderResourceView(f.velocity, nullptr, &velocitySrv);
    // The twins may still be bound as targets (the last scene pass): off while they are read.
    context->OMSetRenderTargets(0, nullptr, nullptr);
    bool any = false;
    for (int e = 0; e < 2; ++e) {
        const FocusDlaaFrame::View& v = f.views[e];
        Slot& s = d.slots[e];
        if (!v.valid)
            continue;
        Params p{};
        std::memcpy(p.clipToPrevClip, v.clipToPrevClip, sizeof(p.clipToPrevClip));
        p.origin[0] = v.x;
        p.size[0] = f.width;
        p.size[1] = f.height;
        p.hasVelocity = velocitySrv ? 1 : 0;
        context->UpdateSubresource(d.params.Get(), 0, nullptr, &p, 0, 0);
        ID3D11UnorderedAccessView* none[8] = {};
        ID3D11UnorderedAccessView* uavs[2] = {s.depthUav.Get(), s.vectorsUav.Get()};
        ID3D11ShaderResourceView* srvs[2] = {depthSrv.Get(), velocitySrv.Get()};
        ID3D11ShaderResourceView* noSrvs[2] = {};
        ID3D11Buffer* cb = d.params.Get();
        context->CSSetShader(d.inputs.Get(), nullptr, 0);
        context->CSSetUnorderedAccessViews(0, 8, none, nullptr);
        context->CSSetShaderResources(0, 2, srvs);
        context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
        context->CSSetConstantBuffers(0, 1, &cb);
        context->Dispatch((f.width + 7) / 8, (f.height + 7) / 8, 1);
        context->CSSetUnorderedAccessViews(0, 8, none, nullptr);
        context->CSSetShaderResources(0, 2, noSrvs);
        s.inputs = true;
        ++d.totals.inputsMade;
        any = true;
        if (!features || !s.feature)
            continue;
        ngx::Evaluation ev;
        ev.colour = f.colour;
        ev.colourX = v.x;
        ev.depth = s.depth.Get();
        ev.vectors = s.vectors.Get();
        ev.output = s.output.Get();
        ev.width = f.width;
        ev.height = f.height;
        // UE's projection jitter is (sample x 2 / width, sample x -2 / height): the sample, in pixels, is what DLSS takes.
        ev.jitterX = v.jitter[0] * f.width / 2;
        ev.jitterY = -v.jitter[1] * f.height / 2;
        ev.reset = !s.evaluated || f.reset;
        unsigned result = 0;
        simqvfr::gpu_marks::mark(context, "before our focus DLSS (view)", static_cast<uint64_t>(e));
        const bool evaluated = ngx::evaluate(context, s.feature, ev, result);
        simqvfr::gpu_marks::mark(context, "after our focus DLSS (view)", static_cast<uint64_t>(e));
        if (evaluated) {
            s.evaluated = true;
            ++d.totals.evaluations;
        } else {
            if (d.totals.failed++ == 0)
                simqvfr::logf("acc focus dlaa: view %d's evaluation failed (0x%08x)", e, result);
            if (d.totals.failed >= 32 && d.totals.evaluations == 0)
                ngx_off("32 evaluations failed and none succeeded");
        }
    }
    return any;
}

ID3D11Texture2D* focus_dlaa_output(int eye) {
    return eye >= 0 && eye < 2 && d.slots[eye].evaluated ? d.slots[eye].output.Get() : nullptr;
}

ID3D11Texture2D* focus_dlaa_vectors(int eye) {
    return eye >= 0 && eye < 2 && d.slots[eye].inputs ? d.slots[eye].vectors.Get() : nullptr;
}

void focus_dlaa_stop(ID3D11Device*) {
    // The features and textures go; NGX stays started: the game runs its own DLSS through NGX in this process, and a
    // shutdown of ours could take the game's features with it (as ACE's took ours). A later session on
    // the same device goes on with it.
    release_slots();
    d.inputs.Reset();
    d.params.Reset();
    d.inputsTried = d.inputsOff = false;
    d.width = d.height = d.outWidth = d.outHeight = 0;
}

FocusDlaaTotals focus_dlaa_totals() { return d.totals; }

DXGI_FORMAT focus_dlaa_made_output_format() { return d.slots[0].output ? d.outFormat : DXGI_FORMAT_UNKNOWN; }

}  // namespace acc
