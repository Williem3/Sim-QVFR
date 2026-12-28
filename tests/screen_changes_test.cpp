// Offline check of the screens drawn as the game runs (engine/screen_changes.h) on a WARP device:
//  - the twin (engine/dxbc_patch.h add_screen_mark) of a slot twin: the slot word marked exactly where the mask is lit
//    at the sampled texture's coordinates when the selector names its register, the colour and the slot as the slot
//    twin's everywhere, other registers and no selector mark nothing; sample, sample_b and sample_l; refusals;
//  - ScreenChanges: the first watch keeps the content and marks nothing; a change marks exactly its texels, once per
//    frame (other views and parts get the same mask); not redrawn: no compare; the same content: an empty mask; a
//    texture recreated (its serial gone) or seen with another size or format starts again; multisampled, array views
//    and more screens than kScreens are refused; a screen changing nearly everywhere is held, with hysteresis, and let
//    go; UNORM, SRGB on TYPELESS and float formats; keepFrames 2; the compute state put back; a new device after
//    release(); gaps (a paused replay): not drawn into for 8, 300 and 1000 frames, its part drawn or not, the copy
//    kept and the change after marked exactly, no compare in between; drawn into while unwatched: kept anew; a held
//    screen still held after a gap; unwatched for kUnseenFrames: given back;
//  - ScreenMarkVectors: far vectors exactly at the marked words (single and multisample slots, dilation), the rest left.
// Each rung has a control that fails as it must.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <DirectXPackedVector.h>
#include <wrl/client.h>

#include "engine/dxbc_patch.h"
#include "engine/screen_changes.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;
using simqvfr::ScreenWatch;

namespace {

ComPtr<ID3D11Device> device;
ComPtr<ID3D11DeviceContext> context;
char what[400];

ComPtr<ID3DBlob> compile(const char* source, const char* entry, const char* target) {
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(source, std::strlen(source), "t", nullptr, nullptr, entry, target, 0, 0, &code, &errors))) {
        std::printf("FAIL compile %s: %s\n", entry,
                    errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
        return nullptr;
    }
    return code;
}

ComPtr<ID3D11Texture2D> texture(UINT w, UINT h, DXGI_FORMAT f, UINT bind, UINT mips = 1, UINT array = 1,
                                UINT samples = 1, const void* init = nullptr, UINT pitch = 0) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w, d.Height = h, d.MipLevels = mips, d.ArraySize = array, d.Format = f, d.SampleDesc.Count = samples;
    d.Usage = D3D11_USAGE_DEFAULT, d.BindFlags = bind;
    const D3D11_SUBRESOURCE_DATA data{init, pitch, 0};
    ComPtr<ID3D11Texture2D> t;
    device->CreateTexture2D(&d, init ? &data : nullptr, &t);
    return t;
}

template <class T>
std::vector<T> read_back(ID3D11Resource* r, UINT w, UINT h, UINT sub = 0, UINT texel = sizeof(T)) {
    ComPtr<ID3D11Texture2D> t;
    r->QueryInterface(IID_PPV_ARGS(&t));
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    d.Width = w, d.Height = h, d.MipLevels = 1, d.ArraySize = 1, d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_STAGING, d.BindFlags = 0, d.CPUAccessFlags = D3D11_CPU_ACCESS_READ, d.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> s;
    device->CreateTexture2D(&d, nullptr, &s);
    const D3D11_BOX box{0, 0, 0, w, h, 1};
    context->CopySubresourceRegion(s.Get(), 0, 0, 0, 0, r, sub, &box);
    std::vector<T> out(size_t(w) * h * (texel / sizeof(T)));
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m))) return {};
    for (UINT y = 0; y < h; ++y)
        std::memcpy(&out[size_t(y) * w * (texel / sizeof(T))], static_cast<const uint8_t*>(m.pData) + y * m.RowPitch,
                    size_t(w) * texel);
    context->Unmap(s.Get(), 0);
    return out;
}

// ---- The twin ----

constexpr char kVs[] = R"(
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; float2 uv2 : TEXCOORD1; };
V main(uint id : SV_VertexID) {
    float2 t = float2((id << 1) & 2, id & 2);
    V o;
    o.pos = float4(t * float2(2, -2) + float2(-1, 1), 0.5, 1);
    o.uv = t;
    o.uv2 = float2(1 - t.x, t.y);  // the other texture: mirrored
    return o;
}
)";
// `kind` 0: Sample, 1: SampleBias, 2: SampleLevel on the screen (t0); the other texture (t1) mirrored.
const char* twin_ps(int kind) {
    static std::string s[3];
    if (s[kind].empty()) {
        const char* call = kind == 0   ? "screen.Sample(s0, uv)"
                           : kind == 1 ? "screen.SampleBias(s0, uv, -0.5)"
                                       : "screen.SampleLevel(s0, uv, 0)";
        s[kind] = std::string(
                      "Texture2D screen : register(t0); Texture2D other : register(t1);\n"
                      "SamplerState s0 : register(s0); SamplerState s1 : register(s1);\n"
                      "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0, float2 uv2 : TEXCOORD1) : "
                      "SV_Target0 { return ") +
                  call + " * 0.5 + other.Sample(s1, uv2) * 0.25; }\n";
    }
    return s[kind].c_str();
}

void twin_checks() {
    constexpr UINT W = 64, H = 32;
    const ComPtr<ID3DBlob> vsCode = compile(kVs, "main", "vs_5_0");
    ComPtr<ID3D11VertexShader> vs;
    if (!vsCode ||
        FAILED(device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs))) {
        check(false, "the twin's vertex shader");
        return;
    }
    // The screen and the other texture (grey ramps), the mask: lit on the screen's left half (texture space).
    std::vector<uint32_t> ramp(size_t(W) * H);
    for (UINT i = 0; i < ramp.size(); ++i) ramp[i] = 0xff000000u | (i * 7 % 255) * 0x010101u;
    const ComPtr<ID3D11Texture2D> screen = texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 1, 1,
                                                   1, ramp.data(), W * 4),
                                  other = texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 1, 1, 1,
                                                  ramp.data(), W * 4);
    const UINT rtSrv = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    D3D11_TEXTURE2D_DESC md{};
    md.Width = W, md.Height = H, md.MipLevels = 0, md.ArraySize = 1, md.Format = DXGI_FORMAT_R8_UNORM;
    md.SampleDesc.Count = 1, md.Usage = D3D11_USAGE_DEFAULT, md.BindFlags = rtSrv;
    md.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    ComPtr<ID3D11Texture2D> mask;
    device->CreateTexture2D(&md, nullptr, &mask);
    std::vector<uint8_t> left(size_t(W) * H);
    for (UINT y = 0; y < H; ++y)
        for (UINT x = 0; x < W; ++x) left[size_t(y) * W + x] = x < W / 2 ? 255 : 0;
    context->UpdateSubresource(mask.Get(), 0, nullptr, left.data(), W, 0);
    ComPtr<ID3D11ShaderResourceView> screenSrv, otherSrv, maskSrv, slotWord, selectors[3];
    device->CreateShaderResourceView(screen.Get(), nullptr, &screenSrv);
    device->CreateShaderResourceView(other.Get(), nullptr, &otherSrv);
    device->CreateShaderResourceView(mask.Get(), nullptr, &maskSrv);
    context->GenerateMips(maskSrv.Get());
    {  // the slot buffer (word 5) and the selectors: t0, t1, t7
        const uint32_t words[4] = {5, 0, 1, 7};
        const D3D11_BUFFER_DESC bd{sizeof(words), D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0, 0};
        const D3D11_SUBRESOURCE_DATA bi{words, 0, 0};
        ComPtr<ID3D11Buffer> b;
        device->CreateBuffer(&bd, &bi, &b);
        D3D11_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_R32_UINT, v.ViewDimension = D3D11_SRV_DIMENSION_BUFFER, v.Buffer.NumElements = 1;
        device->CreateShaderResourceView(b.Get(), &v, &slotWord);
        for (int k = 0; k < 3; ++k) {
            v.Buffer.FirstElement = 1 + k;
            device->CreateShaderResourceView(b.Get(), &v, &selectors[k]);
        }
    }
    const ComPtr<ID3D11Texture2D> colour = texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, rtSrv),
                                  slots = texture(W, H, DXGI_FORMAT_R16_UINT, rtSrv);
    ComPtr<ID3D11RenderTargetView> colourRtv, slotsRtv;
    device->CreateRenderTargetView(colour.Get(), nullptr, &colourRtv);
    device->CreateRenderTargetView(slots.Get(), nullptr, &slotsRtv);
    ComPtr<ID3D11SamplerState> linear;
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    device->CreateSamplerState(&sd, &linear);
    // A draw: colour and slot words read back. `selector` null: none bound (reads 0: t0's register is 0 too, so the
    // selector buffer always holds the register; null means "the mask unbound").
    const auto draw = [&](ID3D11PixelShader* ps, ID3D11ShaderResourceView* selector, bool withMask,
                          std::vector<uint32_t>& rgba, std::vector<uint16_t>& words) {
        const float zero[4] = {};
        context->ClearRenderTargetView(colourRtv.Get(), zero);
        context->ClearRenderTargetView(slotsRtv.Get(), zero);
        ID3D11RenderTargetView* rtvs[2] = {colourRtv.Get(), slotsRtv.Get()};
        context->OMSetRenderTargets(2, rtvs, nullptr);
        const D3D11_VIEWPORT vp{0, 0, float(W), float(H), 0, 1};
        context->RSSetViewports(1, &vp);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(vs.Get(), nullptr, 0);
        context->PSSetShader(ps, nullptr, 0);
        ID3D11ShaderResourceView* srvs[2] = {screenSrv.Get(), otherSrv.Get()};
        context->PSSetShaderResources(0, 2, srvs);
        ID3D11ShaderResourceView* high[3] = {selector, withMask ? maskSrv.Get() : nullptr, slotWord.Get()};
        context->PSSetShaderResources(125, 3, high);
        ID3D11SamplerState* samplers[2] = {linear.Get(), linear.Get()};
        context->PSSetSamplers(0, 2, samplers);
        context->Draw(3, 0);
        ID3D11ShaderResourceView* none[3] = {};
        context->PSSetShaderResources(125, 3, none);
        context->OMSetRenderTargets(0, nullptr, nullptr);
        rgba = read_back<uint32_t>(colour.Get(), W, H);
        words = read_back<uint16_t>(slots.Get(), W, H);
    };
    for (int kind = 0; kind < 3; ++kind) {
        const ComPtr<ID3DBlob> code = compile(twin_ps(kind), "main", "ps_5_0");
        if (!code) continue;
        const auto* bytes = static_cast<const uint8_t*>(code->GetBufferPointer());
        const simqvfr::dxbc::SlotOutput slot = simqvfr::dxbc::add_slot_output(bytes, code->GetBufferSize());
        const simqvfr::dxbc::ScreenMark mark =
            simqvfr::dxbc::add_screen_mark(slot.bytecode.data(), slot.bytecode.size());
        ComPtr<ID3D11PixelShader> slotPs, markPs;
        const bool made =
            !slot.bytecode.empty() && !mark.bytecode.empty() &&
            SUCCEEDED(device->CreatePixelShader(slot.bytecode.data(), slot.bytecode.size(), nullptr, &slotPs)) &&
            SUCCEEDED(device->CreatePixelShader(mark.bytecode.data(), mark.bytecode.size(), nullptr, &markPs));
        std::snprintf(what, sizeof(what),
                      "screen changes gate twin%d made: sites=%d registers=0x%x samplers t0=s%u t1=s%u "
                      "left=%d error=\"%s\" -> %s",
                      kind, mark.sites, mark.registers, mark.samplers[0], mark.samplers[1], mark.leftAlone,
                      mark.error.c_str(),
                      made && mark.registers == 3 && mark.samplers[0] == 0 && mark.samplers[1] == 1 ? "PASS" : "CHECK");
        check(made && mark.registers == 3 && mark.samplers[0] == 0 && mark.samplers[1] == 1, what);
        if (!made) continue;
        std::vector<uint32_t> plainRgba, rgba[3];
        std::vector<uint16_t> plainWords, words[3];
        draw(slotPs.Get(), selectors[0].Get(), true, plainRgba, plainWords);
        for (int s = 0; s < 3; ++s) draw(markPs.Get(), selectors[s].Get(), true, rgba[s], words[s]);
        // Selector t0: the screen's left half marked (its pixels sample the lit half; bilinear at the edge: a few
        // pixels either side), t1 (mirrored): the right half, t7: nothing. Slot 5 everywhere, colour as the slot twin's.
        unsigned markedLeft[3] = {}, markedRight[3] = {}, slotWrong = 0, colourWrong = 0, plainMarked = 0;
        for (UINT y = 0; y < H; ++y)
            for (UINT x = 0; x < W; ++x) {
                const size_t i = size_t(y) * W + x;
                plainMarked += (plainWords[i] & 0x8000) ? 1 : 0;
                for (int s = 0; s < 3; ++s) {
                    const bool marked = (words[s][i] & 0x8000) != 0;
                    (x < W / 2 - 4    ? markedLeft[s]
                     : x >= W / 2 + 4 ? markedRight[s]
                                      : markedLeft[s]) += marked && (x < W / 2 - 4 || x >= W / 2 + 4) ? 1 : 0;
                    slotWrong += (words[s][i] & 0x7fff) != 5 ? 1 : 0;
                    colourWrong += rgba[s][i] != plainRgba[i] ? 1 : 0;
                }
            }
        const unsigned side = (W / 2 - 4) * H;
        const bool ok = markedLeft[0] == side && markedRight[0] == 0 && markedLeft[1] == 0 && markedRight[1] == side &&
                        markedLeft[2] + markedRight[2] == 0 && slotWrong == 0 && colourWrong == 0;
        std::snprintf(what, sizeof(what),
                      "screen changes gate twin%d marks: t0 left=%u/%u right=%u, t1 left=%u right=%u/%u, "
                      "t7 %u, slot words wrong=%u, colour differs=%u -> %s",
                      kind, markedLeft[0], side, markedRight[0], markedLeft[1], markedRight[1], side,
                      markedLeft[2] + markedRight[2], slotWrong, colourWrong, ok ? "PASS" : "CHECK");
        check(ok, what);
        std::snprintf(what, sizeof(what),
                      "screen changes gate twin%d control: the slot twin alone marks %u pixels -> %s", kind,
                      plainMarked, plainMarked == 0 ? "FAIL as it must" : "CHECK");
        check(plainMarked == 0, what);
        // The mask unbound (a draw of the twin without a screen's mask): nothing marked, the slot as it was.
        std::vector<uint32_t> noMaskRgba;
        std::vector<uint16_t> noMaskWords;
        draw(markPs.Get(), selectors[0].Get(), false, noMaskRgba, noMaskWords);
        unsigned noMask = 0, noMaskSlot = 0;
        for (size_t i = 0; i < noMaskWords.size(); ++i) {
            noMask += (noMaskWords[i] & 0x8000) ? 1 : 0;
            noMaskSlot += noMaskWords[i] != 5 ? 1 : 0;
        }
        std::snprintf(what, sizeof(what),
                      "screen changes gate twin%d unbound mask: marked=%u, slot words not 5=%u -> %s", kind, noMask,
                      noMaskSlot, noMask == 0 && noMaskSlot == 0 ? "PASS" : "CHECK");
        check(noMask == 0 && noMaskSlot == 0, what);
    }
    // Refusals: a shader without a slot output, without a 2D sample, with the mask's register declared.
    const ComPtr<ID3DBlob> plain = compile(twin_ps(0), "main", "ps_5_0");
    const ComPtr<ID3DBlob> loads = compile(
        "Texture2D t : register(t0); float4 main(float4 p : SV_Position) : SV_Target0 "
        "{ return t.Load(int3(p.xy, 0)); }\n",
        "main", "ps_5_0");
    const ComPtr<ID3DBlob> taken = compile(
        "Texture2D t : register(t0); Texture2D m : register(t126); SamplerState s : register(s0); float4 "
        "main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 { return t.Sample(s, uv) + "
        "m.Sample(s, uv); }\n",
        "main", "ps_5_0");
    if (plain && loads && taken) {
        const auto slot_of = [](ID3DBlob* b) {
            return simqvfr::dxbc::add_slot_output(static_cast<const uint8_t*>(b->GetBufferPointer()),
                                                  b->GetBufferSize());
        };
        const simqvfr::dxbc::ScreenMark a = simqvfr::dxbc::add_screen_mark(
            static_cast<const uint8_t*>(plain->GetBufferPointer()), plain->GetBufferSize());
        const simqvfr::dxbc::SlotOutput ls = slot_of(loads.Get()), ts = slot_of(taken.Get());
        const simqvfr::dxbc::ScreenMark b = simqvfr::dxbc::add_screen_mark(ls.bytecode.data(), ls.bytecode.size());
        const simqvfr::dxbc::ScreenMark c = simqvfr::dxbc::add_screen_mark(ts.bytecode.data(), ts.bytecode.size());
        std::snprintf(what, sizeof(what), "screen changes gate twin refusals: \"%s\", \"%s\", \"%s\" -> %s",
                      a.error.c_str(), b.error.c_str(), c.error.c_str(),
                      a.bytecode.empty() && b.bytecode.empty() && c.bytecode.empty() ? "PASS" : "CHECK");
        check(a.bytecode.empty() && b.bytecode.empty() && c.bytecode.empty() && !a.error.empty() && !b.error.empty() &&
                  !c.error.empty(),
              what);
    }
}

// The twin on shaders of other shapes: several rets, a discard, samples inside a branch and a loop, no dcl_temps, a texel
// offset, a screen at t20. Each against its slot twin: the same colour and slot words everywhere; the mark where the
// screen's sample hits the mask's lit half (x < `edge`, a band of 3 pixels either side not judged), only where the pixel
// is drawn and `reach` says the screen was sampled. The disassembly says the shape is there.
struct TwinCase {
    const char* name;
    const char* hlsl;
    unsigned reg;
    const char* shape;  // a text the original's disassembly must hold ("!x": must not; "x*": at least twice)
    int edge;           // the mark's edge (pixels)
    bool (*reach)(unsigned x, unsigned y);
};
bool everywhere(unsigned, unsigned) {
    return true;
}
bool upper(unsigned, unsigned y) {
    return y < 16;
}

void twin_shape_checks() {
    constexpr UINT W = 64, H = 32;
    const char* const kHead =
        "Texture2D screen : register(t0); Texture2D far20 : register(t20);\n"
        "SamplerState s0 : register(s0);\n";
    const TwinCase cases[] = {
        {"several rets",
         "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 {\n"
         "  [branch] if (p.y < 8) return screen.SampleLevel(s0, uv, 0);\n"
         "  [branch] if (p.y < 20) return screen.SampleLevel(s0, uv, 0) * 0.5;\n"
         "  return screen.SampleLevel(s0, uv, 0) * 0.25; }\n",
         0, "ret*", 32, everywhere},
        {"a discard",
         "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 {\n"
         "  float4 c = screen.Sample(s0, uv); if (p.y >= 24) discard; return c; }\n",
         0, "discard", 32, [](unsigned, unsigned y) { return y < 24; }},
        {"a branch",
         "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 {\n"
         "  float4 c = 0.1; [branch] if (p.y < 16) c = screen.SampleLevel(s0, uv, 0); return c; }\n",
         0, "if_nz", 32, upper},
        {"a loop",
         "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 {\n"
         "  float4 c = 0; [loop] for (int i = 0; i < (int)p.x % 3 + 1; ++i) c += screen.SampleLevel(s0, uv, i) * 0.3;\n"
         "  return c; }\n",
         0, "loop", 32, everywhere},
        {"no dcl_temps",
         "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 { return screen.Sample(s0, uv); }\n",
         0, "!dcl_temps", 32, everywhere},
        {"a texel offset",
         "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 {\n"
         "  return screen.Sample(s0, uv, int2(7, 0)); }\n",
         0, "aoffimmi", 25, everywhere},
        {"a texel offset at mip 2",  // (7 texels of mip 2: 28 pixels; at mip 1, a look a mip finer, only 14)
         "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 {\n"
         "  return screen.SampleLevel(s0, uv, 2, int2(7, 0)); }\n",
         0, "aoffimmi", 6, everywhere},
        {"a screen at t20",
         "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 { return far20.Sample(s0, uv); }\n",
         20, "t20", 32, everywhere},
    };
    const ComPtr<ID3DBlob> vsCode = compile(kVs, "main", "vs_5_0");
    ComPtr<ID3D11VertexShader> vs;
    device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs);
    std::vector<uint32_t> ramp(size_t(W) * H);
    for (UINT i = 0; i < ramp.size(); ++i) ramp[i] = 0xff000000u | (i * 7 % 255) * 0x010101u;
    const ComPtr<ID3D11Texture2D> screen =
        texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 1, 1, 1, ramp.data(), W * 4);
    D3D11_TEXTURE2D_DESC md{};
    md.Width = W, md.Height = H, md.MipLevels = 0, md.ArraySize = 1, md.Format = DXGI_FORMAT_R8_UNORM;
    md.SampleDesc.Count = 1, md.Usage = D3D11_USAGE_DEFAULT;
    md.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
    md.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    ComPtr<ID3D11Texture2D> mask;
    device->CreateTexture2D(&md, nullptr, &mask);
    std::vector<uint8_t> left(size_t(W) * H);
    for (UINT y = 0; y < H; ++y)
        for (UINT x = 0; x < W; ++x) left[size_t(y) * W + x] = x < W / 2 ? 255 : 0;
    context->UpdateSubresource(mask.Get(), 0, nullptr, left.data(), W, 0);
    ComPtr<ID3D11ShaderResourceView> screenSrv, maskSrv;
    device->CreateShaderResourceView(screen.Get(), nullptr, &screenSrv);
    device->CreateShaderResourceView(mask.Get(), nullptr, &maskSrv);
    context->GenerateMips(maskSrv.Get());
    // (mip 1 and below: the lit half's edge at the same place; the loop's levels 1-2 too)
    simqvfr::ScreenChanges sel;
    const UINT rtSrv = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    const ComPtr<ID3D11Texture2D> colour = texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, rtSrv),
                                  slots = texture(W, H, DXGI_FORMAT_R16_UINT, rtSrv);
    ComPtr<ID3D11RenderTargetView> colourRtv, slotsRtv;
    device->CreateRenderTargetView(colour.Get(), nullptr, &colourRtv);
    device->CreateRenderTargetView(slots.Get(), nullptr, &slotsRtv);
    ComPtr<ID3D11SamplerState> linear;
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    device->CreateSamplerState(&sd, &linear);
    ComPtr<ID3D11ShaderResourceView> word;
    {
        const uint32_t five = 5;
        const D3D11_BUFFER_DESC bd{4, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0, 0};
        const D3D11_SUBRESOURCE_DATA bi{&five, 0, 0};
        ComPtr<ID3D11Buffer> b;
        device->CreateBuffer(&bd, &bi, &b);
        D3D11_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_R32_UINT, v.ViewDimension = D3D11_SRV_DIMENSION_BUFFER, v.Buffer.NumElements = 1;
        device->CreateShaderResourceView(b.Get(), &v, &word);
    }
    for (const TwinCase& tc : cases) {
        const std::string src = std::string(kHead) + tc.hlsl;
        const ComPtr<ID3DBlob> code = compile(src.c_str(), "main", "ps_5_0");
        if (!code) {
            check(false, tc.name);
            continue;
        }
        ComPtr<ID3DBlob> text;
        D3DDisassemble(code->GetBufferPointer(), code->GetBufferSize(), 0, nullptr, &text);
        const std::string dis = text ? static_cast<const char*>(text->GetBufferPointer()) : "";
        const bool negate = tc.shape[0] == '!';
        const std::string shapeText = std::string(tc.shape + (negate ? 1 : 0));
        const bool twice = !shapeText.empty() && shapeText.back() == '*';
        const std::string needle = twice ? shapeText.substr(0, shapeText.size() - 1) : shapeText;
        size_t found = 0;
        for (size_t at = dis.find(needle); at != std::string::npos; at = dis.find(needle, at + 1)) ++found;
        const bool shaped = negate ? found == 0 : found >= (twice ? 2u : 1u);
        const simqvfr::dxbc::SlotOutput slot = simqvfr::dxbc::add_slot_output(
            static_cast<const uint8_t*>(code->GetBufferPointer()), code->GetBufferSize());
        const simqvfr::dxbc::ScreenMark mark =
            simqvfr::dxbc::add_screen_mark(slot.bytecode.data(), slot.bytecode.size());
        ComPtr<ID3D11PixelShader> slotPs, markPs;
        const bool made =
            !mark.bytecode.empty() &&
            SUCCEEDED(device->CreatePixelShader(slot.bytecode.data(), slot.bytecode.size(), nullptr, &slotPs)) &&
            SUCCEEDED(device->CreatePixelShader(mark.bytecode.data(), mark.bytecode.size(), nullptr, &markPs));
        std::vector<uint32_t> rgba[2];
        std::vector<uint16_t> words[2];
        for (int k = 0; k < 2 && made; ++k) {
            const float zero[4] = {};
            context->ClearRenderTargetView(colourRtv.Get(), zero);
            context->ClearRenderTargetView(slotsRtv.Get(), zero);
            ID3D11RenderTargetView* rtvs[2] = {colourRtv.Get(), slotsRtv.Get()};
            context->OMSetRenderTargets(2, rtvs, nullptr);
            const D3D11_VIEWPORT vp{0, 0, float(W), float(H), 0, 1};
            context->RSSetViewports(1, &vp);
            context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context->VSSetShader(vs.Get(), nullptr, 0);
            context->PSSetShader(k ? markPs.Get() : slotPs.Get(), nullptr, 0);
            context->PSSetShaderResources(tc.reg, 1, screenSrv.GetAddressOf());
            ID3D11ShaderResourceView* high[3] = {sel.selector(context.Get(), tc.reg), maskSrv.Get(), word.Get()};
            context->PSSetShaderResources(125, 3, high);
            context->PSSetSamplers(0, 1, linear.GetAddressOf());
            context->Draw(3, 0);
            ID3D11ShaderResourceView* none[3] = {};
            context->PSSetShaderResources(125, 3, none);
            context->PSSetShaderResources(tc.reg, 1, none);
            context->OMSetRenderTargets(0, nullptr, nullptr);
            rgba[k] = read_back<uint32_t>(colour.Get(), W, H);
            words[k] = read_back<uint16_t>(slots.Get(), W, H);
        }
        unsigned wrongMark = 0, judged = 0, slotDiff = 0, colourDiff = 0, marked = 0, unshifted = 0;
        for (UINT y = 0; y < H && made; ++y)
            for (UINT x = 0; x < W; ++x) {
                const size_t i = size_t(y) * W + x;
                slotDiff += (words[1][i] & 0x7fff) != words[0][i] ? 1 : 0;
                colourDiff += rgba[1][i] != rgba[0][i] ? 1 : 0;
                const bool isMarked = (words[1][i] & 0x8000) != 0;
                marked += isMarked ? 1 : 0;
                if (tc.edge != 32 && x >= 26 && x <= 28 && words[0][i] == 5)  // marked here without the offset
                    unshifted += isMarked ? 0 : 1;
                if (std::abs(int(x) - tc.edge) <= 3) continue;
                ++judged;
                const bool want = words[0][i] == 5 && tc.reach(x, y) && int(x) < tc.edge;
                wrongMark += isMarked != want ? 1 : 0;
            }
        const bool ok = shaped && made && slotDiff == 0 && colourDiff == 0 && wrongMark == 0 && marked > 0;
        std::snprintf(what, sizeof(what),
                      "screen changes gate twin shape %s: shape \"%s\" %s, sites=%d, marked=%u, "
                      "wrong=%u of %u judged, slot words differ=%u, colour differs=%u %s-> %s",
                      tc.name, tc.shape, shaped ? "there" : "MISSING", mark.sites, marked, wrongMark, judged, slotDiff,
                      colourDiff, mark.error.empty() ? "" : mark.error.c_str(), ok ? "PASS" : "CHECK");
        check(ok, what);
        if (tc.edge != 32) {  // control: judged at the edge without the offset, the offset's twin disagrees
            std::snprintf(what, sizeof(what),
                          "screen changes gate twin shape %s control: at x 26-28 (marked without the "
                          "offset) %u pixels unmarked -> %s",
                          tc.name, unshifted, unshifted > 0 ? "FAIL as it must" : "CHECK");
            check(unshifted > 0, what);
        }
    }
    sel.release();
}

// ---- ScreenChanges ----

struct Screen {
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv;
    UINT w = 0, h = 0;
};
Screen make_screen(UINT w, UINT h, DXGI_FORMAT resource, DXGI_FORMAT view, UINT samples = 1, UINT array = 1) {
    Screen s;
    s.w = w, s.h = h;
    s.tex = texture(w, h, resource, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 1, array, samples);
    if (!s.tex) return s;
    D3D11_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = view;
    v.ViewDimension = samples > 1 ? D3D11_SRV_DIMENSION_TEXTURE2DMS
                      : array > 1 ? D3D11_SRV_DIMENSION_TEXTURE2DARRAY
                                  : D3D11_SRV_DIMENSION_TEXTURE2D;
    if (array > 1)
        v.Texture2DArray.MipLevels = 1, v.Texture2DArray.ArraySize = array;
    else
        v.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(s.tex.Get(), &v, &s.srv);
    return s;
}
// The screen cleared, then a box of it lit (an RTV clear of the box: ClearView isn't on every context).
void paint(const Screen& s, float level, D3D11_RECT box = {0, 0, 0, 0}, float boxLevel = 1) {
    D3D11_TEXTURE2D_DESC d;
    s.tex->GetDesc(&d);
    ComPtr<ID3D11RenderTargetView> rtv;
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    rd.Format = d.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS ? DXGI_FORMAT_R8G8B8A8_UNORM : d.Format;
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    device->CreateRenderTargetView(s.tex.Get(), &rd, &rtv);
    const float c[4] = {level, level, level, 1};
    context->ClearRenderTargetView(rtv.Get(), c);
    if (box.right > box.left) {
        ComPtr<ID3D11DeviceContext1> c1;
        context.As(&c1);
        const float b[4] = {boxLevel, boxLevel * 0.5f, 0, 1};
        c1->ClearView(rtv.Get(), b, &box, 1);
    }
}

unsigned lit(const std::vector<uint8_t>& m) {
    unsigned n = 0;
    for (const uint8_t v : m) n += v > 127 ? 1 : 0;
    return n;
}

void settle(simqvfr::ScreenChanges& sc, uint64_t frame) {
    context->Flush();
    for (int i = 0; i < 50; ++i) {
        Sleep(2);
        sc.frame_end(frame);
    }
}

void watch_checks() {
    simqvfr::ScreenChanges sc;
    uint64_t f = 10;
    ScreenWatch v = ScreenWatch::count;
    // SRGB views of a TYPELESS texture, 64x32.
    const Screen a = make_screen(64, 32, DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    paint(a, 0.1f);
    ID3D11ShaderResourceView* m = sc.watch(context.Get(), a.srv.Get(), f, true, &v);
    std::snprintf(what, sizeof(what), "screen changes gate first: verdict=%s mask=%d -> %s",
                  simqvfr::screen_watch_text(v), m ? 1 : 0, v == ScreenWatch::first && !m ? "PASS" : "CHECK");
    check(v == ScreenWatch::first && !m, what);
    ++f;
    paint(a, 0.1f, {8, 4, 20, 12});  // a 12x8 box changed
    m = sc.watch(context.Get(), a.srv.Get(), f, true, &v);
    ComPtr<ID3D11Resource> maskRes;
    if (m) m->GetResource(&maskRes);
    const std::vector<uint8_t> mask0 = maskRes ? read_back<uint8_t>(maskRes.Get(), 64, 32) : std::vector<uint8_t>{};
    unsigned outside = 0;
    for (UINT y = 0; y < 32 && !mask0.empty(); ++y)
        for (UINT x = 0; x < 64; ++x)
            outside += mask0[size_t(y) * 64 + x] > 127 && !(x >= 8 && x < 20 && y >= 4 && y < 12) ? 1 : 0;
    std::snprintf(what, sizeof(what), "screen changes gate compare: verdict=%s lit=%u/96 outside the box=%u -> %s",
                  simqvfr::screen_watch_text(v), lit(mask0), outside,
                  v == ScreenWatch::compared && lit(mask0) == 96 && outside == 0 ? "PASS" : "CHECK");
    check(v == ScreenWatch::compared && lit(mask0) == 96 && outside == 0, what);
    const uint64_t compares = sc.stats().compares;
    ID3D11ShaderResourceView* again = sc.watch(context.Get(), a.srv.Get(), f, true, &v);
    std::snprintf(what, sizeof(what),
                  "screen changes gate once a frame: second watch verdict=%s same mask=%d compares "
                  "%llu -> %llu -> %s",
                  simqvfr::screen_watch_text(v), again == m ? 1 : 0, static_cast<unsigned long long>(compares),
                  static_cast<unsigned long long>(sc.stats().compares),
                  v == ScreenWatch::again && again == m && sc.stats().compares == compares ? "PASS" : "CHECK");
    check(v == ScreenWatch::again && again == m && sc.stats().compares == compares, what);
    settle(sc, f);
    std::snprintf(what, sizeof(what),
                  "screen changes gate counts: changed texels=%llu (96), frames with a change=%llu -> %s",
                  static_cast<unsigned long long>(sc.stats().changedTexels),
                  static_cast<unsigned long long>(sc.stats().changedFrames),
                  sc.stats().changedTexels == 96 && sc.stats().changedFrames == 1 ? "PASS" : "CHECK");
    check(sc.stats().changedTexels == 96 && sc.stats().changedFrames == 1, what);
    ++f;
    m = sc.watch(context.Get(), a.srv.Get(), f, false, &v);
    std::snprintf(what, sizeof(what), "screen changes gate not redrawn: verdict=%s mask=%d compares=%llu -> %s",
                  simqvfr::screen_watch_text(v), m ? 1 : 0, static_cast<unsigned long long>(sc.stats().compares),
                  v == ScreenWatch::unchanged && !m && sc.stats().compares == compares ? "PASS" : "CHECK");
    check(v == ScreenWatch::unchanged && !m && sc.stats().compares == compares, what);
    ++f;
    paint(a, 0.1f, {8, 4, 20, 12});  // drawn again, the same
    m = sc.watch(context.Get(), a.srv.Get(), f, true, &v);
    const std::vector<uint8_t> same = maskRes ? read_back<uint8_t>(maskRes.Get(), 64, 32) : std::vector<uint8_t>{};
    std::snprintf(what, sizeof(what), "screen changes gate same content: verdict=%s lit=%u -> %s",
                  simqvfr::screen_watch_text(v), lit(same),
                  v == ScreenWatch::compared && lit(same) == 0 ? "PASS" : "CHECK");
    check(v == ScreenWatch::compared && lit(same) == 0, what);
    {  // the marked pixels' draw arguments: no instance after a compare that lit nothing; one after a change
        const auto instances = [&]() {
            ID3D11Buffer* b = sc.mark_args();
            if (!b) return ~0u;
            const D3D11_BUFFER_DESC sd{16, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
            ComPtr<ID3D11Buffer> st;
            device->CreateBuffer(&sd, nullptr, &st);
            context->CopyResource(st.Get(), b);
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(context->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return ~0u;
            UINT got[4];
            std::memcpy(got, m.pData, sizeof(got));
            context->Unmap(st.Get(), 0);
            return got[0] == 3 ? got[1] : ~0u;
        };
        const unsigned quiet = instances();
        ++f;
        paint(a, 0.1f, {0, 0, 2, 2});
        sc.watch(context.Get(), a.srv.Get(), f, true, &v);
        const unsigned busy = instances();
        std::snprintf(what, sizeof(what),
                      "screen changes gate draw arguments: %u instance(s) after the unchanged compare, "
                      "%u after a change -> %s",
                      quiet, busy, quiet == 0 && busy == 1 ? "PASS" : "CHECK");
        check(quiet == 0 && busy == 1, what);
    }
    // Control: the compare's threshold above any change: nothing lit (the test can see a missed change).
    {
        simqvfr::ScreenChanges blind;
        simqvfr::ScreenChangeOptions o;
        o.threshold = 2.0f;
        blind.options(o);
        blind.watch(context.Get(), a.srv.Get(), 1, true, &v);
        paint(a, 0.9f);
        ID3D11ShaderResourceView* bm = blind.watch(context.Get(), a.srv.Get(), 2, true, &v);
        ComPtr<ID3D11Resource> br;
        if (bm) bm->GetResource(&br);
        const unsigned n = br ? lit(read_back<uint8_t>(br.Get(), 64, 32)) : 0;
        std::snprintf(what, sizeof(what),
                      "screen changes gate compare control: threshold 2: lit=%u of 2048 changed -> %s", n,
                      n == 0 ? "FAIL as it must" : "CHECK");
        check(n == 0, what);
        blind.release();
    }
    // The mask's mips (a look coarser than mip 0): mip 1 lit about the box too.
    paint(a, 0.1f);
    ++f;
    sc.watch(context.Get(), a.srv.Get(), f, true, &v);
    paint(a, 0.1f, {8, 4, 20, 12});
    ++f;
    m = sc.watch(context.Get(), a.srv.Get(), f, true, &v);
    const std::vector<uint8_t> mip1 = maskRes ? read_back<uint8_t>(maskRes.Get(), 32, 16, 1) : std::vector<uint8_t>{};
    unsigned mipLit = 0;
    for (const uint8_t x : mip1) mipLit += x > 0 ? 1 : 0;
    std::snprintf(what, sizeof(what), "screen changes gate mips: mip 1 texels above 0=%u (the box's 6x4=24) -> %s",
                  mipLit, mipLit >= 24 && mipLit <= 40 ? "PASS" : "CHECK");
    check(mipLit >= 24 && mipLit <= 40, what);

    // Recreated (the serial gone: a new texture at the same address), resized (another view format).
    a.tex->SetPrivateData(simqvfr::kScreenSerialGuid, 0, nullptr);
    ++f;
    m = sc.watch(context.Get(), a.srv.Get(), f, true, &v);
    std::snprintf(what, sizeof(what), "screen changes gate recreated: verdict=%s mask=%d -> %s",
                  simqvfr::screen_watch_text(v), m ? 1 : 0, v == ScreenWatch::recreated && !m ? "PASS" : "CHECK");
    check(v == ScreenWatch::recreated && !m, what);
    ComPtr<ID3D11ShaderResourceView> unorm;
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
        vd.Format = DXGI_FORMAT_R8G8B8A8_UNORM, vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
        vd.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(a.tex.Get(), &vd, &unorm);
    }
    ++f;
    m = sc.watch(context.Get(), unorm.Get(), f, true, &v);
    std::snprintf(what, sizeof(what), "screen changes gate resized: another view format: verdict=%s mask=%d -> %s",
                  simqvfr::screen_watch_text(v), m ? 1 : 0, v == ScreenWatch::resized && !m ? "PASS" : "CHECK");
    check(v == ScreenWatch::resized && !m, what);
    paint(a, 0.1f, {0, 0, 4, 4});
    ++f;
    m = sc.watch(context.Get(), unorm.Get(), f, true, &v);
    std::snprintf(what, sizeof(what), "screen changes gate UNORM view after the change: verdict=%s -> %s",
                  simqvfr::screen_watch_text(v), v == ScreenWatch::compared && m ? "PASS" : "CHECK");
    check(v == ScreenWatch::compared && m, what);

    // Refusals: multisampled, an array view, more than kScreens.
    const Screen ms = make_screen(64, 32, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, 4);
    const Screen arr = make_screen(64, 32, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 2);
    ScreenWatch vm = ScreenWatch::count, va = ScreenWatch::count;
    sc.watch(context.Get(), ms.srv.Get(), f, true, &vm);
    sc.watch(context.Get(), arr.srv.Get(), f, true, &va);
    std::snprintf(what, sizeof(what), "screen changes gate refused: multisampled=%s, array=%s -> %s",
                  simqvfr::screen_watch_text(vm), simqvfr::screen_watch_text(va),
                  vm == ScreenWatch::multisampled && va == ScreenWatch::notPlain ? "PASS" : "CHECK");
    check(vm == ScreenWatch::multisampled && va == ScreenWatch::notPlain, what);
    std::vector<Screen> many;
    int full = 0, firsts = 0;
    for (int i = 0; i < simqvfr::ScreenChanges::kScreens; ++i) {  // with `a`: one more than kScreens
        many.push_back(make_screen(16 + i, 16, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT));
        sc.watch(context.Get(), many.back().srv.Get(), f, true, &v);
        full += v == ScreenWatch::full ? 1 : 0;
        firsts += v == ScreenWatch::first ? 1 : 0;
    }
    std::snprintf(what, sizeof(what),
                  "screen changes gate cap: %d first, %d refused (kScreens %d, with one watched) -> %s", firsts, full,
                  simqvfr::ScreenChanges::kScreens,
                  firsts == simqvfr::ScreenChanges::kScreens - 1 && full == 1 ? "PASS" : "CHECK");
    check(firsts == simqvfr::ScreenChanges::kScreens - 1 && full == 1, what);
    // A float screen compares too.
    paint(many[0], 0.2f, {1, 1, 5, 5}, 4.0f);
    ++f;
    m = sc.watch(context.Get(), many[0].srv.Get(), f, true, &v);
    ComPtr<ID3D11Resource> floatMask;
    if (m) m->GetResource(&floatMask);
    const unsigned floatLit = floatMask ? lit(read_back<uint8_t>(floatMask.Get(), 16, 16)) : 0;
    std::snprintf(
        what, sizeof(what), "screen changes gate float format: verdict=%s lit=%u (16; the clear's 0 before) -> %s",
        simqvfr::screen_watch_text(v), floatLit, v == ScreenWatch::compared && floatLit >= 16 ? "PASS" : "CHECK");
    check(v == ScreenWatch::compared && floatLit >= 16, what);
    sc.release();
}

void hold_checks() {
    simqvfr::ScreenChanges sc;
    const Screen s = make_screen(32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM);
    ScreenWatch v = ScreenWatch::count;
    uint64_t f = 100;
    paint(s, 0);
    sc.watch(context.Get(), s.srv.Get(), f++, true, &v);
    // A camera page: everything changes every frame. Held after holdFrames compares (counts a few frames late).
    int heldAt = -1;
    for (int i = 0; i < 12; ++i, ++f) {
        paint(s, (i & 1) ? 0.2f : 0.8f);
        sc.watch(context.Get(), s.srv.Get(), f, true, &v);
        settle(sc, f);
        if (v == ScreenWatch::held && heldAt < 0) heldAt = i;
    }
    std::snprintf(what, sizeof(what),
                  "screen changes gate hold: held from the %dth whole change (holdFrames %u), holds=%llu -> %s",
                  heldAt + 1, sc.options().holdFrames, static_cast<unsigned long long>(sc.stats().holds),
                  heldAt >= 0 && heldAt <= 5 && sc.stats().holds == 1 ? "PASS" : "CHECK");
    check(heldAt >= 0 && heldAt <= 5 && sc.stats().holds == 1, what);
    // Between the thresholds (40% changed each frame): no flip either way.
    int releasedEarly = 0;
    for (int i = 0; i < 40; ++i, ++f) {
        paint(s, 0, {0, 0, 32, (i & 1) ? 13 : 12}, (i & 1) ? 0.6f : 0.3f);
        sc.watch(context.Get(), s.srv.Get(), f, true, &v);
        settle(sc, f);
        releasedEarly += v != ScreenWatch::held ? 1 : 0;
    }
    std::snprintf(what, sizeof(what),
                  "screen changes gate hysteresis: 40 compares at ~40%% changed: not held %d times, "
                  "releases=%llu -> %s",
                  releasedEarly, static_cast<unsigned long long>(sc.stats().releases),
                  releasedEarly == 0 && sc.stats().releases == 0 ? "PASS" : "CHECK");
    check(releasedEarly == 0 && sc.stats().releases == 0, what);
    // Small changes (a digit): released after releaseFrames compares.
    int releasedAt = -1;
    for (int i = 0; i < 50; ++i, ++f) {
        paint(s, 0, {0, 0, 4, 4}, (i & 1) ? 0.6f : 0.3f);
        sc.watch(context.Get(), s.srv.Get(), f, true, &v);
        settle(sc, f);
        if (v == ScreenWatch::compared && releasedAt < 0) releasedAt = i;
    }
    std::snprintf(what, sizeof(what),
                  "screen changes gate release: marked again from the %dth small change (releaseFrames "
                  "%u), releases=%llu -> %s",
                  releasedAt + 1, sc.options().releaseFrames, static_cast<unsigned long long>(sc.stats().releases),
                  releasedAt >= 29 && releasedAt <= 34 && sc.stats().releases == 1 ? "PASS" : "CHECK");
    check(releasedAt >= 29 && releasedAt <= 34 && sc.stats().releases == 1, what);
    sc.release();
}

void keep_and_state_checks() {
    // keepFrames 2: the change's texels stay lit one frame more, even without a redraw.
    simqvfr::ScreenChanges sc;
    simqvfr::ScreenChangeOptions o;
    o.keepFrames = 2;
    sc.options(o);
    const Screen s = make_screen(32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM);
    ScreenWatch v[4] = {};
    paint(s, 0);
    sc.watch(context.Get(), s.srv.Get(), 1, true, &v[0]);
    paint(s, 0, {0, 0, 8, 8});
    ID3D11ShaderResourceView* m = sc.watch(context.Get(), s.srv.Get(), 2, true, &v[1]);
    ComPtr<ID3D11Resource> mr;
    if (m) m->GetResource(&mr);
    const unsigned at2 = mr ? lit(read_back<uint8_t>(mr.Get(), 32, 32)) : 0;
    sc.watch(context.Get(), s.srv.Get(), 3, false, &v[2]);
    const unsigned at3 = mr ? lit(read_back<uint8_t>(mr.Get(), 32, 32)) : 0;
    sc.watch(context.Get(), s.srv.Get(), 4, false, &v[3]);
    std::snprintf(
        what, sizeof(what), "screen changes gate keep 2: lit %u, then %u (%s) without a redraw, then %s -> %s", at2,
        at3, simqvfr::screen_watch_text(v[2]), simqvfr::screen_watch_text(v[3]),
        at2 == 64 && at3 == 64 && v[2] == ScreenWatch::compared && v[3] == ScreenWatch::unchanged ? "PASS" : "CHECK");
    check(at2 == 64 && at3 == 64 && v[2] == ScreenWatch::compared && v[3] == ScreenWatch::unchanged, what);
    sc.release();

    // The compute state put back: a shader, a constant buffer, two views, three UAVs of the "game's".
    simqvfr::ScreenChanges st;
    const ComPtr<ID3DBlob> csCode = compile(
        "RWTexture2D<float> u : register(u0); [numthreads(1,1,1)] void main() "
        "{ u[uint2(0,0)] = 1; }\n",
        "main", "cs_5_0");
    ComPtr<ID3D11ComputeShader> cs;
    device->CreateComputeShader(csCode->GetBufferPointer(), csCode->GetBufferSize(), nullptr, &cs);
    ComPtr<ID3D11Buffer> cb;
    const D3D11_BUFFER_DESC bd{16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    device->CreateBuffer(&bd, nullptr, &cb);
    const ComPtr<ID3D11Texture2D> ut =
        texture(4, 4, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE);
    ComPtr<ID3D11UnorderedAccessView> uav;
    device->CreateUnorderedAccessView(ut.Get(), nullptr, &uav);
    const Screen other = make_screen(8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM);
    context->CSSetShader(cs.Get(), nullptr, 0);
    context->CSSetConstantBuffers(0, 1, cb.GetAddressOf());
    ID3D11ShaderResourceView* gameSrvs[2] = {other.srv.Get(), other.srv.Get()};
    context->CSSetShaderResources(0, 2, gameSrvs);
    ID3D11UnorderedAccessView* gameUavs[3] = {nullptr, nullptr, uav.Get()};
    context->CSSetUnorderedAccessViews(0, 3, gameUavs, nullptr);
    paint(s, 0);
    st.watch(context.Get(), s.srv.Get(), 1, true, &v[0]);
    paint(s, 0.5f);
    st.watch(context.Get(), s.srv.Get(), 2, true, &v[1]);
    ComPtr<ID3D11ComputeShader> csNow;
    ComPtr<ID3D11Buffer> cbNow;
    ID3D11ShaderResourceView* srvsNow[2] = {};
    ID3D11UnorderedAccessView* uavsNow[3] = {};
    context->CSGetShader(&csNow, nullptr, nullptr);
    context->CSGetConstantBuffers(0, 1, &cbNow);
    context->CSGetShaderResources(0, 2, srvsNow);
    context->CSGetUnorderedAccessViews(0, 3, uavsNow);
    const bool restored = v[1] == ScreenWatch::compared && csNow.Get() == cs.Get() && cbNow.Get() == cb.Get() &&
                          srvsNow[0] == other.srv.Get() && srvsNow[1] == other.srv.Get() && !uavsNow[0] &&
                          !uavsNow[1] && uavsNow[2] == uav.Get();
    std::snprintf(what, sizeof(what),
                  "screen changes gate state: compare ran (%s), the compute shader, b0, t0-t1 and u0-u2 "
                  "as the game bound them=%d -> %s",
                  simqvfr::screen_watch_text(v[1]), restored ? 1 : 0, restored ? "PASS" : "CHECK");
    check(restored, what);
    for (auto* p : srvsNow)
        if (p) p->Release();
    for (auto* p : uavsNow)
        if (p) p->Release();
    context->CSSetShader(nullptr, nullptr, 0);
    ID3D11UnorderedAccessView* noUavs[3] = {};
    context->CSSetUnorderedAccessViews(0, 3, noUavs, nullptr);
    ID3D11ShaderResourceView* noSrvs[2] = {};
    context->CSSetShaderResources(0, 2, noSrvs);
    // The selectors: element = register.
    ID3D11ShaderResourceView* sel5 = st.selector(context.Get(), 5);
    ID3D11ShaderResourceView* sel32 = st.selector(context.Get(), 32);
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    if (sel5) sel5->GetDesc(&sv);
    std::snprintf(what, sizeof(what), "screen changes gate selector: t5's view starts at element %u, t32's %s -> %s",
                  sv.Buffer.FirstElement, sel32 ? "made" : "none",
                  sel5 && sv.Buffer.FirstElement == 5 && !sel32 ? "PASS" : "CHECK");
    check(sel5 && sv.Buffer.FirstElement == 5 && !sel32, what);
    st.release();
}

// The marked pixels' draw arguments' instance count now (~0u: none to read).
unsigned instances(simqvfr::ScreenChanges& sc) {
    ID3D11Buffer* b = sc.mark_args();
    if (!b) return ~0u;
    const D3D11_BUFFER_DESC sd{16, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
    ComPtr<ID3D11Buffer> st;
    device->CreateBuffer(&sd, nullptr, &st);
    context->CopyResource(st.Get(), b);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return ~0u;
    UINT got[4];
    std::memcpy(got, m.pData, sizeof(got));
    context->Unmap(st.Get(), 0);
    return got[0] == 3 ? got[1] : ~0u;
}

// A frame's second watch (the next pass): a mask only if this frame's compare wrote it; the arguments 0 in a frame
// without a compare, 1 once one screen of the frame lit a texel, whatever the others did.
void frame_mask_checks() {
    simqvfr::ScreenChanges sc;
    const Screen s = make_screen(16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM),
                 t = make_screen(20, 12, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM);
    ScreenWatch v1 = ScreenWatch::count, v2 = ScreenWatch::count;
    paint(s, 0);
    ID3D11ShaderResourceView* m1 = sc.watch(context.Get(), s.srv.Get(), 1, true, &v1);
    ID3D11ShaderResourceView* m2 = sc.watch(context.Get(), s.srv.Get(), 1, true, &v2);
    std::snprintf(what, sizeof(what), "screen changes gate first frame, second pass: %s then %s, mask %d -> %s",
                  simqvfr::screen_watch_text(v1), simqvfr::screen_watch_text(v2), m2 ? 1 : 0,
                  v1 == ScreenWatch::first && !m1 && !m2 ? "PASS" : "CHECK");
    check(v1 == ScreenWatch::first && !m1 && !m2, what);
    paint(s, 0.6f);
    sc.watch(context.Get(), s.srv.Get(), 2, true, &v1);  // a change: the mask lit, the arguments 1
    const unsigned lit2 = instances(sc);
    // Frame 3 skipped (its part not drawn), frame 4: back after the gap, kept anew: no mask for either pass, 0 args.
    paint(s, 0.2f);
    m1 = sc.watch(context.Get(), s.srv.Get(), 4, true, &v1);
    const unsigned afterGap = instances(sc);
    m2 = sc.watch(context.Get(), s.srv.Get(), 4, true, &v2);
    std::snprintf(what, sizeof(what),
                  "screen changes gate back after a gap: %s, second pass %s with mask %d; arguments "
                  "%u before, %u after -> %s",
                  simqvfr::screen_watch_text(v1), simqvfr::screen_watch_text(v2), m2 ? 1 : 0, lit2, afterGap,
                  !m1 && !m2 && lit2 == 1 && afterGap == 0 ? "PASS" : "CHECK");
    check(!m1 && !m2 && lit2 == 1 && afterGap == 0, what);
    // Two screens in a frame: the first lit, the second not: 1 stays. The frame after, no change anywhere: 0.
    paint(t, 0);
    sc.watch(context.Get(), t.srv.Get(), 4, true, &v1);  // (t seen first in frame 4)
    paint(s, 0.9f);
    sc.watch(context.Get(), s.srv.Get(), 5, true, &v1);
    sc.watch(context.Get(), t.srv.Get(), 5, true, &v2);
    const unsigned both = instances(sc);
    sc.watch(context.Get(), s.srv.Get(), 6, true, &v1);
    sc.watch(context.Get(), t.srv.Get(), 6, true, &v2);
    const unsigned quiet = instances(sc);
    std::snprintf(what, sizeof(what),
                  "screen changes gate two screens: first lit, second not: %u; next frame unchanged: "
                  "%u -> %s",
                  both, quiet, both == 1 && quiet == 0 ? "PASS" : "CHECK");
    check(both == 1 && quiet == 0, what);
    // reset(), then a compare of a change: 0 until it lights again.
    sc.reset();
    sc.watch(context.Get(), s.srv.Get(), 7, true, &v1);
    const unsigned afterReset = instances(sc);
    paint(s, 0.3f);
    sc.watch(context.Get(), s.srv.Get(), 8, true, &v1);
    const unsigned relit = instances(sc);
    std::snprintf(what, sizeof(what),
                  "screen changes gate reset, then a change: %u after the first watch, %u after the "
                  "change -> %s",
                  afterReset, relit, afterReset == 0 && relit == 1 ? "PASS" : "CHECK");
    check(afterReset == 0 && relit == 1, what);
    sc.release();
    // A held screen: its compares still light the arguments (the pass draws, nothing is marked: no mask handed out).
    simqvfr::ScreenChanges hs;
    paint(s, 0);
    uint64_t f = 1;
    hs.watch(context.Get(), s.srv.Get(), f++, true, &v1);
    for (int i = 0; i < 6; ++i, ++f) {
        paint(s, (i & 1) ? 0.1f : 0.9f);
        hs.watch(context.Get(), s.srv.Get(), f, true, &v1);
        settle(hs, f);
    }
    paint(s, 0.5f);
    ID3D11ShaderResourceView* hm = hs.watch(context.Get(), s.srv.Get(), f, true, &v1);
    const unsigned held = instances(hs);
    std::snprintf(what, sizeof(what), "screen changes gate held screen: %s, mask %d, arguments %u -> %s",
                  simqvfr::screen_watch_text(v1), hm ? 1 : 0, held,
                  v1 == ScreenWatch::held && !hm && held == 1 ? "PASS" : "CHECK");
    check(v1 == ScreenWatch::held && !hm && held == 1, what);
    hs.release();
}

// Gaps: a screen not drawn into (a paused replay) for 8, 300 and 1000 frames while its part is drawn: no compare, the
// change after marked exactly; its part not drawn either: the copy kept, the change after marked exactly; drawn into
// while unwatched: kept anew, nothing marked (the control); a held screen held through a gap; unwatched for
// kUnseenFrames: its entry given back.
void gap_checks() {
    simqvfr::ScreenChanges sc;
    const Screen s = make_screen(32, 16, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM);
    ScreenWatch v = ScreenWatch::count;
    // The mask's texels lit and those outside the box {4, 2, 12, 8} (48 texels).
    const auto box_lit = [&](ID3D11ShaderResourceView* m, unsigned& outside) {
        outside = 0;
        if (!m) return 0u;
        ComPtr<ID3D11Resource> r;
        m->GetResource(&r);
        const std::vector<uint8_t> mask = read_back<uint8_t>(r.Get(), 32, 16);
        for (UINT y = 0; y < 16 && !mask.empty(); ++y)
            for (UINT x = 0; x < 32; ++x)
                outside += mask[size_t(y) * 32 + x] > 127 && !(x >= 4 && x < 12 && y >= 2 && y < 8) ? 1 : 0;
        return lit(mask);
    };
    uint64_t f = 1;
    paint(s, 0.2f);
    sc.watch(context.Get(), s.srv.Get(), f++, true, &v);
    float level = 0.9f;
    for (const int pause : {8, 300, 1000}) {
        const uint64_t before = sc.stats().compares;
        bool unchanged = true;
        for (int i = 0; i < pause; ++i, ++f)
            unchanged = !sc.watch(context.Get(), s.srv.Get(), f, false, &v) && v == ScreenWatch::unchanged && unchanged;
        const uint64_t paused = sc.stats().compares - before;
        paint(s, 0.2f, {4, 2, 12, 8}, level);
        ID3D11ShaderResourceView* m = sc.watch(context.Get(), s.srv.Get(), f++, true, &v);
        unsigned outside = 0;
        const unsigned n = box_lit(m, outside);
        const bool ok = unchanged && paused == 0 && v == ScreenWatch::compared && n == 48 && outside == 0;
        std::snprintf(what, sizeof(what),
                      "screen changes gate paused %d: all unchanged %d, compares %llu; on resume %s, lit %u/48, "
                      "outside %u -> %s",
                      pause, unchanged, static_cast<unsigned long long>(paused), simqvfr::screen_watch_text(v), n,
                      outside, ok ? "PASS" : "CHECK");
        check(ok, what);
        level = level > 0.5f ? 0.3f : 0.9f;
    }
    // Its part not drawn for 100 frames either (no watch), nor the screen drawn into: the copy kept.
    f += 100;
    const ID3D11ShaderResourceView* quiet = sc.watch(context.Get(), s.srv.Get(), f++, false, &v);
    const ScreenWatch back = v;
    paint(s, 0.2f, {4, 2, 12, 8}, level);
    ID3D11ShaderResourceView* m = sc.watch(context.Get(), s.srv.Get(), f++, true, &v);
    unsigned outside = 0;
    const unsigned n = box_lit(m, outside);
    const bool keptOk =
        !quiet && back == ScreenWatch::unchanged && v == ScreenWatch::compared && n == 48 && outside == 0;
    std::snprintf(what, sizeof(what),
                  "screen changes gate unwatched gap: back %s, then the change %s, lit %u/48, outside %u -> %s",
                  simqvfr::screen_watch_text(back), simqvfr::screen_watch_text(v), n, outside,
                  keptOk ? "PASS" : "CHECK");
    check(keptOk, what);
    // Control: drawn into while unwatched (its content moved on without the copy): kept anew, nothing marked.
    f += 100;
    level = level > 0.5f ? 0.3f : 0.9f;
    paint(s, 0.2f, {4, 2, 12, 8}, level);
    m = sc.watch(context.Get(), s.srv.Get(), f++, true, &v);
    std::snprintf(what, sizeof(what),
                  "screen changes gate unwatched gap control: drawn into meanwhile: %s, mask %d -> %s",
                  simqvfr::screen_watch_text(v), m ? 1 : 0, m ? "CHECK" : "FAIL as it must");
    check(!m && v == ScreenWatch::first, what);
    // Unwatched for kUnseenFrames: given back at frame_end, then seen anew.
    const uint64_t last = f - 1;  // (its last watch)
    sc.frame_end(last + simqvfr::ScreenChanges::kUnseenFrames);
    const int afterShort = sc.watched();
    sc.frame_end(last + simqvfr::ScreenChanges::kUnseenFrames + 1);
    const int afterLong = sc.watched();
    sc.watch(context.Get(), s.srv.Get(), last + simqvfr::ScreenChanges::kUnseenFrames + 2, false, &v);
    std::snprintf(what, sizeof(what),
                  "screen changes gate unseen: watched %d after %llu frames, %d after one more, then %s -> %s",
                  afterShort, static_cast<unsigned long long>(simqvfr::ScreenChanges::kUnseenFrames), afterLong,
                  simqvfr::screen_watch_text(v),
                  afterShort == 1 && afterLong == 0 && v == ScreenWatch::first ? "PASS" : "CHECK");
    check(afterShort == 1 && afterLong == 0 && v == ScreenWatch::first, what);
    // kept(): its copy compared with at a watch in the frame after its last watch, not after a gap (its watch then
    // starts again if it was drawn into).
    const uint64_t seen = last + simqvfr::ScreenChanges::kUnseenFrames + 2;
    const bool keptNext = sc.kept(s.tex.Get(), seen + 1), keptLater = sc.kept(s.tex.Get(), seen + 2);
    std::snprintf(what, sizeof(what), "screen changes gate kept: for the next frame %d, after a gap %d -> %s", keptNext,
                  keptLater, keptNext && !keptLater ? "PASS" : "CHECK");
    check(keptNext && !keptLater, what);
    // forget(): the game's side says it is no screen now: given back at once.
    sc.forget(s.tex.Get());
    std::snprintf(what, sizeof(what), "screen changes gate forget: kept %d before, %d after, watched %d -> %s",
                  keptNext, sc.kept(s.tex.Get(), seen + 1), sc.watched(),
                  keptNext && !sc.kept(s.tex.Get(), seen + 1) && sc.watched() == 0 ? "PASS" : "CHECK");
    check(keptNext && !sc.kept(s.tex.Get(), seen + 1) && sc.watched() == 0, what);
    sc.release();
    // Held (a camera page), then a gap of 300 frames neither watched (its part not drawn) nor drawn into: back, not
    // drawn into since; still held on its next change everywhere.
    simqvfr::ScreenChanges hs;
    f = 1;
    paint(s, 0);
    hs.watch(context.Get(), s.srv.Get(), f++, true, &v);
    for (int i = 0; i < 8; ++i, ++f) {
        paint(s, (i & 1) ? 0.2f : 0.8f);
        hs.watch(context.Get(), s.srv.Get(), f, true, &v);
        settle(hs, f);
    }
    const ScreenWatch beforeGap = v;
    f += 300;
    ScreenWatch backAfter = ScreenWatch::count;
    hs.watch(context.Get(), s.srv.Get(), f++, false, &backAfter);
    paint(s, 0.5f);
    m = hs.watch(context.Get(), s.srv.Get(), f, true, &v);
    const bool heldOk =
        beforeGap == ScreenWatch::held && backAfter == ScreenWatch::unchanged && v == ScreenWatch::held && !m;
    std::snprintf(what, sizeof(what),
                  "screen changes gate held through a gap: %s before, back after 300 unwatched frames %s, then %s, "
                  "mask %d -> %s",
                  simqvfr::screen_watch_text(beforeGap), simqvfr::screen_watch_text(backAfter),
                  simqvfr::screen_watch_text(v), m ? 1 : 0, heldOk ? "PASS" : "CHECK");
    check(heldOk, what);
    hs.release();
}

// reset() (the game's side off): every screen forgotten, a count on its way dropped; on again, seen anew.
void reset_checks() {
    simqvfr::ScreenChanges sc;
    const Screen s = make_screen(16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM);
    ScreenWatch v = ScreenWatch::count;
    paint(s, 0);
    sc.watch(context.Get(), s.srv.Get(), 1, true, &v);
    paint(s, 0.7f);
    sc.watch(context.Get(), s.srv.Get(), 2, true, &v);  // 256 texels changed, on its way
    sc.reset();
    settle(sc, 2);
    ScreenWatch again = ScreenWatch::count;
    sc.watch(context.Get(), s.srv.Get(), 3, true, &again);
    std::snprintf(what, sizeof(what), "screen changes gate reset: changed texels counted %llu (dropped), then %s -> %s",
                  static_cast<unsigned long long>(sc.stats().changedTexels), simqvfr::screen_watch_text(again),
                  sc.stats().changedTexels == 0 && again == ScreenWatch::first ? "PASS" : "CHECK");
    check(sc.stats().changedTexels == 0 && again == ScreenWatch::first, what);
    sc.release();
}

// The device gone (released, a new one made): the service starts again on the new one.
void device_checks() {
    simqvfr::ScreenChanges sc;
    const Screen s = make_screen(16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM);
    ScreenWatch v = ScreenWatch::count;
    sc.watch(context.Get(), s.srv.Get(), 1, true, &v);
    ComPtr<ID3D11Device> second;
    ComPtr<ID3D11DeviceContext> secondContext;
    D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &second, nullptr,
                      &secondContext);
    ComPtr<ID3D11Texture2D> t2;
    D3D11_TEXTURE2D_DESC d{};
    s.tex->GetDesc(&d);
    second->CreateTexture2D(&d, nullptr, &t2);
    ComPtr<ID3D11ShaderResourceView> v2;
    second->CreateShaderResourceView(t2.Get(), nullptr, &v2);
    ScreenWatch onSecond = ScreenWatch::count, again = ScreenWatch::count;
    sc.watch(secondContext.Get(), v2.Get(), 2, true, &onSecond);
    sc.watch(secondContext.Get(), v2.Get(), 3, true, &again);
    sc.frame_end(3);
    sc.release();
    std::snprintf(what, sizeof(what), "screen changes gate new device: on it %s, then %s; released -> %s",
                  simqvfr::screen_watch_text(onSecond), simqvfr::screen_watch_text(again),
                  onSecond == ScreenWatch::first && again == ScreenWatch::compared ? "PASS" : "CHECK");
    check(onSecond == ScreenWatch::first && again == ScreenWatch::compared, what);
}

// ---- ScreenMarkVectors ----

void vectors_checks() {
    constexpr UINT W = 32, H = 16;
    for (int msaa = 0; msaa < 2; ++msaa) {
        for (int indirect = 0; indirect < 2; ++indirect) {  // drawn directly, or by the compares' arguments
            simqvfr::ScreenMarkVectors pass;
            // The slots: a view at x 8 of a 48-wide texture; words 3 | mark at (10..13, 5..8) of the view, 3 elsewhere
            // in 0..16, 0 beyond.
            constexpr UINT SW = 48;
            std::vector<uint16_t> words(size_t(SW) * H, 0);
            const auto marked = [](UINT x, UINT y) { return x >= 10 && x < 14 && y >= 5 && y < 9; };
            for (UINT y = 0; y < H; ++y)
                for (UINT x = 0; x < W; ++x)
                    words[size_t(y) * SW + 8 + x] = static_cast<uint16_t>(x < 16 ? 3 : 0) | (marked(x, y) ? 0x8000 : 0);
            ComPtr<ID3D11Texture2D> slots;
            ComPtr<ID3D11ShaderResourceView> slotsSrv;
            if (msaa) {  // drawn: a quad per marked texel isn't needed; clear-by-draw of a constant per region
                slots = texture(SW, H, DXGI_FORMAT_R16_UINT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 1,
                                1, 4);
                ComPtr<ID3D11RenderTargetView> rtv;
                device->CreateRenderTargetView(slots.Get(), nullptr, &rtv);
                ComPtr<ID3D11DeviceContext1> c1;
                context.As(&c1);
                const float three[4] = {3, 0, 0, 0}, mark[4] = {float(3 | 0x8000), 0, 0, 0}, zero[4] = {};
                context->ClearRenderTargetView(rtv.Get(), zero);
                const D3D11_RECT left{8, 0, 8 + 16, LONG(H)}, box{8 + 10, 5, 8 + 14, 9};
                c1->ClearView(rtv.Get(), three, &left, 1);
                c1->ClearView(rtv.Get(), mark, &box, 1);
            } else {
                slots = texture(SW, H, DXGI_FORMAT_R16_UINT, D3D11_BIND_SHADER_RESOURCE, 1, 1, 1, words.data(), SW * 2);
            }
            device->CreateShaderResourceView(slots.Get(), nullptr, &slotsSrv);
            const ComPtr<ID3D11Texture2D> vectors =
                texture(W, H, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
            ComPtr<ID3D11RenderTargetView> vrtv;
            device->CreateRenderTargetView(vectors.Get(), nullptr, &vrtv);
            const float motion[4] = {1.5f, -0.5f, 0, 0};
            context->ClearRenderTargetView(vrtv.Get(), motion);
            simqvfr::MarkVectorsInputs in;
            in.slots = slotsSrv.Get();
            in.x = 8, in.y = 0, in.width = W, in.height = H;
            in.vectors = vrtv.Get();
            ComPtr<ID3D11Buffer> args;
            const auto make_args = [&](UINT instances) {
                const UINT a[4] = {3, instances, 0, 0};
                const D3D11_BUFFER_DESC ad{16, D3D11_USAGE_DEFAULT, 0, 0, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, 0};
                const D3D11_SUBRESOURCE_DATA ai{a, 0, 0};
                args.Reset();
                device->CreateBuffer(&ad, &ai, &args);
            };
            if (indirect) {  // no instance first (a frame without a change): nothing written
                make_args(0);
                in.indirect = args.Get();
                pass.apply(context.Get(), in);
                const std::vector<uint16_t> idle = read_back<uint16_t>(vectors.Get(), W, H, 0, 4);
                unsigned changedAny = 0;
                for (size_t i = 0; i + 1 < idle.size(); i += 2)
                    changedAny += DirectX::PackedVector::XMConvertHalfToFloat(idle[i]) != 1.5f ? 1 : 0;
                std::snprintf(what, sizeof(what),
                              "screen changes gate vectors %s indirect, no instance: %u written -> %s",
                              msaa ? "MS" : "SS", changedAny, changedAny == 0 && !idle.empty() ? "PASS" : "CHECK");
                check(changedAny == 0 && !idle.empty(), what);
                make_args(1);
                in.indirect = args.Get();
            }
            const bool ran = pass.apply(context.Get(), in);
            const std::vector<uint16_t> got = read_back<uint16_t>(vectors.Get(), W, H, 0, 4);
            const float farV = simqvfr::screen_far_vector(W);
            unsigned farIn = 0, farOut = 0, keptOut = 0;
            for (UINT y = 0; y < H && !got.empty(); ++y)
                for (UINT x = 0; x < W; ++x) {
                    const float vx = DirectX::PackedVector::XMConvertHalfToFloat(got[(size_t(y) * W + x) * 2]);
                    const float vy = DirectX::PackedVector::XMConvertHalfToFloat(got[(size_t(y) * W + x) * 2 + 1]);
                    const bool want = marked(x, y);
                    const bool isFar = vx == farV && vy == 0;
                    farIn += want && isFar ? 1 : 0;
                    farOut += !want && isFar ? 1 : 0;
                    keptOut += !want && vx == 1.5f && vy == -0.5f ? 1 : 0;
                }
            const unsigned want = 16;
            const bool ok = ran && farIn == want && farOut == 0 && keptOut == W * H - want;
            std::snprintf(what, sizeof(what),
                          "screen changes gate vectors %s %s: far=%u/%u at the marks, %u elsewhere, "
                          "kept %u/%u -> %s",
                          msaa ? "MS" : "SS", indirect ? "indirect, 1 instance" : "direct", farIn, want, farOut,
                          keptOut, W * H - want, ok ? "PASS" : "CHECK");
            check(ok, what);
            if (!msaa && !indirect) {  // control: mark bit 0x4000 (not the twin's): nothing far
                context->ClearRenderTargetView(vrtv.Get(), motion);
                in.markBit = 0x4000;
                pass.apply(context.Get(), in);
                const std::vector<uint16_t> none = read_back<uint16_t>(vectors.Get(), W, H, 0, 4);
                unsigned farAny = 0;
                for (size_t i = 0; i + 1 < none.size(); i += 2)
                    farAny += DirectX::PackedVector::XMConvertHalfToFloat(none[i]) == farV ? 1 : 0;
                std::snprintf(what, sizeof(what), "screen changes gate vectors control: another bit: far=%u -> %s",
                              farAny, farAny == 0 ? "FAIL as it must" : "CHECK");
                check(farAny == 0, what);
            }
            pass.release();
        }
    }
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                                 nullptr, &context))) {
        check(false, "a WARP device");
        return test_result();
    }
    twin_checks();
    twin_shape_checks();
    watch_checks();
    hold_checks();
    keep_and_state_checks();
    frame_mask_checks();
    gap_checks();
    reset_checks();
    device_checks();
    vectors_checks();
    context->ClearState();
    context->Flush();
    return test_result();
}
