// ACC's API route: read-backs, texel decoding and the gates that compare focus views with the eyes.

#include "games/acc/api_focus/focus_gates.h"

#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>
#include <cstdint>

#include "engine/d3d11_copy_guard.h"
#include "dev_build.h"
#include "games/acc/api_focus_trace.h"
#include "games/acc/api_focus/batch.h"
#include "games/acc/api_focus/cut.h"
#include "games/acc/api_focus/dlaa_dump.h"

namespace acc {

namespace api_focus_impl {

// Why the last read_back / read_depth_box failed (acccpu3: the depth gate's "read-back failed" said only "multisampled
// depth?"; 122 of 127 gates failed in the 2026-12-03 run)
const char* readBackWhy = "";

// `box` of `tex` (all of it: null) through a staging texture of the box's size.
bool read_back(ID3D11Texture2D* tex, const D3D11_BOX* box, Readback& out) {
    flush_batch(4);
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    if (d.SampleDesc.Count != 1) {
        readBackWhy = "multisampled";
        return false;
    }
    D3D11_TEXTURE2D_DESC sd = d;
    sd.Width = box ? box->right - box->left : d.Width;
    sd.Height = box ? box->bottom - box->top : d.Height;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&sd, nullptr, &staging))) {
        readBackWhy = "the staging texture couldn't be made";
        return false;
    }
    if (!simqvfr::copy_region(context1, staging.Get(), 0, 0, 0, 0, tex, 0, box, "api_focus.cpp:1520")) {
        readBackWhy = "the copy was refused (out of bounds)";
        return false;
    }
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context1->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
        readBackWhy = "Map failed";
        return false;
    }
    out.rowPitch = m.RowPitch;
    out.width = sd.Width;
    out.height = sd.Height;
    out.left = box ? static_cast<int>(box->left) : 0;
    out.top = box ? static_cast<int>(box->top) : 0;
    out.format = d.Format;
    const auto* p = static_cast<const uint8_t*>(m.pData);
    out.bytes.assign(p, p + static_cast<size_t>(m.RowPitch) * sd.Height);
    context1->Unmap(staging.Get(), 0);
    return true;
}

// A depth texture can't be copied by box (Direct3D copies depth-stencil resources whole: 154 MB for UE's eye target),
// so its box goes through a compute shader that reads the depth through a shader resource view into an R32 texture of
// the box's size. The game's compute state is put back.
ComPtr<ID3D11ComputeShader> depthCopy;

ComPtr<ID3D11Buffer> depthCopyOrigin;

DXGI_FORMAT depth_srv_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

bool read_depth_box(ID3D11Texture2D* tex, const D3D11_BOX& box, Readback& out) {
    flush_batch(4);
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    const DXGI_FORMAT srvFormat = depth_srv_format(d.Format);
    if (!(d.BindFlags & D3D11_BIND_SHADER_RESOURCE) || srvFormat == DXGI_FORMAT_UNKNOWN || d.SampleDesc.Count != 1) {
        readBackWhy = !(d.BindFlags & D3D11_BIND_SHADER_RESOURCE) ? "the depth has no shader view (box copy)"
                      : d.SampleDesc.Count != 1                   ? "multisampled (box copy)"
                                                                  : "a depth format without a view format (box copy)";
        return false;
    }
    if (!depthCopy) {
        static const char kCs[] = R"(
Texture2D<float> Source : register(t0);
RWTexture2D<float> Target : register(u0);
cbuffer Origin : register(b0) { uint4 OriginAndSize; };
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x < OriginAndSize.z && id.y < OriginAndSize.w)
        Target[id.xy] = Source[id.xy + OriginAndSize.xy];
}
)";
        ComPtr<ID3DBlob> code, errors;
        if (FAILED(D3DCompile(kCs, sizeof(kCs) - 1, "acc_depth_box", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors)) ||
            FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &depthCopy)))
            return false;
        const D3D11_BUFFER_DESC bd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(device->CreateBuffer(&bd, nullptr, &depthCopyOrigin)))
            return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = srvFormat;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> srv;
    const UINT w = box.right - box.left, h = box.bottom - box.top;
    const D3D11_TEXTURE2D_DESC td = {w, h, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                     D3D11_BIND_UNORDERED_ACCESS, 0, 0};
    ComPtr<ID3D11Texture2D> target;
    ComPtr<ID3D11UnorderedAccessView> uav;
    if (FAILED(device->CreateShaderResourceView(tex, &sd, &srv)) || FAILED(device->CreateTexture2D(&td, nullptr, &target)) ||
        FAILED(device->CreateUnorderedAccessView(target.Get(), nullptr, &uav))) {
        readBackWhy = "the box copy's views couldn't be made";
        return false;
    }
    const UINT origin[4] = {box.left, box.top, w, h};
    context1->UpdateSubresource(depthCopyOrigin.Get(), 0, nullptr, origin, 0, 0);
    // The depth is the game's bound depth target here (the base pass's start): Direct3D won't read a texture bound for
    // writing, so the output targets come off around the copy and go back as they were.
    ID3D11RenderTargetView* omRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* omDsv = nullptr;
    context1->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, omRtvs, &omDsv);
    UINT omTop = 0;
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
        if (omRtvs[i])
            omTop = i + 1;
    context1->OMSetRenderTargets(0, nullptr, nullptr);
    // The game's compute state, put back after.
    ComPtr<ID3D11ComputeShader> oldCs;
    ID3D11ClassInstance* oldInstances[256] = {};
    UINT oldInstanceCount = 256;
    context1->CSGetShader(&oldCs, oldInstances, &oldInstanceCount);
    ID3D11ShaderResourceView* oldSrv = nullptr;
    ID3D11UnorderedAccessView* oldUav = nullptr;
    ID3D11Buffer* oldCb = nullptr;
    context1->CSGetShaderResources(0, 1, &oldSrv);
    context1->CSGetUnorderedAccessViews(0, 1, &oldUav);
    context1->CSGetConstantBuffers(0, 1, &oldCb);
    ID3D11ShaderResourceView* s0 = srv.Get();
    ID3D11UnorderedAccessView* u0 = uav.Get();
    ID3D11Buffer* b0 = depthCopyOrigin.Get();
    context1->CSSetShader(depthCopy.Get(), nullptr, 0);
    context1->CSSetShaderResources(0, 1, &s0);
    context1->CSSetUnorderedAccessViews(0, 1, &u0, nullptr);
    context1->CSSetConstantBuffers(0, 1, &b0);
    context1->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    context1->CSSetShaderResources(0, 1, &nullSrv);
    context1->CSSetShader(oldCs.Get(), oldInstances, oldInstanceCount);
    context1->CSSetShaderResources(0, 1, &oldSrv);
    const UINT keep = static_cast<UINT>(-1);
    context1->CSSetUnorderedAccessViews(0, 1, &oldUav, &keep);
    context1->CSSetConstantBuffers(0, 1, &oldCb);
    context1->OMSetRenderTargets(omTop, omRtvs, omDsv);
    for (ID3D11RenderTargetView* v : omRtvs)
        if (v)
            v->Release();
    if (omDsv)
        omDsv->Release();
    for (UINT i = 0; i < oldInstanceCount; ++i)
        if (oldInstances[i])
            oldInstances[i]->Release();
    if (oldSrv)
        oldSrv->Release();
    if (oldUav)
        oldUav->Release();
    if (oldCb)
        oldCb->Release();
    if (!read_back(target.Get(), nullptr, out))
        return false;
    out.left = static_cast<int>(box.left);
    out.top = static_cast<int>(box.top);
    return true;
}

float half_to_float(uint16_t h) {
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? std::ldexp(static_cast<float>(m), -24) : e == 31 ? (m ? NAN : INFINITY)
                                                                        : std::ldexp(static_cast<float>(m | 1024), static_cast<int>(e) - 25);
    return s ? -v : v;
}

float small_float(uint32_t bits, int mantissa) {  // R11G11B10's: 5 exponent bits, no sign
    const uint32_t e = bits >> mantissa, m = bits & ((1u << mantissa) - 1);
    if (e == 0)
        return std::ldexp(static_cast<float>(m), -14 - mantissa);
    if (e == 31)
        return INFINITY;
    return std::ldexp(static_cast<float>(m | (1u << mantissa)), static_cast<int>(e) - 15 - mantissa);
}

// Texture coordinates (x, y) of the texture the read-back came from.
const uint8_t* texel_at(const Readback& r, int x, int y, int bytes) {
    x -= r.left;
    y -= r.top;
    if (x < 0 || y < 0 || x >= static_cast<int>(r.width) || y >= static_cast<int>(r.height))
        return nullptr;
    return r.bytes.data() + static_cast<size_t>(y) * r.rowPitch + static_cast<size_t>(x) * bytes;
}

bool depth_at(const Readback& r, int x, int y, float& out) {
    switch (r.format) {
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_FLOAT:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                std::memcpy(&out, p, 4);
                return true;
            }
            return false;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
            if (const uint8_t* p = texel_at(r, x, y, 8)) {
                std::memcpy(&out, p, 4);
                return true;
            }
            return false;
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                uint32_t v;
                std::memcpy(&v, p, 4);
                out = static_cast<float>(v & 0xFFFFFF) / 16777215.0f;
                return true;
            }
            return false;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM:
            if (const uint8_t* p = texel_at(r, x, y, 2)) {
                uint16_t v;
                std::memcpy(&v, p, 2);
                out = v / 65535.0f;
                return true;
            }
            return false;
        default:
            return false;
    }
}

bool colour_supported(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_TYPELESS:
            return true;
        default:
            return false;
    }
}

bool colour_at(const Readback& r, int x, int y, float (&c)[4]) {
    c[0] = c[1] = c[2] = 0;
    c[3] = 1;
    const auto u16 = [](const uint8_t* p, int i) {
        uint16_t v;
        std::memcpy(&v, p + 2 * i, 2);
        return v;
    };
    switch (r.format) {
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            if (const uint8_t* p = texel_at(r, x, y, 8)) {
                for (int i = 0; i < 4; ++i)
                    c[i] = half_to_float(u16(p, i));
                return true;
            }
            return false;
        case DXGI_FORMAT_R16G16B16A16_UNORM:
            if (const uint8_t* p = texel_at(r, x, y, 8)) {
                for (int i = 0; i < 4; ++i)
                    c[i] = u16(p, i) / 65535.0f;
                return true;
            }
            return false;
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
            if (const uint8_t* p = texel_at(r, x, y, 16)) {
                std::memcpy(c, p, 16);
                return true;
            }
            return false;
        case DXGI_FORMAT_R16G16_TYPELESS:
        case DXGI_FORMAT_R16G16_FLOAT:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                c[0] = half_to_float(u16(p, 0));
                c[1] = half_to_float(u16(p, 1));
                return true;
            }
            return false;
        case DXGI_FORMAT_R16G16_UNORM:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                c[0] = u16(p, 0) / 65535.0f;
                c[1] = u16(p, 1) / 65535.0f;
                return true;
            }
            return false;
        case DXGI_FORMAT_R32_FLOAT:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                std::memcpy(c, p, 4);
                return true;
            }
            return false;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                uint32_t v;
                std::memcpy(&v, p, 4);
                c[0] = (v & 1023) / 1023.0f;
                c[1] = ((v >> 10) & 1023) / 1023.0f;
                c[2] = ((v >> 20) & 1023) / 1023.0f;
                c[3] = (v >> 30) / 3.0f;
                return true;
            }
            return false;
        case DXGI_FORMAT_R11G11B10_FLOAT:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                uint32_t v;
                std::memcpy(&v, p, 4);
                c[0] = small_float(v & 2047, 6);
                c[1] = small_float((v >> 11) & 2047, 6);
                c[2] = small_float(v >> 22, 5);
                return true;
            }
            return false;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                for (int i = 0; i < 4; ++i)
                    c[i] = p[i] / 255.0f;
                return true;
            }
            return false;
        case DXGI_FORMAT_R8G8_UNORM:
            if (const uint8_t* p = texel_at(r, x, y, 2)) {
                c[0] = p[0] / 255.0f;
                c[1] = p[1] / 255.0f;
                return true;
            }
            return false;
        case DXGI_FORMAT_R8_UNORM:
            if (const uint8_t* p = texel_at(r, x, y, 1)) {
                c[0] = p[0] / 255.0f;
                return true;
            }
            return false;
        default:
            return false;
    }
}

// ---- Gates ---------------------------------------------------------------------------------------------------------

// The eye texel seen at focus pixel (x, y) of eye `e` (the NoAA clip remap backwards).
void eye_texel(int e, double x, double y, int& ex, int& ey) {
    const EyeFocus& ef = eyes[e];
    const double nfx = (x + 0.5) / focusW * 2 - 1, nfy = 1 - (y + 0.5) / focusH * 2;
    const double nex = (nfx - ef.now.b) / ef.now.a, ney = (nfy - ef.now.d) / ef.now.c;
    // The room's cut draws each eye at its output size in its targets' corner (eye 0 at 0, eye 1 at cutW + gap): the
    // dump's comparisons read the eye there, not at the View's rectangle (2026-11-26: every pass "differed" at 175%).
    if (roomScale > 1.001 && cutW > 0 && cutH > 0 && cutW < ef.eyeSize[0] - 0.5f) {
        ex = static_cast<int>(std::floor((e ? cutW + cutGap : 0) + (nex + 1) / 2 * cutW));
        ey = static_cast<int>(std::floor((1 - ney) / 2 * cutH));
        return;
    }
    ex = static_cast<int>(std::floor(ef.eyeRectMin[0] + (nex + 1) / 2 * ef.eyeSize[0]));
    ey = static_cast<int>(std::floor(ef.eyeRectMin[1] + (1 - ney) / 2 * ef.eyeSize[1]));
}

// The box of an eye texture covering eye `e`'s focus box, with a margin for the alignment search.
D3D11_BOX eye_box(int e, ID3D11Texture2D* tex) {
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    int x0, y0, x1, y1;
    eye_texel(e, -0.5, -0.5, x0, y0);
    eye_texel(e, focusW - 0.5, focusH - 0.5, x1, y1);
    const int m = 4;
    D3D11_BOX b{};
    b.left = static_cast<UINT>(std::clamp(std::min(x0, x1) - m, 0, static_cast<int>(d.Width) - 1));
    b.right = static_cast<UINT>(std::clamp(std::max(x0, x1) + m, static_cast<int>(b.left) + 1, static_cast<int>(d.Width)));
    b.top = static_cast<UINT>(std::clamp(std::min(y0, y1) - m, 0, static_cast<int>(d.Height) - 1));
    b.bottom = static_cast<UINT>(std::clamp(std::max(y0, y1) + m, static_cast<int>(b.top) + 1, static_cast<int>(d.Height)));
    b.back = 1;
    return b;
}

int focus_x0(int e) { return e == 0 ? 0 : focusW + kGap; }

uint8_t grey(float d) {  // depth (reversed Z) as grey, log scale from 1e-4 (far) to 1 (near); sky black
    if (!(d > 0))
        return 0;
    const double g = (std::log10(d) + 4.0) / 4.0;
    return static_cast<uint8_t>(std::clamp(g, 0.02, 1.0) * 255);
}

uint8_t tone(float v) {  // a colour channel for an image: floats tone-mapped
    if (!(v > 0))
        return 0;
    return static_cast<uint8_t>(std::clamp(v / (1 + v) * 2, 0.0f, 1.0f) * 255);
}

std::wstring captures_path(const std::wstring& name) {
    const std::filesystem::path dir = std::filesystem::path(simqvfr::log_directory()) / L"captures";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return (dir / name).wstring();
}

FrameState fs;

bool frame_ab_off() { return fs.abOff; }

// Levels 5-8 leave out more and more around the draws; 9 is everything on, the two-eye draws interleaved (run 7's
// windows of 9 were taken for levels by >= and left everything out, 2026-11-16).
bool ab_skips(int part) { return fs.abSkip == part || (fs.abSkip >= 5 && fs.abSkip <= 8); }

bool ab_no_uploads() { return fs.abSkip >= 6 && fs.abSkip <= 8; }

bool ab_no_targets() { return fs.abSkip == 7 || fs.abSkip == 8; }

bool ab_no_binds() { return fs.abSkip == 8; }

// This frame's focus scene colour and velocity (our twins): the focus views' DLAA takes them at the scene's end.
ComPtr<ID3D11Texture2D> frameColourTwin, frameVelocityTwin;

// The settings resilience fixes (api_focus_trace.inl), as in effect now: [experiment] acc_scene_colour_any_format and
// acc_tone_any_final_format, flipped together by acc_settings_ab_seconds. frameScene: the game's texture the base pass
// drew as its target 0 this frame (scene colour by identity, whatever its float format; any DLAA setting).
std::atomic<bool> fixSceneAny{true}, fixToneAny{true};

ComPtr<ID3D11Resource> frameScene;

bool is_frame_scene(ID3D11View* v) {
    if (!v || !frameScene)
        return false;
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    return r.Get() == frameScene.Get();
}

ComPtr<ID3D11Texture2D> gameVectors;  // a gate frame's: the game's own vectors at output size, as last written

uint64_t windowDlaaRuns = 0;

double windowDlaaMs = 0;

int dlaaImages[2] = {0, 0};

uint64_t previousPrepass = 0, previousBase = 0, previousVelocity = 0;

uint64_t windowFrames = 0, windowPrepass = 0, windowBase = 0, windowNoView = 0, windowNoTwin = 0, windowOtherDepth = 0,
         windowSrvs = 0, windowVelocity = 0, windowTranslucent = 0, windowEyeDraws = 0, windowEyeDispatches = 0,
         windowEyeSkipped = 0, windowCbsRewritten = 0;

double windowMs = 0;

unsigned skyGates = 0;

int depthImages[2] = {0, 0}, targetImages[8] = {}, wholeEyeImages[2] = {0, 0};

ComPtr<ID3D11Texture2D> eyeDepth, twinDepth;  // this gate frame's

ComPtr<ID3D11Texture2D> eyeTargets[8], twinTargets[8];

ComPtr<ID3D11Texture2D> eyeVelocity, twinVelocity;  // this gate frame's

int velocityImages[2] = {0, 0};

std::vector<StageTarget> stageTargets;

uint64_t extraGates[2] = {~0ull, ~0ull};  // development builds: gates after a new size (new_frame's remake); with

                                          // acc_settings_trace any build: a capture's two (api_focus_trace.inl)
// acccpu3c: a gate's diagnostics (read-backs, the trail, crops) skipped when the video memory is past
// acc_rt_gate_vram_cap% of the budget or the last gate frame took over acc_rt_gate_max_ms ("acc api focus: gate skipped:")
// The GPU's local video memory now (DXGI): false when it can't be read
bool video_memory(uint64_t& used, uint64_t& budget) {
    static ComPtr<IDXGIAdapter3> adapter3;
    static bool tried = false;
    if (!tried && device) {
        tried = true;
        ComPtr<IDXGIDevice> dd;
        ComPtr<IDXGIAdapter> ad;
        if (SUCCEEDED(device.As(&dd)) && SUCCEEDED(dd->GetAdapter(&ad)))
            ad.As(&adapter3);
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (!adapter3 || FAILED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) || !info.Budget)
        return false;
    used = info.CurrentUsage;
    budget = info.Budget;
    return true;
}

bool gate_guard_ok(uint64_t f) {
    double pct = -1;
    uint64_t used = 0, budget = 0;
    if (video_memory(used, budget))
        pct = 100.0 * static_cast<double>(used) / static_cast<double>(budget);
    const bool vram = rtGateVramCap > 0 && pct > rtGateVramCap;
    const bool slow = rtGateMaxMs > 0 && lastGateMs > rtGateMaxMs;
    if (!vram && !slow)
        return true;
    if (gateSkips++ < 60)
        simqvfr::logf("acc api focus: gate skipped: frame %llu (video memory %.0f%% of the budget, cap %d%%; the last gate frame "
                      "%.0f ms, cap %d ms)",
                      static_cast<unsigned long long>(f), pct, rtGateVramCap, lastGateMs, rtGateMaxMs);
    lastGateMs = 0;  // (the next gate tries again)
    return false;
}

// acccpu4: the video memory QVFR's room needs at these targets, against the GPU's budget. acccpu3b/3c measured about
// 210 bytes for each pixel of ACC's eye-pair targets with QVFR on (its ~60 scene targets at that size, our twins and
// copies): 8304x3336 took 12.3 GB where QVFR off at 2776x1112 took 7.2 GB, and above ~90% of the budget the game
// froze for 0.4-0.8 s every few seconds. Told once a launch ("acc api focus: video memory:"); nothing is changed.
void vram_estimate_line(double w, double h) {
    static double lastW = 0, lastH = 0;
    if (w == lastW && h == lastH)
        return;
    lastW = w;
    lastH = h;
    const double needMb = w * h * 210.0 / (1024.0 * 1024.0);
    uint64_t used = 0, budget = 0;
    if (!video_memory(used, budget)) {
        simqvfr::logf("acc api focus: video memory: the eye pair's targets %gx%g need about %.0f MB with QVFR (the budget "
                      "unknown)", w, h, needMb);
        return;
    }
    const double budgetMb = static_cast<double>(budget) / (1024.0 * 1024.0), usedMb = static_cast<double>(used) / (1024.0 * 1024.0);
    const bool tight = needMb > 0.6 * budgetMb || usedMb > 0.8 * budgetMb;
    simqvfr::logf("acc api focus: video memory: the eye pair's targets %gx%g (%.1f M pixels) need about %.0f MB with QVFR (about "
                  "210 B a pixel); %.0f MB in use of a %.0f MB budget now: %s",
                  w, h, w * h / 1e6, needMb, usedMb, budgetMb,
                  tight ? "TIGHT: past about 90% of the budget ACC stalls; a lower periphery (the targets scale with its "
                          "square) or a lower focus density uses less"
                        : "fits");
}

bool is_gate_frame(uint64_t f) {
    if ((simqvfr::kDevBuild || focus_trace::on) && (f == extraGates[0] || f == extraGates[1]))
        return true;
    return gatesTaken < config.gateSamples && f >= config.gateFirst && (f - config.gateFirst) % config.gateEvery == 0;
}

// A dump frame's pose check (development builds: Ctrl+Alt+D, pressed while the head MOVES): is the focus view drawn
// from the same head pose as its eye? At the base pass's start the focus view's depth is compared with the eye's depth
// moved about by up to 24 eye pixels each way. A focus view drawn from an older pose than its eye (a View buffer of
// ours behind the game's) agrees best at an offset that grows with the head's speed, and at none with the head still
// (a double image inside the fovea that settles: 2026-11-23, "the focus area or the periphery lags behind").
uint64_t poseCheckFrame = ~0ull;

void dump_pose_check() {
    Readback focusR;
    if (!eyeDepth || !twinDepth || !read_back(twinDepth.Get(), nullptr, focusR)) {
        simqvfr::log_line("acc api focus: dump pose check: the focus depth couldn't be read");
        return;
    }
    constexpr int kReach = 24;
    for (int e = 0; e < 2; ++e) {
        if (!eyes[e].valid)
            continue;
        D3D11_TEXTURE2D_DESC d{};
        eyeDepth->GetDesc(&d);
        const EyeFocus& ef = eyes[e];
        float dmin[2], dsize[2];  // the eye where it is drawn (R2's cut: its corner, not its View's rectangle)
        drawn_eye(e, dmin, dsize);
        D3D11_BOX box{};
        box.left = static_cast<UINT>(std::clamp(static_cast<int>(dmin[0]), 0, static_cast<int>(d.Width) - 1));
        box.top = static_cast<UINT>(std::clamp(static_cast<int>(dmin[1]), 0, static_cast<int>(d.Height) - 1));
        box.right = static_cast<UINT>(std::clamp(static_cast<int>(dmin[0] + dsize[0]), static_cast<int>(box.left) + 1,
                                                 static_cast<int>(d.Width)));
        box.bottom = static_cast<UINT>(std::clamp(static_cast<int>(dmin[1] + dsize[1]), static_cast<int>(box.top) + 1,
                                                  static_cast<int>(d.Height)));
        box.front = 0;
        box.back = 1;
        Readback eyeR;
        if (!read_depth_box(eyeDepth.Get(), box, eyeR)) {
            simqvfr::logf("acc api focus: dump pose check eye %d: the eye depth couldn't be read", e);
            continue;
        }
        // The focus view's points once: its depth and the eye texel under it.
        struct Point {
            float depth;
            int ex, ey;
        };
        std::vector<Point> points;
        for (int y = 4; y < focusH - 4; y += 8)
            for (int x = 4; x < focusW - 4; x += 8) {
                Point p{};
                if (!depth_at(focusR, focus_x0(e) + x, y, p.depth))
                    continue;
                eye_texel(e, x, y, p.ex, p.ey);
                points.push_back(p);
            }
        int bestDx = 0, bestDy = 0;
        double best = -1, at0 = 0;
        for (int dy = -kReach; dy <= kReach; ++dy)
            for (int dx = -kReach; dx <= kReach; ++dx) {
                uint64_t n = 0, agree = 0;
                for (const Point& p : points) {
                    float de = 0;
                    if (!depth_at(eyeR, p.ex + dx, p.ey + dy, de))
                        continue;
                    ++n;
                    const bool fSky = !(p.depth > 0), eSky = !(de > 0);
                    agree += (fSky && eSky) || (!fSky && !eSky && std::fabs(p.depth - de) <= 0.02f * std::max(p.depth, de)) ? 1 : 0;
                }
                const double share = n >= points.size() / 2 ? static_cast<double>(agree) / static_cast<double>(n) : 0;
                if (dx == 0 && dy == 0)
                    at0 = share;
                if (share > best + 1e-9 || (std::fabs(share - best) <= 1e-9 && dx == 0 && dy == 0)) {
                    best = share;
                    bestDx = dx;
                    bestDy = dy;
                }
            }
        totals.lastPoseBest[e][0] = bestDx;
        totals.lastPoseBest[e][1] = bestDy;
        const double density = focusW / (ef.eyeSize[0] / ef.now.a);  // focus pixels per eye pixel
        simqvfr::logf("acc api focus: dump pose check frame %llu eye %d: the focus view's depth agrees with the eye's at %.2f%% "
                      "of %zu points as drawn, best %.2f%% with the eye moved %d,%d eye pixels (%.0f,%.0f focus pixels)%s",
                      static_cast<unsigned long long>(fs.frame), e, at0 * 100, points.size(), best * 100, bestDx, bestDy,
                      bestDx * density, bestDy * density,
                      (bestDx || bestDy) && best > at0 + 0.01 ? "  <-- the focus view is NOT at the eye's pose" : "");
    }
    ++totals.poseChecks;
}

// At the base pass's start: the twin's depth against the eye's. False: skipped (menus, loading) or failed.
unsigned depthReadFails = 0;

bool depth_gate() {
    Readback focusR;
    // (acccpu3: why it failed, and the twin's depth by box through a shader view when the copy can't be made)
    const char* why = !eyeDepth ? "no eye depth this frame" : !twinDepth ? "the eye depth has no twin" : nullptr;
    bool read = !why && read_back(twinDepth.Get(), nullptr, focusR);
    if (!why && !read) {
        why = readBackWhy;
        D3D11_TEXTURE2D_DESC td{};
        twinDepth->GetDesc(&td);
        const D3D11_BOX whole = {0, 0, 0, td.Width, td.Height, 1};
        read = read_depth_box(twinDepth.Get(), whole, focusR);
        if (depthReadFails < 6 || depthReadFails % 20 == 0) {
            D3D11_TEXTURE2D_DESC ed{};
            eyeDepth->GetDesc(&ed);
            simqvfr::logf("acc api focus: depth gate frame %llu: the twin depth's copy failed (%s; twin %ux%u format %d, %u "
                          "samples, bind 0x%x; the eye depth %ux%u format %d); through a shader view by box: %s%s",
                          static_cast<unsigned long long>(fs.frame), why, td.Width, td.Height, static_cast<int>(td.Format),
                          td.SampleDesc.Count, td.BindFlags, ed.Width, ed.Height, static_cast<int>(ed.Format),
                          read ? "read" : "failed too, ", read ? "" : readBackWhy);
        }
        ++depthReadFails;
    }
    if (!read) {
        simqvfr::logf("acc api focus: depth gate: read-back failed (%s)", why ? why : readBackWhy);
        return false;
    }
    {
        uint64_t n = 0, sky = 0;
        for (int e = 0; e < 2; ++e)
            for (int y = 2; y < focusH - 2; y += 16)
                for (int x = 2; x < focusW - 2; x += 16) {
                    float df = 0;
                    if (!depth_at(focusR, focus_x0(e) + x, y, df))
                        continue;
                    ++n;
                    sky += df > 0 ? 0 : 1;
                }
        if (!n || sky * 10 >= n * 9) {
            fs.depthSky = true;
            if (skyGates++ % 20 == 0)
                simqvfr::logf("acc api focus: depth gate skipped at frame %llu: the focus boxes are %.0f%% empty (menus or "
                              "loading); %u skipped so far",
                              static_cast<unsigned long long>(fs.frame), n ? 100.0 * sky / n : 100.0, skyGates);
            return false;
        }
    }
    ++gatesTaken;
    ++totals.gates;
    for (int e = 0; e < 2; ++e) {
        if (!eyes[e].valid)
            continue;
        const D3D11_BOX box = eye_box(e, eyeDepth.Get());
        Readback eyeR;
        if (!read_depth_box(eyeDepth.Get(), box, eyeR)) {
            simqvfr::logf("acc api focus: depth gate eye %d: the eye depth's box couldn't be read", e);
            continue;
        }
        int best = -1, bestDx = 0, bestDy = 0;
        double agree0 = 0;
        uint64_t skyBoth = 0, focusOnly = 0, eyeOnly = 0, apart = 0, n0 = 0;
        uint64_t bandN[rt::kBandCount] = {}, bandAgree[rt::kBandCount] = {};  // (at 0,0, by the eye's depth)
        const double nearCm = eyes[e].proj[14];
        for (int dy = -2; dy <= 2; ++dy)
            for (int dx = -2; dx <= 2; ++dx) {
                uint64_t n = 0, agree = 0;
                for (int y = 2; y < focusH - 2; y += 4)
                    for (int x = 2; x < focusW - 2; x += 4) {
                        int ex, ey;
                        eye_texel(e, x, y, ex, ey);
                        float df = 0, de = 0;
                        if (!depth_at(focusR, focus_x0(e) + x, y, df) || !depth_at(eyeR, ex + dx, ey + dy, de))
                            continue;
                        ++n;
                        const bool fs0 = !(df > 0), es0 = !(de > 0);
                        bool ok = false;
                        if (fs0 && es0) {
                            ++agree;
                            ok = true;
                            if (dx == 0 && dy == 0)
                                ++skyBoth;
                        } else if (!fs0 && !es0 && std::fabs(df - de) <= 0.02 * std::max(df, de)) {
                            ++agree;
                            ok = true;
                        } else if (dx == 0 && dy == 0) {
                            ++(fs0 ? eyeOnly : es0 ? focusOnly : apart);
                        }
                        if (dx == 0 && dy == 0) {
                            const int band = rt::depth_band(de, nearCm);
                            ++bandN[band];
                            bandAgree[band] += ok ? 1 : 0;
                        }
                    }
                const int pct = n ? static_cast<int>(agree * 10000 / n) : 0;
                if (dx == 0 && dy == 0) {
                    agree0 = n ? static_cast<double>(agree) / n : 0;
                    n0 = n;
                }
                if (pct > best || (pct == best && dx == 0 && dy == 0)) {  // ties: no offset
                    best = pct;
                    bestDx = dx;
                    bestDy = dy;
                }
            }
        totals.lastAgree[e] = agree0;
        {
            const EyeFocus& ef = eyes[e];
            simqvfr::logf("acc api focus: depth gate %u eye %d used: remap a %.5f b %.5f c %.5f d %.5f, the eye at %g,%g "
                          "%gx%g, its box %u,%u-%u,%u of the eye depth",
                          gatesTaken, e, ef.now.a, ef.now.b, ef.now.c, ef.now.d, ef.eyeRectMin[0], ef.eyeRectMin[1],
                          ef.eyeSize[0], ef.eyeSize[1], box.left, box.top, box.right, box.bottom);
            simqvfr::logf("acc api focus: depth gate %u eye %d: its projection %.4f %.4f %.4f %.4f (xx yy zx zy); since "
                          "the last gate %u later Views of this eye with another projection or rect, in %u frames%s",
                          gatesTaken, e, ef.proj[0], ef.proj[5], ef.proj[8], ef.proj[9], ef.others, ef.otherFrames,
                          ef.others ? "" : " (none)");
            if (ef.others)
                simqvfr::logf("acc api focus: depth gate %u eye %d: the last other View at %g,%g %gx%g, buffer %gx%g, "
                              "projection %.4f %.4f %.4f %.4f",
                              gatesTaken, e, ef.otherRect[0], ef.otherRect[1], ef.otherSize[0], ef.otherSize[1],
                              ef.otherBuffer[0], ef.otherBuffer[1], ef.otherProj[0], ef.otherProj[1], ef.otherProj[2],
                              ef.otherProj[3]);
            eyes[e].others = eyes[e].otherFrames = 0;
        }
        // A failing eye: its whole depth as the eye depth holds it, quarter size, the box outlined in red: where the
        // gate looked (2026-11-15 09:05: eye 0 failing in gates 3-6, the box's eye panel a near surface).
        if (config.gateImages && agree0 < 0.5 && wholeEyeImages[e] < 1) {
            ++wholeEyeImages[e];
            const EyeFocus& ef = eyes[e];
            D3D11_TEXTURE2D_DESC dd{};
            eyeDepth->GetDesc(&dd);
            D3D11_BOX whole{};
            whole.left = static_cast<UINT>(ef.eyeRectMin[0]);
            whole.top = static_cast<UINT>(ef.eyeRectMin[1]);
            whole.right = std::min(dd.Width, static_cast<UINT>(ef.eyeRectMin[0] + ef.eyeSize[0]));
            whole.bottom = std::min(dd.Height, static_cast<UINT>(ef.eyeRectMin[1] + ef.eyeSize[1]));
            whole.back = 1;
            Readback all;
            if (read_depth_box(eyeDepth.Get(), whole, all)) {
                const int w = static_cast<int>(all.width) / 4, h = static_cast<int>(all.height) / 4;
                std::vector<uint8_t> img(static_cast<size_t>(w) * h * 4, 255);
                for (int y = 0; y < h; ++y)
                    for (int x = 0; x < w; ++x) {
                        float d = 0;
                        depth_at(all, all.left + x * 4, all.top + y * 4, d);
                        const int tx = all.left + x * 4, ty = all.top + y * 4;
                        const bool edge = (std::abs(tx - static_cast<int>(box.left)) < 4 || std::abs(tx - static_cast<int>(box.right)) < 4) &&
                                              ty >= static_cast<int>(box.top) && ty <= static_cast<int>(box.bottom) ||
                                          (std::abs(ty - static_cast<int>(box.top)) < 4 || std::abs(ty - static_cast<int>(box.bottom)) < 4) &&
                                              tx >= static_cast<int>(box.left) && tx <= static_cast<int>(box.right);
                        uint8_t* o = &img[(static_cast<size_t>(y) * w + x) * 4];
                        o[0] = edge ? 0 : grey(d);
                        o[1] = edge ? 0 : grey(d);
                        o[2] = edge ? 255 : grey(d);
                        o[3] = 255;
                    }
                const std::wstring path = captures_path(L"acc-focus-depth-gate" + std::to_wstring(gatesTaken) + L"-eye" +
                                                        std::to_wstring(e) + L"-whole.png");
                if (simqvfr::write_png_bgra(path, img, static_cast<unsigned>(w), static_cast<unsigned>(h)))
                    simqvfr::logf("acc api focus: depth gate %u eye %d: the eye's whole depth (quarter size, the box in red) "
                                  "in %ls",
                                  gatesTaken, e, path.c_str());
            }
        }
        totals.lastBest[e][0] = bestDx;
        totals.lastBest[e][1] = bestDy;
        simqvfr::logf("acc api focus: depth gate %u frame %llu eye %d: %.2f%% of %llu points agree at 0,0 (best %.2f%% at "
                      "%d,%d eye px); sky in both %.1f%%, depth only in the focus %.2f%%, only in the eye %.2f%%, in both "
                      "but more than 2%% apart %.2f%%",
                      gatesTaken, static_cast<unsigned long long>(fs.frame), e, agree0 * 100,
                      static_cast<unsigned long long>(n0), best / 100.0, bestDx, bestDy, n0 ? 100.0 * skyBoth / n0 : 0.0,
                      n0 ? 100.0 * focusOnly / n0 : 0.0, n0 ? 100.0 * eyeOnly / n0 : 0.0, n0 ? 100.0 * apart / n0 : 0.0);
        rt_gate_note(0, agree0);
        {  // acccpu3: by depth band (the eye's depth at the point): where the depths that differ are
            RtGateTally& t = rtGates[rt5_slot()];
            std::string bands;
            for (int bd = 0; bd < rt::kBandCount; ++bd) {
                t.depthBandN[bd] += bandN[bd];
                t.depthBandAgree[bd] += bandAgree[bd];
                char part[80];
                std::snprintf(part, sizeof(part), "%s%s %.2f%% of %llu", bd ? ", " : "", rt::depth_band_name(bd),
                              bandN[bd] ? 100.0 * static_cast<double>(bandAgree[bd]) / static_cast<double>(bandN[bd]) : 0.0,
                              static_cast<unsigned long long>(bandN[bd]));
                bands += part;
            }
            simqvfr::logf("acc api focus: depth gate %u eye %d by depth band (near < 1.5 m, mid < 30 m, far, sky; agree at 0,0): "
                          "%s", gatesTaken, e, bands.c_str());
        }
        if (agree0 < 0.99 && depthImages[e] < 3) {
            ++depthImages[e];
            char what[64];
            std::snprintf(what, sizeof(what), "depth gate %u eye %d", gatesTaken, e);
            save_panels(L"acc-focus-depth-gate" + std::to_wstring(gatesTaken) + L"-eye" + std::to_wstring(e) + L".png", what,
                        agree0, [&](int x, int y, uint8_t (&px)[3][3]) {
                            int ex, ey;
                            eye_texel(e, x, y, ex, ey);
                            float df = 0, de = 0;
                            depth_at(focusR, focus_x0(e) + x, y, df);
                            depth_at(eyeR, ex, ey, de);
                            for (int c = 0; c < 3; ++c) {
                                px[0][c] = grey(df);
                                px[1][c] = grey(de);
                            }
                            const bool fs0 = !(df > 0), es0 = !(de > 0);
                            const uint8_t base = static_cast<uint8_t>(grey(de) / 3);
                            const bool same = fs0 == es0 && (fs0 || std::fabs(df - de) <= 0.02 * std::max(df, de));
                            if (same) {
                                px[2][0] = px[2][1] = px[2][2] = base;
                            } else if (es0) {
                                px[2][0] = 255, px[2][1] = 0, px[2][2] = 0;  // only in the focus: red
                            } else if (fs0) {
                                px[2][0] = 0, px[2][1] = 0, px[2][2] = 255;  // only in the eye: blue
                            } else {
                                px[2][0] = 255, px[2][1] = 220, px[2][2] = 0;  // apart: yellow
                            }
                        });
        }
    }
    return true;
}

// acccpu3b: a booked target's twin looked up again at the gate. With MVR the base pass is booked at its MVR draw, before
// the twins exist (the scene colour's is made by the first per-eye lighting redraw into it): the 2026-12-03 run's light
// gates all said "the scene colour has no twin". Returns how many it found now.
int twins_refresh() {
    int found = 0;
    for (int i = 0; i < 8; ++i)
        if (eyeTargets[i] && !twinTargets[i]) {
            const auto it = twinTextures.find(eyeTargets[i].Get());
            if (it != twinTextures.end() && it->second.texture) {
                twinTargets[i] = it->second.texture;
                ++found;
            }
        }
    return found;
}

// At the base pass's end: each GBuffer target's twin against the eye's at the same points.
void gbuffer_gate() {
    ++totals.gbufferGates;
    twins_refresh();
    int compared = 0;
    for (int t = 0; t < 8; ++t) {
        if (!eyeTargets[t] || !twinTargets[t])
            continue;
        D3D11_TEXTURE2D_DESC d{};
        eyeTargets[t]->GetDesc(&d);
        if (!colour_supported(d.Format)) {
            simqvfr::logf("acc api focus: gbuffer gate %u target %d: format %d not compared", gatesTaken, t,
                          static_cast<int>(d.Format));
            continue;
        }
        Readback focusR;
        if (!read_back(twinTargets[t].Get(), nullptr, focusR))
            continue;
        ++compared;
        double agreeEye[2] = {0, 0};
        for (int e = 0; e < 2; ++e) {
            if (!eyes[e].valid)
                continue;
            const D3D11_BOX box = eye_box(e, eyeTargets[t].Get());
            Readback eyeR;
            if (!read_back(eyeTargets[t].Get(), &box, eyeR))
                continue;
            uint64_t n = 0, agree = 0;
            const auto close = [](const float (&a)[4], const float (&b)[4]) {
                for (int c = 0; c < 4; ++c) {
                    const float x = a[c], y = b[c];
                    if (!(std::fabs(x - y) <= 0.03f + 0.03f * std::max(std::fabs(x), std::fabs(y))))
                        return false;
                }
                return true;
            };
            for (int y = 2; y < focusH - 2; y += 4)
                for (int x = 2; x < focusW - 2; x += 4) {
                    int ex, ey;
                    eye_texel(e, x, y, ex, ey);
                    float cf[4], ce[4];
                    if (!colour_at(focusR, focus_x0(e) + x, y, cf) || !colour_at(eyeR, ex, ey, ce))
                        continue;
                    ++n;
                    agree += close(cf, ce) ? 1 : 0;
                }
            agreeEye[e] = n ? static_cast<double>(agree) / n : 0;
            totals.lastTargetAgree[t][e] = agreeEye[e];
            if (agreeEye[e] < 0.95 && targetImages[t] < 2) {
                ++targetImages[t];
                char what[80];
                std::snprintf(what, sizeof(what), "gbuffer gate %u target %d eye %d", gatesTaken, t, e);
                save_panels(L"acc-focus-gbuffer-gate" + std::to_wstring(gatesTaken) + L"-rt" + std::to_wstring(t) + L"-eye" +
                                std::to_wstring(e) + L".png",
                            what, agreeEye[e], [&](int x, int y, uint8_t (&px)[3][3]) {
                                int ex, ey;
                                eye_texel(e, x, y, ex, ey);
                                float cf[4] = {}, ce[4] = {};
                                colour_at(focusR, focus_x0(e) + x, y, cf);
                                colour_at(eyeR, ex, ey, ce);
                                for (int c = 0; c < 3; ++c) {
                                    px[0][c] = tone(cf[c]);
                                    px[1][c] = tone(ce[c]);
                                }
                                if (close(cf, ce)) {
                                    const uint8_t g = static_cast<uint8_t>((px[1][0] + px[1][1] + px[1][2]) / 9);
                                    px[2][0] = px[2][1] = px[2][2] = g;
                                } else {
                                    px[2][0] = 255, px[2][1] = 220, px[2][2] = 0;
                                }
                            });
            }
        }
        simqvfr::logf("acc api focus: gbuffer gate %u frame %llu target %d (format %d): %.2f%% / %.2f%% of points agree "
                      "(eye 0 / eye 1, within 3%%)",
                      gatesTaken, static_cast<unsigned long long>(fs.frame), t, static_cast<int>(d.Format),
                      agreeEye[0] * 100, agreeEye[1] * 100);
        rt_gate_note(1, agreeEye[0]);
        rt_gate_note(1, agreeEye[1]);
    }
    totals.gbufferTargets = compared;
}

// UE's velocity target: 0 where nothing moving was drawn (the clear), else the clip-space motion (current - previous,
// NDC) encoded as v * 0.2495 + 32767 / 65535 (4.26's EncodeVelocityToTexture). ACC's is RGBA16 UNORM (format 11):
// 4.26's VELOCITY_ENCODE_DEPTH, the pixel's device depth as a float's high and low 16 bits in .zw (2026-11-15 09:59:
// an R16G16-only rule matched none of ACC's 38 velocity draws). R16G16 (no depth) is UE's other layout.
bool is_velocity_format(DXGI_FORMAT f) { return pc::is_velocity_format(f); }

// depth: the .zw depth (NaN where the layout has none).
bool velocity_at(const Readback& r, int x, int y, bool& written, double (&v)[2], float& depth) {
    const bool four = r.format == DXGI_FORMAT_R16G16B16A16_UNORM || r.format == DXGI_FORMAT_R16G16B16A16_TYPELESS;
    const uint8_t* p = texel_at(r, x, y, four ? 8 : 4);
    if (!p)
        return false;
    uint16_t u[4] = {};
    std::memcpy(u, p, four ? 8 : 4);
    written = u[0] || u[1] || u[2] || u[3];
    for (int i = 0; i < 2; ++i)
        v[i] = (u[i] / 65535.0 - 32767.0 / 65535.0) / (0.499 * 0.5);
    depth = std::numeric_limits<float>::quiet_NaN();
    if (four) {
        const uint32_t bits = (static_cast<uint32_t>(u[2]) << 16) | u[3];  // saturate(k / 65535 + 0.1 / 65535): k back
        std::memcpy(&depth, &bits, 4);
    }
    return true;
}

// After the velocity pass: the twin's motion against the eye's at the same points. The focus view's clip is the eye's
// through the remap (x a, y c), so its motion is the eye's times a and c; the medians of the measured ratios check that
// (and the encoding: a square-root encoding would show sqrt(a)).
void velocity_gate() {
    if (!eyeVelocity || !twinVelocity)
        return;
    ++totals.velocityGates;
    Readback focusR;
    if (!read_back(twinVelocity.Get(), nullptr, focusR)) {
        simqvfr::log_line("acc api focus: velocity gate: read-back failed");
        return;
    }
    for (int e = 0; e < 2; ++e) {
        if (!eyes[e].valid)
            continue;
        const EyeFocus& ef = eyes[e];
        const D3D11_BOX box = eye_box(e, eyeVelocity.Get());
        Readback eyeR;
        if (!read_back(eyeVelocity.Get(), &box, eyeR))
            continue;
        const double tol = 2 * 2.0 / focusW;  // two focus pixels of motion, in NDC
        const auto close = [&](const double (&f)[2], const double (&g)[2]) {
            // The focus view's motion: the eye's through the remap, and the box's own move since the last frame.
            const double ex = ef.now.a * g[0] + (ef.now.b - ef.prev.b), ey = ef.now.c * g[1] + (ef.now.d - ef.prev.d);
            return std::fabs(f[0] - ex) <= tol + 0.05 * std::fabs(ex) && std::fabs(f[1] - ey) <= tol + 0.05 * std::fabs(ey);
        };
        uint64_t n = 0, neither = 0, both = 0, bothClose = 0, onlyFocus = 0, onlyEye = 0, depthN = 0, depthClose = 0;
        std::vector<double> rx, ry;
        for (int y = 2; y < focusH - 2; y += 4)
            for (int x = 2; x < focusW - 2; x += 4) {
                int ex, ey;
                eye_texel(e, x, y, ex, ey);
                bool wf = false, we = false;
                double vf[2], ve[2];
                float zf, ze;
                if (!velocity_at(focusR, focus_x0(e) + x, y, wf, vf, zf) || !velocity_at(eyeR, ex, ey, we, ve, ze))
                    continue;
                ++n;
                if (!wf && !we) {
                    ++neither;
                } else if (wf && we) {
                    ++both;
                    bothClose += close(vf, ve) ? 1 : 0;
                    if (zf == zf && ze == ze) {
                        ++depthN;
                        depthClose += std::fabs(zf - ze) <= 0.02f * std::max(std::fabs(zf), std::fabs(ze)) ? 1 : 0;
                    }
                    const double minMotion = 8.0 / ef.eyeSize[0];  // 4 eye pixels
                    if (std::fabs(ve[0]) > minMotion)
                        rx.push_back(vf[0] / ve[0]);
                    if (std::fabs(ve[1]) > minMotion)
                        ry.push_back(vf[1] / ve[1]);
                } else {
                    ++(wf ? onlyFocus : onlyEye);
                }
            }
        const auto median = [](std::vector<double>& v) {
            if (v.empty())
                return 0.0;
            std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2), v.end());
            return v[v.size() / 2];
        };
        const double agree = n ? static_cast<double>(neither + bothClose) / n : 0;
        const double mx = median(rx), my = median(ry);
        totals.lastVelocityAgree[e] = agree;
        totals.lastVelocityWritten[e] = n ? static_cast<double>(both + onlyEye) / n : 0;
        totals.lastVelocityRatio[e][0] = mx;
        totals.lastVelocityRatio[e][1] = my;
        totals.lastVelocityDepthAgree[e] = depthN ? static_cast<double>(depthClose) / depthN : 0;
        const auto pct = [&](uint64_t k) { return n ? 100.0 * static_cast<double>(k) / n : 0.0; };
        simqvfr::logf("acc api focus: velocity gate %u frame %llu eye %d: %.2f%% of %llu points agree (nothing moving in "
                      "both %.1f%%, moving in both %.1f%% of which %.1f%% within 2 focus px + 5%%, only in the focus %.2f%%, "
                      "only in the eye %.2f%%); median focus/eye motion x %.3f (%zu points, expected %.3f) y %.3f (%zu, "
                      "expected %.3f); format %d, its depth (.zw) within 2%% at %.1f%% of %llu points moving in both",
                      gatesTaken, static_cast<unsigned long long>(fs.frame), e, agree * 100,
                      static_cast<unsigned long long>(n), pct(neither), pct(both),
                      both ? 100.0 * static_cast<double>(bothClose) / both : 0.0, pct(onlyFocus), pct(onlyEye), mx,
                      rx.size(), ef.now.a, my, ry.size(), ef.now.c, static_cast<int>(eyeR.format),
                      depthN ? 100.0 * static_cast<double>(depthClose) / depthN : 0.0,
                      static_cast<unsigned long long>(depthN));
        rt_gate_note(2, agree);
        if (agree < 0.95 && velocityImages[e] < 2) {
            ++velocityImages[e];
            char what[80];
            std::snprintf(what, sizeof(what), "velocity gate %u eye %d", gatesTaken, e);
            const auto shade = [](bool w, const double (&v)[2], double scale, uint8_t (&px)[3]) {
                if (!w) {
                    px[0] = px[1] = px[2] = 0;
                    return;
                }
                px[0] = static_cast<uint8_t>(std::clamp(128 + v[0] * scale * 2000, 0.0, 255.0));
                px[1] = static_cast<uint8_t>(std::clamp(128 + v[1] * scale * 2000, 0.0, 255.0));
                px[2] = 128;
            };
            save_panels(L"acc-focus-velocity-gate" + std::to_wstring(gatesTaken) + L"-eye" + std::to_wstring(e) + L".png",
                        what, agree, [&](int x, int y, uint8_t (&px)[3][3]) {
                            int ex, ey;
                            eye_texel(e, x, y, ex, ey);
                            bool wf = false, we = false;
                            double vf[2] = {}, ve[2] = {};
                            float zf, ze;
                            velocity_at(focusR, focus_x0(e) + x, y, wf, vf, zf);
                            velocity_at(eyeR, ex, ey, we, ve, ze);
                            shade(wf, vf, 1.0 / ef.now.a, px[0]);
                            shade(we, ve, 1.0, px[1]);
                            if (!wf && !we) {
                                px[2][0] = px[2][1] = px[2][2] = 40;
                            } else if (wf && we && close(vf, ve)) {
                                px[2][0] = px[2][1] = px[2][2] = 110;
                            } else if (wf && !we) {
                                px[2][0] = 255, px[2][1] = 0, px[2][2] = 0;
                            } else if (we && !wf) {
                                px[2][0] = 0, px[2][1] = 0, px[2][2] = 255;
                            } else {
                                px[2][0] = 255, px[2][1] = 220, px[2][2] = 0;
                            }
                        });
        }
    }
}

}  // namespace api_focus_impl

}  // namespace acc
