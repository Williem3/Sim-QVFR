// Offline check of the second-view vertex shader edits (engine/dxbc_patch.h) on a WARP device: shaders compiled here
// are converted, created, and their outputs streamed out. add_second_view (NVIDIA's): SV_Position exactly as before,
// NV_XYZW_RIGHT the clip remap of it, NV_VIEWPORT_MASK its value. add_instanced_view (any GPU): drawn with twice the
// instances, view 0 the original's SV_Position bit for bit in viewport 0, view 1 its remap in viewport 1, the game's own
// instance kept; one rasterized pair on a debug device. The checksum is checked against the compiler's.
//
//   sim_qvfr_tests dxbc_patch_test [folder of a game's VS_*.dxbc]   (also every shader there both ways; the game's code: local only)
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include <windows.h>
#include <d3d11.h>
#include <d3d11sdklayers.h>
#include <d3d11shader.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include "engine/dxbc_patch.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;
namespace dxbc = simqvfr::dxbc;

namespace {

D3D_DRIVER_TYPE driverType = D3D_DRIVER_TYPE_WARP;  // --hardware: this PC's GPU

std::vector<uint8_t> compile(const char* source, const char* profile) {
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(source, std::strlen(source), "test", nullptr, nullptr, "main", profile,
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors))) {
        std::printf("     compile failed: %s\n", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
        return {};
    }
    const auto* p = static_cast<const uint8_t*>(code->GetBufferPointer());
    return {p, p + code->GetBufferSize()};
}

// A matrix in b0, the position from it; position at o0, or o1 (`late`) after a texcoord; `pieces`: xy and zw apart.
const char* kShader = R"(
cbuffer C : register(b0) { float4x4 m; float4 k; }
struct Out {
#ifdef LATE
    float4 t : TEXCOORD0;
#endif
    float4 pos : SV_Position;
#ifndef LATE
    float4 t : TEXCOORD0;
#endif
};
Out main(float4 p : POSITION) {
    Out o;
    float4 c = mul(p, m);
#ifdef PIECES
    o.pos.xy = c.xy * k.x;
    o.pos.zw = c.zw + k.y;
#else
    o.pos = c;
#endif
    o.t = p * 2;
    return o;
}
)";

const char* kPassThrough = "float4 main(float4 p : POSITION) : SV_Position { return p; }";

std::string with_defines(const char* defines) { return std::string(defines) + kShader; }

// N texcoord outputs after the position (N + 1 registers).
std::string many_outputs(int n) {
    std::string s = "struct Out { float4 pos : SV_Position;";
    for (int i = 0; i < n; ++i)
        s += " float4 t" + std::to_string(i) + " : TEXCOORD" + std::to_string(i) + ";";
    s += " }; Out main(float4 p : POSITION) { Out o; o.pos = p;";
    for (int i = 0; i < n; ++i)
        s += " o.t" + std::to_string(i) + " = p * " + std::to_string(i + 2) + ";";
    return s + " return o; }";
}

struct Gpu {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
};

struct Streamed {
    bool ok = false;
    float pos[3][4] = {}, right[3][4] = {};
    uint32_t mask[3] = {};
};

// Draws three points through `vs` with stream output of its position, and for a converted shader the second view's
// position and the mask; returns what was written.
Streamed stream(Gpu& g, const std::vector<uint8_t>& vs, bool converted, const float (&m)[16], const float (&k)[4],
                const float (&remap)[4], const float (&points)[3][4]) {
    Streamed s;
    ComPtr<ID3D11VertexShader> shader;
    if (FAILED(g.device->CreateVertexShader(vs.data(), vs.size(), nullptr, &shader)))
        return s;
    std::vector<D3D11_SO_DECLARATION_ENTRY> decl = {{0, "SV_POSITION", 0, 0, 4, 0}};
    UINT stride = 16;
    if (converted) {
        decl.push_back({0, dxbc::kRightSemantic, 0, 0, 4, 0});
        decl.push_back({0, dxbc::kMaskSemantic, 0, 0, 1, 0});
        stride = 36;
    }
    ComPtr<ID3D11GeometryShader> so;
    const HRESULT hr = g.device->CreateGeometryShaderWithStreamOutput(vs.data(), vs.size(), decl.data(),
                                                                      static_cast<UINT>(decl.size()), &stride, 1,
                                                                      D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &so);
    if (FAILED(hr)) {
        std::printf("     stream output shader not created (0x%08lx, %s)\n", static_cast<unsigned long>(hr),
                    converted ? "converted" : "original");
        char dump[MAX_PATH] = {};
        if (GetEnvironmentVariableA("DXBC_PATCH_DUMP", dump, MAX_PATH)) {  // the shader, for D3DDisassemble
            FILE* f = nullptr;
            if (fopen_s(&f, dump, "wb") == 0 && f) {
                std::fwrite(vs.data(), 1, vs.size(), f);
                std::fclose(f);
            }
        }
        return s;
    }
    const D3D11_INPUT_ELEMENT_DESC element = {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0,
                                              D3D11_INPUT_PER_VERTEX_DATA, 0};
    ComPtr<ID3D11InputLayout> layout;
    if (FAILED(g.device->CreateInputLayout(&element, 1, vs.data(), vs.size(), &layout)))
        return s;
    D3D11_BUFFER_DESC bd = {sizeof(points), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
    const D3D11_SUBRESOURCE_DATA init = {points, 0, 0};
    ComPtr<ID3D11Buffer> vb, cb, remapCb, out, staging;
    float constants[20];
    std::memcpy(constants, m, sizeof(m));
    std::memcpy(constants + 16, k, sizeof(k));
    const D3D11_SUBRESOURCE_DATA cInit = {constants, 0, 0}, rInit = {remap, 0, 0};
    D3D11_BUFFER_DESC cd = {sizeof(constants), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    D3D11_BUFFER_DESC rd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    D3D11_BUFFER_DESC od = {stride * 3, D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT, 0, 0, 0};
    D3D11_BUFFER_DESC sd = {stride * 3, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
    if (FAILED(g.device->CreateBuffer(&bd, &init, &vb)) || FAILED(g.device->CreateBuffer(&cd, &cInit, &cb)) ||
        FAILED(g.device->CreateBuffer(&rd, &rInit, &remapCb)) || FAILED(g.device->CreateBuffer(&od, nullptr, &out)) ||
        FAILED(g.device->CreateBuffer(&sd, nullptr, &staging)))
        return s;
    const UINT vbStride = 16, offset = 0;
    g.context->IASetInputLayout(layout.Get());
    g.context->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &vbStride, &offset);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
    g.context->VSSetShader(shader.Get(), nullptr, 0);
    g.context->VSSetConstantBuffers(0, 1, cb.GetAddressOf());
    g.context->VSSetConstantBuffers(13, 1, remapCb.GetAddressOf());
    g.context->GSSetShader(so.Get(), nullptr, 0);
    g.context->PSSetShader(nullptr, nullptr, 0);
    g.context->SOSetTargets(1, out.GetAddressOf(), &offset);
    g.context->Draw(3, 0);
    ID3D11Buffer* none = nullptr;
    g.context->SOSetTargets(1, &none, &offset);
    g.context->CopyResource(staging.Get(), out.Get());
    D3D11_MAPPED_SUBRESOURCE map;
    if (FAILED(g.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map)))
        return s;
    for (int v = 0; v < 3; ++v) {
        const auto* row = reinterpret_cast<const uint8_t*>(map.pData) + v * stride;
        std::memcpy(s.pos[v], row, 16);
        if (converted) {
            std::memcpy(s.right[v], row + 16, 16);
            std::memcpy(&s.mask[v], row + 32, 4);
        }
    }
    g.context->Unmap(staging.Get(), 0);
    s.ok = true;
    return s;
}

bool close(float a, float b) { return std::fabs(a - b) <= 1e-5f * (1 + std::fabs(a)); }

// One shader through the edit and the stream output, against the unconverted one.
void run_case(Gpu& g, const char* name, const std::vector<uint8_t>& original, uint32_t expectedPositionRegister) {
    char what[160];
    if (original.empty()) {
        std::snprintf(what, sizeof(what), "%s: compiled", name);
        check(false, what);
        return;
    }
    const dxbc::SecondView sv = dxbc::add_second_view(original.data(), original.size());
    std::snprintf(what, sizeof(what), "%s: converted (SV_Position o%u, %d writes; right o%u, mask o%u)%s%s", name,
                  sv.positionRegister, sv.positionWrites, sv.rightRegister, sv.maskRegister,
                  sv.error.empty() ? "" : ": ", sv.error.c_str());
    check(!sv.bytecode.empty() && sv.positionRegister == expectedPositionRegister, what);
    if (sv.bytecode.empty())
        return;
    std::snprintf(what, sizeof(what), "%s: the converted container's checksum", name);
    check(dxbc::checksum_ok(sv.bytecode.data(), sv.bytecode.size()), what);

    const float m[16] = {1.5f, 0.1f, 0, 0, 0.2f, 1.25f, 0, 0, 0.3f, -0.4f, 1.01f, 1, 0.5f, 0.25f, -0.1f, 0};
    const float k[4] = {0.75f, 0.125f, 0, 0};
    const float remap[4] = {2.5f, -0.5f, 3.0f, 0.75f};  // a, b, c, d
    const float points[3][4] = {{0.1f, 0.2f, 0.9f, 1}, {-0.7f, 0.4f, 2.5f, 1}, {0.3f, -0.6f, 7.0f, 1}};
    const Streamed before = stream(g, original, false, m, k, remap, points);
    const Streamed after = stream(g, sv.bytecode, true, m, k, remap, points);
    std::snprintf(what, sizeof(what), "%s: both created and streamed out", name);
    check(before.ok && after.ok, what);
    if (!before.ok || !after.ok)
        return;
    bool samePosition = true, rightOk = true, masksOk = true;
    for (int v = 0; v < 3; ++v) {
        samePosition = samePosition && std::memcmp(before.pos[v], after.pos[v], 16) == 0;
        const float* p = after.pos[v];
        const float expect[4] = {remap[0] * p[0] + remap[1] * p[3], remap[2] * p[1] + remap[3] * p[3], p[2], p[3]};
        for (int c = 0; c < 4; ++c)
            rightOk = rightOk && close(after.right[v][c], expect[c]);
        masksOk = masksOk && after.mask[v] == 0x00020001;
    }
    std::snprintf(what, sizeof(what), "%s: SV_Position bit-identical to the original's", name);
    check(samePosition, what);
    std::snprintf(what, sizeof(what), "%s: NV_XYZW_RIGHT = (a x + b w, c y + d w, z, w); e.g. %.4f %.4f %.4f %.4f", name,
                  after.right[1][0], after.right[1][1], after.right[1][2], after.right[1][3]);
    check(rightOk, what);
    std::snprintf(what, sizeof(what), "%s: NV_VIEWPORT_MASK 0x00020001 (view 0 in viewport 0, view 1 in 1)", name);
    check(masksOk, what);
    const dxbc::SecondView again = dxbc::add_second_view(sv.bytecode.data(), sv.bytecode.size());
    std::snprintf(what, sizeof(what), "%s: a converted shader isn't converted again", name);
    check(again.bytecode.empty() && again.error == "already converted", what);
}

// add_second_view's remap by instance (UE's instanced stereo, ACC: both eyes in one draw, eye = SV_InstanceID & 1):
// each instance's NV_XYZW_RIGHT from its own eye's remap (cb13[0] even, cb13[1] odd), SV_Position untouched.
void remap_by_instance_case(Gpu& g) {
    static const char kEyes[] = R"(
cbuffer C : register(b0) { float4 Shift; };
struct In { float4 p : POSITION; uint id : SV_InstanceID; };
float4 main(In i) : SV_Position { return i.p + float4(Shift.x * (float)(i.id & 1), Shift.y * (float)(i.id >> 1), 0, 0); }
)";
    const std::vector<uint8_t> original = compile(kEyes, "vs_5_0");
    dxbc::SecondViewOptions o;
    o.remapByInstance = true;
    o.maskOdd = 0x00040001;  // the right eye's view 1 to viewport 2 (ACC)
    const dxbc::SecondView sv = original.empty() ? dxbc::SecondView{} : dxbc::add_second_view(original.data(), original.size(), o);
    char what[200];
    std::snprintf(what, sizeof(what), "remap by instance: converted (SV_InstanceID v%u)%s%s", sv.instanceRegister,
                  sv.error.empty() ? "" : ": ", sv.error.c_str());
    check(!sv.bytecode.empty(), what);
    if (sv.bytecode.empty())
        return;
    check(dxbc::checksum_ok(sv.bytecode.data(), sv.bytecode.size()), "remap by instance: the container's checksum");
    // A shader without SV_InstanceID is refused for it
    const std::vector<uint8_t> passThrough = compile(kPassThrough, "vs_4_0");
    const dxbc::SecondView none = dxbc::add_second_view(passThrough.data(), passThrough.size(), o);
    check(none.bytecode.empty() && !none.error.empty(), "remap by instance: a shader without SV_InstanceID is refused");

    ComPtr<ID3D11VertexShader> vs;
    const D3D11_SO_DECLARATION_ENTRY decl[] = {{0, "SV_POSITION", 0, 0, 4, 0}, {0, dxbc::kRightSemantic, 0, 0, 4, 0},
                                               {0, dxbc::kMaskSemantic, 0, 0, 1, 0}};
    UINT stride = 36;
    ComPtr<ID3D11GeometryShader> so;
    ComPtr<ID3D11InputLayout> layout;
    const D3D11_INPUT_ELEMENT_DESC element = {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
    if (FAILED(g.device->CreateVertexShader(sv.bytecode.data(), sv.bytecode.size(), nullptr, &vs)) ||
        FAILED(g.device->CreateGeometryShaderWithStreamOutput(sv.bytecode.data(), sv.bytecode.size(), decl, 3, &stride, 1,
                                                               D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &so)) ||
        FAILED(g.device->CreateInputLayout(&element, 1, sv.bytecode.data(), sv.bytecode.size(), &layout))) {
        check(false, "remap by instance: created with stream output");
        return;
    }
    const float points[3][4] = {{0.1f, 0.2f, 0.9f, 1}, {-0.7f, 0.4f, 2.5f, 2}, {0.3f, -0.6f, 7.0f, 0.5f}};
    const float shift[4] = {0.25f, 0.5f, 0, 0};
    const float remap[8] = {2.5f, -0.5f, 3.0f, 0.75f, 1.5f, 0.25f, 2.0f, -0.125f};  // eye 0's (a, b, c, d), eye 1's
    constexpr UINT kInstances = 4;
    ComPtr<ID3D11Buffer> vb, cb, rcb, out, staging;
    const D3D11_BUFFER_DESC bd = {sizeof(points), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
    const D3D11_BUFFER_DESC cd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    const D3D11_BUFFER_DESC rd = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    const D3D11_BUFFER_DESC od = {stride * 3 * kInstances, D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT, 0, 0, 0};
    const D3D11_BUFFER_DESC sd = {stride * 3 * kInstances, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
    const D3D11_SUBRESOURCE_DATA vi = {points, 0, 0}, ci = {shift, 0, 0}, ri = {remap, 0, 0};
    if (FAILED(g.device->CreateBuffer(&bd, &vi, &vb)) || FAILED(g.device->CreateBuffer(&cd, &ci, &cb)) ||
        FAILED(g.device->CreateBuffer(&rd, &ri, &rcb)) || FAILED(g.device->CreateBuffer(&od, nullptr, &out)) ||
        FAILED(g.device->CreateBuffer(&sd, nullptr, &staging))) {
        check(false, "remap by instance: buffers");
        return;
    }
    const UINT vbStride = 16, offset = 0;
    g.context->IASetInputLayout(layout.Get());
    g.context->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &vbStride, &offset);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
    g.context->VSSetShader(vs.Get(), nullptr, 0);
    g.context->VSSetConstantBuffers(0, 1, cb.GetAddressOf());
    g.context->VSSetConstantBuffers(13, 1, rcb.GetAddressOf());
    g.context->GSSetShader(so.Get(), nullptr, 0);
    g.context->PSSetShader(nullptr, nullptr, 0);
    g.context->SOSetTargets(1, out.GetAddressOf(), &offset);
    g.context->DrawInstanced(3, kInstances, 0, 0);
    ID3D11Buffer* noneBuffer = nullptr;
    g.context->SOSetTargets(1, &noneBuffer, &offset);
    g.context->GSSetShader(nullptr, nullptr, 0);
    g.context->CopyResource(staging.Get(), out.Get());
    D3D11_MAPPED_SUBRESOURCE map;
    if (FAILED(g.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map))) {
        check(false, "remap by instance: read back");
        return;
    }
    bool posOk = true, rightOk = true, maskOk = true;
    float sample[4] = {};
    for (UINT inst = 0; inst < kInstances; ++inst)
        for (int v = 0; v < 3; ++v) {
            const auto* row = reinterpret_cast<const uint8_t*>(map.pData) + (inst * 3 + v) * stride;
            float pos[4], right[4];
            std::memcpy(pos, row, 16);
            std::memcpy(right, row + 16, 16);
            uint32_t mask = 0;
            std::memcpy(&mask, row + 32, 4);
            maskOk = maskOk && mask == ((inst & 1) ? 0x00040001u : 0x00020001u);
            const float want[4] = {points[v][0] + shift[0] * static_cast<float>(inst & 1),
                                   points[v][1] + shift[1] * static_cast<float>(inst >> 1), points[v][2], points[v][3]};
            const float* r = remap + 4 * (inst & 1);
            for (int c = 0; c < 4; ++c)
                posOk = posOk && close(pos[c], want[c]);
            const float expect[4] = {r[0] * pos[0] + r[1] * pos[3], r[2] * pos[1] + r[3] * pos[3], pos[2], pos[3]};
            for (int c = 0; c < 4; ++c)
                rightOk = rightOk && close(right[c], expect[c]);
            if (inst == 3 && v == 1)
                std::memcpy(sample, right, 16);
        }
    g.context->Unmap(staging.Get(), 0);
    check(posOk, "remap by instance: SV_Position as the original's (each instance its own)");
    std::snprintf(what, sizeof(what), "remap by instance: NV_XYZW_RIGHT from cb13[instance & 1] (instance 3: %.4f %.4f %.4f %.4f)",
                  sample[0], sample[1], sample[2], sample[3]);
    check(rightOk, what);
    check(maskOk, "remap by instance: NV_VIEWPORT_MASK by eye (even 0x00020001, odd 0x00040001)");
}

// ---- add_instanced_view: the vendor-neutral two views (instancing and SV_ViewportArrayIndex) ----

// What a draw streamed out: per vertex in draw order (instance by instance) its SV_Position, its viewport index (a
// converted shader's) and one more float4 output (`extra`, e.g. TEXCOORD) if asked.
struct Out {
    bool ok = false;
    std::vector<std::array<float, 4>> pos, extra;
    std::vector<uint32_t> vp;
};

struct DrawSpec {
    std::vector<D3D11_INPUT_ELEMENT_DESC> elements;
    std::vector<uint8_t> vertexData;  // slot 0
    UINT vertexStride = 16;
    std::vector<uint8_t> instanceData;  // slot 1 (per-instance elements), empty: none
    UINT instanceStride = 16;
    UINT vertices = 3, instances = 1;
    std::vector<ComPtr<ID3D11Buffer>> cbs;  // slots 0.., the remap at 13 if given
    const char* extra = nullptr;            // a float4 output to stream too
};

Out stream_out(Gpu& g, const std::vector<uint8_t>& vs, const DrawSpec& d, bool viewportIndex) {
    Out o;
    std::vector<D3D11_SO_DECLARATION_ENTRY> decl = {{0, "SV_POSITION", 0, 0, 4, 0}};
    UINT stride = 16;
    if (d.extra) {
        decl.push_back({0, d.extra, 0, 0, 4, 0});
        stride += 16;
    }
    if (viewportIndex) {
        decl.push_back({0, "SV_ViewportArrayIndex", 0, 0, 1, 0});
        stride += 4;
    }
    ComPtr<ID3D11VertexShader> shader;
    ComPtr<ID3D11GeometryShader> so;
    ComPtr<ID3D11InputLayout> layout;
    HRESULT hr = g.device->CreateVertexShader(vs.data(), vs.size(), nullptr, &shader);
    if (SUCCEEDED(hr))
        hr = g.device->CreateGeometryShaderWithStreamOutput(vs.data(), vs.size(), decl.data(),
                                                            static_cast<UINT>(decl.size()), &stride, 1,
                                                            D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &so);
    if (SUCCEEDED(hr) && !d.elements.empty())
        hr = g.device->CreateInputLayout(d.elements.data(), static_cast<UINT>(d.elements.size()), vs.data(), vs.size(),
                                         &layout);
    if (FAILED(hr)) {
        std::printf("     not created (0x%08lx)\n", static_cast<unsigned long>(hr));
        return o;
    }
    const UINT total = d.vertices * d.instances;
    ComPtr<ID3D11Buffer> vb, ib, out, staging;
    const auto buffer = [&](const std::vector<uint8_t>& bytes, ComPtr<ID3D11Buffer>& b) {
        if (bytes.empty())
            return true;
        D3D11_BUFFER_DESC bd = {static_cast<UINT>(bytes.size()), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
        const D3D11_SUBRESOURCE_DATA init = {bytes.data(), 0, 0};
        return SUCCEEDED(g.device->CreateBuffer(&bd, &init, &b));
    };
    D3D11_BUFFER_DESC od = {stride * total, D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT, 0, 0, 0};
    D3D11_BUFFER_DESC sd = {stride * total, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
    if (!buffer(d.vertexData, vb) || !buffer(d.instanceData, ib) || FAILED(g.device->CreateBuffer(&od, nullptr, &out)) ||
        FAILED(g.device->CreateBuffer(&sd, nullptr, &staging)))
        return o;
    ID3D11Buffer* vbs[2] = {vb.Get(), ib.Get()};
    const UINT strides[2] = {d.vertexStride, d.instanceStride}, offsets[2] = {0, 0}, zero = 0;
    g.context->IASetInputLayout(layout.Get());
    g.context->IASetVertexBuffers(0, 2, vbs, strides, offsets);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
    g.context->VSSetShader(shader.Get(), nullptr, 0);
    std::vector<ID3D11Buffer*> cbs;
    for (const ComPtr<ID3D11Buffer>& b : d.cbs)
        cbs.push_back(b.Get());
    if (!cbs.empty())
        g.context->VSSetConstantBuffers(0, static_cast<UINT>(cbs.size()), cbs.data());
    g.context->GSSetShader(so.Get(), nullptr, 0);
    g.context->PSSetShader(nullptr, nullptr, 0);
    g.context->SOSetTargets(1, out.GetAddressOf(), &zero);
    if (d.instances == 1)
        g.context->Draw(d.vertices, 0);
    else
        g.context->DrawInstanced(d.vertices, d.instances, 0, 0);
    ID3D11Buffer* none = nullptr;
    g.context->SOSetTargets(1, &none, &zero);
    g.context->GSSetShader(nullptr, nullptr, 0);
    g.context->CopyResource(staging.Get(), out.Get());
    D3D11_MAPPED_SUBRESOURCE map;
    if (FAILED(g.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map)))
        return o;
    for (UINT v = 0; v < total; ++v) {
        const auto* row = static_cast<const uint8_t*>(map.pData) + v * stride;
        std::array<float, 4> p{}, e{};
        std::memcpy(p.data(), row, 16);
        o.pos.push_back(p);
        if (d.extra) {
            std::memcpy(e.data(), row + 16, 16);
            o.extra.push_back(e);
        }
        if (viewportIndex) {
            uint32_t vp = 0;
            std::memcpy(&vp, row + stride - 4, 4);
            o.vp.push_back(vp);
        }
    }
    g.context->Unmap(staging.Get(), 0);
    o.ok = true;
    return o;
}

ComPtr<ID3D11Buffer> constant_buffer(Gpu& g, const void* data, UINT size) {
    D3D11_BUFFER_DESC bd = {size, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    const D3D11_SUBRESOURCE_DATA init = {data, 0, 0};
    ComPtr<ID3D11Buffer> b;
    g.device->CreateBuffer(&bd, &init, &b);
    return b;
}

template <class T>
std::vector<uint8_t> bytes_of(const T* p, size_t n) {
    const auto* b = reinterpret_cast<const uint8_t*>(p);
    return {b, b + n * sizeof(T)};
}

bool same_or_nan(float a, float b) { return (std::isnan(a) && std::isnan(b)) || close(a, b); }

// Instance by instance of the original (o, `instances` of them) against the converted (c, twice as many): view 0 of
// each the original's position bit for bit and viewport 0, view 1 its remap and viewport 1; `extra` equal too.
bool views_match(const Out& o, const Out& c, UINT vertices, UINT instances, const float (&remap)[4], bool extra,
                 std::string* why = nullptr) {
    if (!o.ok || !c.ok || c.pos.size() != o.pos.size() * 2 || c.vp.size() != c.pos.size())
        return false;
    for (UINT i = 0; i < instances; ++i)
        for (UINT view = 0; view < 2; ++view)
            for (UINT v = 0; v < vertices; ++v) {
                const std::array<float, 4>& p = o.pos[i * vertices + v];
                const size_t at = (static_cast<size_t>(i) * 2 + view) * vertices + v;
                const std::array<float, 4>& q = c.pos[at];
                bool ok = c.vp[at] == view;
                if (view == 0) {
                    ok = ok && std::memcmp(p.data(), q.data(), 16) == 0;
                } else {
                    const float expect[4] = {remap[0] * p[0] + remap[1] * p[3], remap[2] * p[1] + remap[3] * p[3], p[2], p[3]};
                    for (int k = 0; k < 4; ++k)
                        ok = ok && same_or_nan(q[k], expect[k]);
                }
                if (extra)
                    ok = ok && std::memcmp(o.extra[i * vertices + v].data(), c.extra[at].data(), 16) == 0;
                if (!ok) {
                    if (why) {
                        char s[200];
                        std::snprintf(s, sizeof(s), "instance %u view %u vertex %u: %g %g %g %g (vp %u) for %g %g %g %g", i,
                                      view, v, q[0], q[1], q[2], q[3], c.vp[at], p[0], p[1], p[2], p[3]);
                        *why = s;
                    }
                    return false;
                }
            }
    return true;
}

// One compiled shader both ways: converted, checksum, original x1 against converted x2 (the kShader inputs).
void instanced_case(Gpu& g, const char* name, const std::vector<uint8_t>& original, uint32_t expectedPositionRegister) {
    char what[200];
    const dxbc::InstancedView iv = dxbc::add_instanced_view(original.data(), original.size());
    std::snprintf(what, sizeof(what), "instanced %s: converted (SV_Position o%u, %d writes; viewport index o%u, instance v%u)%s%s",
                  name, iv.positionRegister, iv.positionWrites, iv.viewportRegister, iv.instanceRegister,
                  iv.error.empty() ? "" : ": ", iv.error.c_str());
    check(!iv.bytecode.empty() && iv.positionRegister == expectedPositionRegister && !iv.hadInstance, what);
    if (iv.bytecode.empty())
        return;
    std::snprintf(what, sizeof(what), "instanced %s: checksum", name);
    check(dxbc::checksum_ok(iv.bytecode.data(), iv.bytecode.size()), what);
    const float constants[20] = {1.5f, 0.1f, 0, 0, 0.2f, 1.25f, 0, 0, 0.3f, -0.4f, 1.01f, 1, 0.5f, 0.25f, -0.1f, 0,
                                 0.75f, 0.125f, 0, 0};
    const float remap[4] = {2.5f, -0.5f, 3.0f, 0.75f};
    const float points[3][4] = {{0.1f, 0.2f, 0.9f, 1}, {-0.7f, 0.4f, 2.5f, 1}, {0.3f, -0.6f, 7.0f, 1}};
    DrawSpec d;
    d.elements = {{"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0}};
    d.vertexData = bytes_of(&points[0][0], 12);
    d.cbs.resize(14);
    d.cbs[0] = constant_buffer(g, constants, sizeof(constants));
    d.cbs[13] = constant_buffer(g, remap, sizeof(remap));
    const Out o = stream_out(g, original, d, false);
    d.instances = 2;
    const Out c = stream_out(g, iv.bytecode, d, true);
    std::string why;
    std::snprintf(what, sizeof(what), "instanced %s: two instances: view 0 the original's position (viewport 0), view 1 its "
                  "remap (viewport 1)", name);
    check(views_match(o, c, 3, 1, remap, false, &why), (std::string(what) + (why.empty() ? "" : ": " + why)).c_str());
    const dxbc::InstancedView again = dxbc::add_instanced_view(iv.bytecode.data(), iv.bytecode.size());
    std::snprintf(what, sizeof(what), "instanced %s: a converted shader isn't converted again", name);
    check(again.bytecode.empty() && !again.error.empty(), what);
}



// The focus mip bias on the opacity mask alone (ACC's leaves): of two plain samples only the one feeding clip() biased.
void discard_bias_case(Gpu& g) {
    static const char kPs[] = R"(
Texture2D C : register(t0); Texture2D M : register(t1); SamplerState S : register(s0);
float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float4 c = C.Sample(S, uv);
    float a = M.Sample(S, uv * 2).w;
    clip(a - 0.333);
    return c;
}
)";
    const std::vector<uint8_t> ps = compile(kPs, "ps_5_0");
    dxbc::FocusMipBiasOptions o;
    o.discardOnly = true;
    const dxbc::FocusMipBias b = ps.empty() ? dxbc::FocusMipBias{} : dxbc::add_focus_mip_bias(ps.data(), ps.size(), o);
    char what[160];
    std::snprintf(what, sizeof(what), "discard-only mip bias: %d of 2 samples biased%s%s", b.samples,
                  b.error.empty() ? "" : ": ", b.error.c_str());
    check(!b.bytecode.empty() && b.samples == 1, what);
    ComPtr<ID3D11PixelShader> made;
    check(!b.bytecode.empty() && SUCCEEDED(g.device->CreatePixelShader(b.bytecode.data(), b.bytecode.size(), nullptr, &made)),
          "discard-only mip bias: created");
    static const char kNoClip[] = R"(
Texture2D C : register(t0); SamplerState S : register(s0);
float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target { return C.Sample(S, uv); }
)";
    const std::vector<uint8_t> plainPs = compile(kNoClip, "ps_5_0");
    const dxbc::FocusMipBias none = dxbc::add_focus_mip_bias(plainPs.data(), plainPs.size(), o);
    check(none.bytecode.empty() && none.error == "no samples feed a discard", "discard-only mip bias: a shader without clip() refused");
}

// add_eye_march: a light pass's march reads (computed positions) move to t20-22 and its ScreenPositionScaleBias to
// cb12; its reads at its own pixel stay. Drawn on WARP with 1x1 textures of distinct values in each slot.
// add_eye_trace: the `if` block reading cb3[135] runs on moved slots (b0 -> b8, b3 -> b9, t2 -> t64), the rest on the
// shader's own. Drawn on WARP: outside the block a = (1, 0, 0, 0) from b0; inside, b9's factor x t64 + b8's a.
void eye_trace_case(Gpu& g) {
    static const char kPs[] = R"(
cbuffer V : register(b0) { float4 A; float4 Sel; float4 B; };
cbuffer P : register(b3) { float4 Pad[135]; float4 Factor; };
Texture2D T : register(t2);
SamplerState S : register(s0);
float4 main(float4 p : SV_Position) : SV_Target {
    float4 r = A;
    [branch] if (Sel.x > 0) { r += Factor * T.SampleLevel(S, float2(0.5, 0.5), 0).x + B; }
    return r;
}
)";
    static const char kVs[] = R"(
float4 main(uint id : SV_VertexID) : SV_Position { float2 t = float2((id << 1) & 2, id & 2); return float4(t * float2(2, -2) + float2(-1, 1), 0, 1); }
)";
    const std::vector<uint8_t> ps = compile(kPs, "ps_5_0"), vs = compile(kVs, "vs_5_0");
    const dxbc::EyeTrace m = ps.empty() ? dxbc::EyeTrace{} : dxbc::add_eye_trace(ps.data(), ps.size());
    char what[240];
    std::snprintf(what, sizeof(what), "eye trace: converted (%d instructions in the block, %d operands moved, %zu buffers, %zu textures)%s%s",
                  m.blockInstructions, m.operandsMoved, m.cbs.size(), m.resources.size(), m.error.empty() ? "" : ": ", m.error.c_str());
    check(!m.bytecode.empty() && m.cbs.size() == 2 && m.resources.size() == 1, what);
    if (m.bytecode.empty())
        return;
    check(dxbc::checksum_ok(m.bytecode.data(), m.bytecode.size()), "eye trace: the container's checksum");
    check(m.cbs[0] == std::make_pair(0u, 8u) && m.cbs[1] == std::make_pair(3u, 9u) && m.resources[0] == std::make_pair(2u, 64u),
          "eye trace: b0 -> b8, b3 -> b9, t2 -> t64");
    ComPtr<ID3D11PixelShader> p;
    ComPtr<ID3D11VertexShader> v;
    if (FAILED(g.device->CreatePixelShader(m.bytecode.data(), m.bytecode.size(), nullptr, &p)) ||
        FAILED(g.device->CreateVertexShader(vs.data(), vs.size(), nullptr, &v))) {
        check(false, "eye trace: created");
        return;
    }
    const float values[2] = {1.0f, 2.0f};  // t2 (the focus view's), t64 (the eye's)
    ComPtr<ID3D11ShaderResourceView> srv[2];
    for (int k = 0; k < 2; ++k) {
        ComPtr<ID3D11Texture2D> t;
        const D3D11_TEXTURE2D_DESC td = {1, 1, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
        const D3D11_SUBRESOURCE_DATA init = {&values[k], 4, 4};
        g.device->CreateTexture2D(&td, &init, &t);
        g.device->CreateShaderResourceView(t.Get(), nullptr, &srv[k]);
    }
    const float v0[12] = {1, 0, 0, 0, 1, 0, 0, 0, 0, 5000, 0, 0}, v8[12] = {1, 0, 0, 0, 0, 0, 0, 0, 0, 10, 0, 0};  // (A as b0's: the compiler may read it again inside)
    std::vector<float> p3(136 * 4, 0.0f), p9(136 * 4, 0.0f);
    p3[135 * 4 + 3] = 1000;  // the focus view's factor (w): must not be read
    p9[135 * 4 + 2] = 100;   // the eye's (z)
    ComPtr<ID3D11Buffer> cb0 = constant_buffer(g, v0, sizeof(v0)), cb8 = constant_buffer(g, v8, sizeof(v8)),
                         cb3 = constant_buffer(g, p3.data(), static_cast<UINT>(p3.size() * 4)),
                         cb9 = constant_buffer(g, p9.data(), static_cast<UINT>(p9.size() * 4));
    ComPtr<ID3D11Texture2D> target, staging;
    D3D11_TEXTURE2D_DESC td = {4, 4, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
    g.device->CreateTexture2D(&td, nullptr, &target);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    g.device->CreateTexture2D(&td, nullptr, &staging);
    ComPtr<ID3D11RenderTargetView> rtv;
    g.device->CreateRenderTargetView(target.Get(), nullptr, &rtv);
    ComPtr<ID3D11SamplerState> sampler;
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    g.device->CreateSamplerState(&sd, &sampler);
    const D3D11_VIEWPORT vp = {0, 0, 4, 4, 0, 1};
    g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    g.context->RSSetViewports(1, &vp);
    g.context->IASetInputLayout(nullptr);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->VSSetShader(v.Get(), nullptr, 0);
    g.context->PSSetShader(p.Get(), nullptr, 0);
    g.context->PSSetConstantBuffers(0, 1, cb0.GetAddressOf());
    g.context->PSSetConstantBuffers(3, 1, cb3.GetAddressOf());
    g.context->PSSetConstantBuffers(8, 1, cb8.GetAddressOf());
    g.context->PSSetConstantBuffers(9, 1, cb9.GetAddressOf());
    g.context->PSSetShaderResources(2, 1, srv[0].GetAddressOf());
    g.context->PSSetShaderResources(64, 1, srv[1].GetAddressOf());
    g.context->PSSetSamplers(0, 1, sampler.GetAddressOf());
    g.context->Draw(3, 0);
    g.context->CopyResource(staging.Get(), target.Get());
    D3D11_MAPPED_SUBRESOURCE map{};
    if (FAILED(g.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map))) {
        check(false, "eye trace: read back");
        return;
    }
    float px[4];
    std::memcpy(px, map.pData, 16);
    g.context->Unmap(staging.Get(), 0);
    std::snprintf(what, sizeof(what), "eye trace: outside the block b0, inside b8/b9/t64 (%.1f %.1f %.1f %.1f, want 1 10 200 0)",
                  px[0], px[1], px[2], px[3]);
    check(close(px[0], 1.0f) && close(px[1], 10.0f) && close(px[2], 200.0f) && close(px[3], 0.0f), what);
    // refused: no read of the parameters' register
    static const char kNone[] = R"(float4 main(float4 p : SV_Position) : SV_Target { return p; })";
    const std::vector<uint8_t> np = compile(kNone, "ps_5_0");
    check(!np.empty() && dxbc::add_eye_trace(np.data(), np.size()).bytecode.empty(), "eye trace: a shader without the trace refused");
}

void eye_march_case(Gpu& g) {
    static const char kPs[] = R"(
cbuffer V : register(b0) { float4 Pad[66]; float4 Spsb; };
Texture2D D : register(t2); Texture2D A : register(t3); Texture2D B : register(t4);
SamplerState S : register(s0);
float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float own = D.SampleLevel(S, uv, 0).x;
    float2 q = uv * Spsb.xy + Spsb.wz;
    float sum = 0;
    [unroll] for (int i = 1; i <= 4; ++i) sum += D.SampleLevel(S, q * (0.1 * i), 0).x;
    return float4(own, sum, A.SampleLevel(S, q, 0).x, B.SampleLevel(S, uv, 0).x);
}
)";
    static const char kVs[] = R"(
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O main(uint id : SV_VertexID) { O o; float2 t = float2((id << 1) & 2, id & 2); o.uv = t; o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1); return o; }
)";
    const std::vector<uint8_t> ps = compile(kPs, "ps_5_0"), vs = compile(kVs, "vs_5_0");
    const dxbc::EyeMarch m = ps.empty() ? dxbc::EyeMarch{} : dxbc::add_eye_march(ps.data(), ps.size());
    char what[200];
    std::snprintf(what, sizeof(what), "eye march: converted (%d march reads, %d bias reads)%s%s", m.marchReads, m.biasReads,
                  m.error.empty() ? "" : ": ", m.error.c_str());
    check(!m.bytecode.empty() && m.marchReads == 5 && m.biasReads >= 1, what);
    if (m.bytecode.empty())
        return;
    check(dxbc::checksum_ok(m.bytecode.data(), m.bytecode.size()), "eye march: the container's checksum");
    ComPtr<ID3D11PixelShader> p;
    ComPtr<ID3D11VertexShader> v;
    if (FAILED(g.device->CreatePixelShader(m.bytecode.data(), m.bytecode.size(), nullptr, &p)) ||
        FAILED(g.device->CreateVertexShader(vs.data(), vs.size(), nullptr, &v))) {
        check(false, "eye march: created");
        return;
    }
    // 1x1 textures: t2 0.25, t3 0.125, t4 0.0625 (the focus twins), t20 0.5, t21 0.75 (the eye's)
    const float values[5] = {0.25f, 0.125f, 0.0625f, 0.5f, 0.75f};
    ComPtr<ID3D11ShaderResourceView> srv[5];
    for (int k = 0; k < 5; ++k) {
        ComPtr<ID3D11Texture2D> t;
        const D3D11_TEXTURE2D_DESC td = {1, 1, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
        const D3D11_SUBRESOURCE_DATA init = {&values[k], 4, 4};
        g.device->CreateTexture2D(&td, &init, &t);
        g.device->CreateShaderResourceView(t.Get(), nullptr, &srv[k]);
    }
    std::vector<float> cb(67 * 4, 0.0f);
    cb[66 * 4 + 0] = 1, cb[66 * 4 + 1] = 1;  // the bias's scale (any: 1x1 textures)
    ComPtr<ID3D11Buffer> cb0 = constant_buffer(g, cb.data(), static_cast<UINT>(cb.size() * 4)),
                         cb12 = constant_buffer(g, cb.data(), static_cast<UINT>(cb.size() * 4));
    ComPtr<ID3D11Texture2D> target, staging;
    D3D11_TEXTURE2D_DESC td = {4, 4, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
    g.device->CreateTexture2D(&td, nullptr, &target);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    g.device->CreateTexture2D(&td, nullptr, &staging);
    ComPtr<ID3D11RenderTargetView> rtv;
    g.device->CreateRenderTargetView(target.Get(), nullptr, &rtv);
    ComPtr<ID3D11SamplerState> sampler;
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    g.device->CreateSamplerState(&sd, &sampler);
    const D3D11_VIEWPORT vp = {0, 0, 4, 4, 0, 1};
    g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    g.context->RSSetViewports(1, &vp);
    g.context->IASetInputLayout(nullptr);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->VSSetShader(v.Get(), nullptr, 0);
    g.context->PSSetShader(p.Get(), nullptr, 0);
    g.context->PSSetConstantBuffers(0, 1, cb0.GetAddressOf());
    g.context->PSSetConstantBuffers(12, 1, cb12.GetAddressOf());
    ID3D11ShaderResourceView* low[3] = {srv[0].Get(), srv[1].Get(), srv[2].Get()};
    ID3D11ShaderResourceView* high[3] = {srv[3].Get(), srv[4].Get(), nullptr};
    g.context->PSSetShaderResources(2, 3, low);
    g.context->PSSetShaderResources(20, 3, high);
    g.context->PSSetSamplers(0, 1, sampler.GetAddressOf());
    g.context->Draw(3, 0);
    g.context->CopyResource(staging.Get(), target.Get());
    D3D11_MAPPED_SUBRESOURCE map{};
    if (FAILED(g.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map))) {
        check(false, "eye march: read back");
        return;
    }
    float px[4];
    std::memcpy(px, map.pData, 16);
    g.context->Unmap(staging.Get(), 0);
    std::snprintf(what, sizeof(what), "eye march: own pixel from t2 (%.4f), march from t20 (%.4f = 4 x 0.5), the hit's GBuffer "
                  "from t21 (%.4f), own GBuffer from t4 (%.4f)", px[0], px[1], px[2], px[3]);
    check(close(px[0], 0.25f) && close(px[1], 2.0f) && close(px[2], 0.75f) && close(px[3], 0.0625f), what);
}


// add_pixel_position_remap: a pixel shader writing SV_Position.xy; inside rectangle 0 (x 2..4) its xy become
// xy * (2, 1) + (10, 0), rectangle 1 empty, elsewhere as it was. Drawn on WARP into a 4x4 target.
void pixel_position_remap_case(Gpu& g) {
    static const char kPs[] = R"(
float4 main(float4 p : SV_Position) : SV_Target { return float4(p.xy, p.z, 1); }
)";
    static const char kVs[] = R"(
float4 main(uint id : SV_VertexID) : SV_Position { float2 t = float2((id << 1) & 2, id & 2); return float4(t * float2(2, -2) + float2(-1, 1), 0.25, 1); }
)";
    const std::vector<uint8_t> ps = compile(kPs, "ps_5_0"), vs = compile(kVs, "vs_5_0");
    const dxbc::PixelPositionRemap m = ps.empty() ? dxbc::PixelPositionRemap{} : dxbc::add_pixel_position_remap(ps.data(), ps.size());
    char what[200];
    std::snprintf(what, sizeof(what), "pixel position remap: converted (%d reads)%s%s", m.reads, m.error.empty() ? "" : ": ",
                  m.error.c_str());
    check(!m.bytecode.empty() && m.reads >= 1, what);
    if (m.bytecode.empty())
        return;
    check(dxbc::checksum_ok(m.bytecode.data(), m.bytecode.size()), "pixel position remap: the container's checksum");
    ComPtr<ID3D11PixelShader> p;
    ComPtr<ID3D11VertexShader> v;
    if (FAILED(g.device->CreatePixelShader(m.bytecode.data(), m.bytecode.size(), nullptr, &p)) ||
        FAILED(g.device->CreateVertexShader(vs.data(), vs.size(), nullptr, &v))) {
        check(false, "pixel position remap: created");
        return;
    }
    const float cb[16] = {2, -1e9f, 1e9f, 1e9f, 2, 1, 10, 0, 0, 0, 0, 0, 1, 1, 0, 0};  // rect 0 x 2.., S, O; rect 1 empty
    ComPtr<ID3D11Buffer> cb12 = constant_buffer(g, cb, sizeof(cb));
    ComPtr<ID3D11Texture2D> target, staging;
    D3D11_TEXTURE2D_DESC td = {4, 4, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
    g.device->CreateTexture2D(&td, nullptr, &target);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    g.device->CreateTexture2D(&td, nullptr, &staging);
    ComPtr<ID3D11RenderTargetView> rtv;
    g.device->CreateRenderTargetView(target.Get(), nullptr, &rtv);
    const D3D11_VIEWPORT vp = {0, 0, 4, 4, 0, 1};
    g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    g.context->RSSetViewports(1, &vp);
    g.context->IASetInputLayout(nullptr);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->VSSetShader(v.Get(), nullptr, 0);
    g.context->PSSetShader(p.Get(), nullptr, 0);
    g.context->PSSetConstantBuffers(12, 1, cb12.GetAddressOf());
    g.context->Draw(3, 0);
    g.context->CopyResource(staging.Get(), target.Get());
    D3D11_MAPPED_SUBRESOURCE map{};
    if (FAILED(g.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map))) {
        check(false, "pixel position remap: read back");
        return;
    }
    bool ok = true;
    float bad[4] = {};
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 4; ++x) {
            const float* px = reinterpret_cast<const float*>(static_cast<const uint8_t*>(map.pData) + y * map.RowPitch) + 4 * x;
            const float cx = x + 0.5f, cy = y + 0.5f;
            const float wantX = cx >= 2 ? 2 * cx + 10 : cx, wantY = cy;
            if (!close(px[0], wantX) || !close(px[1], wantY) || !close(px[2], 0.25f)) {
                ok = false;
                std::memcpy(bad, px, sizeof(bad));
            }
        }
    g.context->Unmap(staging.Get(), 0);
    std::snprintf(what, sizeof(what), "pixel position remap: inside the rectangle xy*S+O, outside as it was, z kept (bad %.2f %.2f %.2f)",
                  bad[0], bad[1], bad[2]);
    check(ok, what);
    // refused: a shader that doesn't read SV_Position
    static const char kNoPos[] = R"(float4 main(float2 uv : TEXCOORD0) : SV_Target { return float4(uv, 0, 1); })";
    const std::vector<uint8_t> np = compile(kNoPos, "ps_5_0");
    check(!np.empty() && dxbc::add_pixel_position_remap(np.data(), np.size()).bytecode.empty(),
          "pixel position remap: a shader without SV_Position refused");
}

uint32_t fnv1a(const std::vector<uint8_t>& v) {
    uint32_t h = 2166136261u;
    for (const uint8_t b : v) h = (h ^ b) * 16777619u;
    return h;
}

std::string disassemble(const std::vector<uint8_t>& code) {
    ComPtr<ID3DBlob> text;
    if (code.empty() || FAILED(D3DDisassemble(code.data(), code.size(), 0, nullptr, &text))) return {};
    return std::string(static_cast<const char*>(text->GetBufferPointer()), text->GetBufferSize());
}

// add_pixel_position_remap with SV_Position read through operand modifiers (-v0, |v0|, -|v0|, as Custom Shaders
// Patch's shaders do): the twin reads the remapped temp with the same modifier. Rectangle 0 (x 2..) maps xy to
// xy * (2, 1) + (-20, -10), negative there, so a dropped or misplaced modifier shows. Drawn on WARP into a 4x4 target.
void pixel_position_remap_modifier_case(Gpu& g) {
    static const char kPs[] =
        "float4 main(float4 p : SV_Position) : SV_Target { return float4(-p.x, abs(p.y), -abs(p.x) * p.y, 1); }";
    static const char kVs[] = R"(
float4 main(uint id : SV_VertexID) : SV_Position { float2 t = float2((id << 1) & 2, id & 2); return float4(t * float2(2, -2) + float2(-1, 1), 0.25, 1); }
)";
    const std::vector<uint8_t> ps = compile(kPs, "ps_5_0"), vs = compile(kVs, "vs_5_0");
    const std::string before = disassemble(ps);
    char what[300];
    std::snprintf(what, sizeof(what),
                  "pixel position remap, modifiers: the compiled shader reads -v0, |v0| and -|v0| (%s)",
                  before.empty() ? "no disassembly" : "disassembled");
    check(before.find("-v0.x") != std::string::npos && before.find(" |v0.y|") != std::string::npos &&
              before.find("-|v0.x|") != std::string::npos,
          what);
    const dxbc::PixelPositionRemap m =
        ps.empty() ? dxbc::PixelPositionRemap{} : dxbc::add_pixel_position_remap(ps.data(), ps.size());
    std::snprintf(what, sizeof(what), "pixel position remap, modifiers: converted (%d reads)%s%s", m.reads,
                  m.error.empty() ? "" : ": ", m.error.c_str());
    check(!m.bytecode.empty() && m.reads >= 1, what);
    if (m.bytecode.empty()) return;
    check(dxbc::checksum_ok(m.bytecode.data(), m.bytecode.size()),
          "pixel position remap, modifiers: the container's checksum");
    const std::string after = disassemble(m.bytecode);
    check(
        after.find("-v0.") == std::string::npos && after.find("|v0.") == std::string::npos &&
            after.find("-r0.x") != std::string::npos && after.find(" |r0.y|") != std::string::npos &&
            after.find("-|r0.x|") != std::string::npos,
        "pixel position remap, modifiers: the twin reads -r0, |r0| and -|r0| (the remapped temp), no v0 modifier left");
    ComPtr<ID3D11PixelShader> p;
    ComPtr<ID3D11VertexShader> v;
    if (FAILED(g.device->CreatePixelShader(m.bytecode.data(), m.bytecode.size(), nullptr, &p)) ||
        FAILED(g.device->CreateVertexShader(vs.data(), vs.size(), nullptr, &v))) {
        check(false, "pixel position remap, modifiers: created");
        return;
    }
    const float cb[16] = {2, -1e9f, 1e9f, 1e9f, 2, 1, -20, -10,
                          0, 0,     0,    0,    1, 1, 0,   0};  // rect 0 x 2.., S, O; rect 1 empty
    ComPtr<ID3D11Buffer> cb12 = constant_buffer(g, cb, sizeof(cb));
    ComPtr<ID3D11Texture2D> target, staging;
    D3D11_TEXTURE2D_DESC td = {
        4, 4, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
    g.device->CreateTexture2D(&td, nullptr, &target);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    g.device->CreateTexture2D(&td, nullptr, &staging);
    ComPtr<ID3D11RenderTargetView> rtv;
    g.device->CreateRenderTargetView(target.Get(), nullptr, &rtv);
    const D3D11_VIEWPORT vp = {0, 0, 4, 4, 0, 1};
    g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    g.context->RSSetViewports(1, &vp);
    g.context->IASetInputLayout(nullptr);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->VSSetShader(v.Get(), nullptr, 0);
    g.context->PSSetShader(p.Get(), nullptr, 0);
    g.context->PSSetConstantBuffers(12, 1, cb12.GetAddressOf());
    g.context->Draw(3, 0);
    g.context->CopyResource(staging.Get(), target.Get());
    D3D11_MAPPED_SUBRESOURCE map{};
    if (FAILED(g.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map))) {
        check(false, "pixel position remap, modifiers: read back");
        return;
    }
    bool ok = true;
    float bad[4] = {};
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 4; ++x) {
            const float* px =
                reinterpret_cast<const float*>(static_cast<const uint8_t*>(map.pData) + y * map.RowPitch) + 4 * x;
            const float cx = x + 0.5f, cy = y + 0.5f;
            const bool inside = cx >= 2;
            const float X = inside ? 2 * cx - 20 : cx, Y = inside ? cy - 10 : cy;
            if (!close(px[0], -X) || !close(px[1], std::fabs(Y)) || !close(px[2], -std::fabs(X) * Y)) {
                ok = false;
                std::memcpy(bad, px, sizeof(bad));
            }
        }
    g.context->Unmap(staging.Get(), 0);
    std::snprintf(
        what, sizeof(what),
        "pixel position remap, modifiers: -x, |y|, -|x| * y of the remapped position inside, of the pixel's outside "
        "(bad %.2f %.2f %.2f)",
        bad[0], bad[1], bad[2]);
    check(ok, what);

    // Refused: an extended operand token of another kind than a modifier on the v0 read (its type field made 2).
    std::vector<uint8_t> other = ps;
    bool edited = false;
    for (size_t at = 0; !edited && at + 12 <= other.size(); at += 4) {
        uint32_t t[3];
        std::memcpy(t, &other[at], sizeof(t));
        if ((t[0] >> 31) && ((t[0] >> 12) & 0xff) == 1 && (t[1] & 0x3f) == 1 && t[2] == 0) {  // v0 with a modifier
            t[1] = (t[1] & ~0x3fu) | 2;
            std::memcpy(&other[at + 4], &t[1], 4);
            edited = true;
        }
    }
    const dxbc::PixelPositionRemap refused = dxbc::add_pixel_position_remap(other.data(), other.size());
    std::snprintf(what, sizeof(what), "pixel position remap, modifiers: another extended operand kind refused (%s)",
                  refused.error.c_str());
    check(edited && refused.bytecode.empty() && refused.error == "SV_Position read with an extended operand of type 2",
          what);

    // A shader without modifiers patches to the same bytes as before modifiers were handled (hashes of this compiler's
    // output and of the twin the earlier converter made from it; another compiler's output is not compared).
    static const char kPlain[] = "float4 main(float4 p : SV_Position) : SV_Target { return float4(p.xy, p.z, 1); }";
    const std::vector<uint8_t> plain = compile(kPlain, "ps_5_0");
    if (fnv1a(plain) == 0xb8ca35cbu) {
        const uint32_t twin = fnv1a(dxbc::add_pixel_position_remap(plain.data(), plain.size()).bytecode);
        std::snprintf(what, sizeof(what),
                      "pixel position remap: a shader without modifiers patches to the same bytes as "
                      "before (twin %08x, want 196837f0)",
                      twin);
        check(twin == 0x196837f0u, what);
    } else {
        std::printf("     pixel position remap: byte-identity check skipped (another compiler: %08x)\n", fnv1a(plain));
    }
}

// ACC's instanced stereo under Sim-QVFR's own multi-view: the game's eye = its instance & 1; each instance drawn twice
// (view = SV_InstanceID & 1, the game's instance = SV_InstanceID >> 1); view 1 takes its eye's remap (cb13[eye]) and
// viewport 1 + eye (each focus view its own viewport and scissor).
void instanced_by_eye_case(Gpu& g) {
    static const char kEyes[] = R"(
cbuffer C : register(b0) { float4 Shift; };
struct In { float4 p : POSITION; uint id : SV_InstanceID; };
float4 main(In i) : SV_Position { return i.p + float4(Shift.x * (float)(i.id & 1), Shift.y * (float)(i.id >> 1), 0, 0); }
)";
    const std::vector<uint8_t> original = compile(kEyes, "vs_5_0");
    dxbc::InstancedViewOptions o;
    o.remapByInstance = true;
    const dxbc::InstancedView iv = original.empty() ? dxbc::InstancedView{} : dxbc::add_instanced_view(original.data(), original.size(), o);
    char what[200];
    std::snprintf(what, sizeof(what), "instanced by eye: converted%s%s", iv.error.empty() ? "" : ": ", iv.error.c_str());
    check(!iv.bytecode.empty(), what);
    if (iv.bytecode.empty())
        return;
    check(dxbc::checksum_ok(iv.bytecode.data(), iv.bytecode.size()), "instanced by eye: the container's checksum");
    const D3D11_SO_DECLARATION_ENTRY decl[] = {{0, "SV_POSITION", 0, 0, 4, 0}, {0, dxbc::kViewportIndexSemantic, 0, 0, 1, 0}};
    UINT stride = 20;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11GeometryShader> so;
    ComPtr<ID3D11InputLayout> layout;
    const D3D11_INPUT_ELEMENT_DESC element = {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
    if (FAILED(g.device->CreateVertexShader(iv.bytecode.data(), iv.bytecode.size(), nullptr, &vs)) ||
        FAILED(g.device->CreateGeometryShaderWithStreamOutput(iv.bytecode.data(), iv.bytecode.size(), decl, 2, &stride, 1,
                                                               D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &so)) ||
        FAILED(g.device->CreateInputLayout(&element, 1, original.data(), original.size(), &layout))) {
        check(false, "instanced by eye: created with stream output");
        return;
    }
    const float points[3][4] = {{0.1f, 0.2f, 0.9f, 1}, {-0.7f, 0.4f, 2.5f, 2}, {0.3f, -0.6f, 7.0f, 0.5f}};
    const float shift[4] = {0.25f, 0.5f, 0, 0};
    const float remap[8] = {2.5f, -0.5f, 3.0f, 0.75f, 1.5f, 0.25f, 2.0f, -0.125f};  // eye 0's (a, b, c, d), eye 1's
    constexpr UINT kGameInstances = 4, kInstances = 2 * kGameInstances;
    ComPtr<ID3D11Buffer> vb, cb, rcb, out, staging;
    const D3D11_BUFFER_DESC bd = {sizeof(points), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
    const D3D11_BUFFER_DESC cd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    const D3D11_BUFFER_DESC rd = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    const D3D11_BUFFER_DESC od = {stride * 3 * kInstances, D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT, 0, 0, 0};
    const D3D11_BUFFER_DESC sd = {stride * 3 * kInstances, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
    const D3D11_SUBRESOURCE_DATA vi = {points, 0, 0}, ci = {shift, 0, 0}, ri = {remap, 0, 0};
    if (FAILED(g.device->CreateBuffer(&bd, &vi, &vb)) || FAILED(g.device->CreateBuffer(&cd, &ci, &cb)) ||
        FAILED(g.device->CreateBuffer(&rd, &ri, &rcb)) || FAILED(g.device->CreateBuffer(&od, nullptr, &out)) ||
        FAILED(g.device->CreateBuffer(&sd, nullptr, &staging))) {
        check(false, "instanced by eye: buffers");
        return;
    }
    const UINT vbStride = 16, offset = 0;
    g.context->IASetInputLayout(layout.Get());
    g.context->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &vbStride, &offset);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
    g.context->VSSetShader(vs.Get(), nullptr, 0);
    g.context->VSSetConstantBuffers(0, 1, cb.GetAddressOf());
    g.context->VSSetConstantBuffers(13, 1, rcb.GetAddressOf());
    g.context->GSSetShader(so.Get(), nullptr, 0);
    g.context->PSSetShader(nullptr, nullptr, 0);
    g.context->SOSetTargets(1, out.GetAddressOf(), &offset);
    g.context->DrawInstanced(3, kInstances, 0, 0);
    ID3D11Buffer* noneBuffer = nullptr;
    g.context->SOSetTargets(1, &noneBuffer, &offset);
    g.context->GSSetShader(nullptr, nullptr, 0);
    g.context->CopyResource(staging.Get(), out.Get());
    D3D11_MAPPED_SUBRESOURCE map;
    if (FAILED(g.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map))) {
        check(false, "instanced by eye: read back");
        return;
    }
    bool posOk = true, vpOk = true;
    for (UINT inst = 0; inst < kInstances; ++inst)
        for (int v = 0; v < 3; ++v) {
            const auto* row = reinterpret_cast<const uint8_t*>(map.pData) + (inst * 3 + v) * stride;
            float pos[4];
            uint32_t vp = 0;
            std::memcpy(pos, row, 16);
            std::memcpy(&vp, row + 16, 4);
            const UINT view = inst & 1, game = inst >> 1, eye = game & 1;
            const float want0[4] = {points[v][0] + shift[0] * static_cast<float>(eye),
                                    points[v][1] + shift[1] * static_cast<float>(game >> 1), points[v][2], points[v][3]};
            const float* r = remap + 4 * eye;
            const float want1[4] = {r[0] * want0[0] + r[1] * want0[3], r[2] * want0[1] + r[3] * want0[3], want0[2], want0[3]};
            const float* want = view ? want1 : want0;
            for (int c = 0; c < 4; ++c)
                posOk = posOk && close(pos[c], want[c]);
            vpOk = vpOk && vp == (view ? 1 + eye : 0);
        }
    g.context->Unmap(staging.Get(), 0);
    check(posOk, "instanced by eye: view 0 the game's position (its own instance), view 1 its eye's remap (cb13[eye])");
    check(vpOk, "instanced by eye: viewport 0 for view 0, 1 + eye for view 1");
}

void instanced_cases(Gpu& g, const std::vector<uint8_t>& plain, const std::vector<uint8_t>& pixel) {
    char what[200];
    D3D11_FEATURE_DATA_D3D11_OPTIONS3 o3{};
    const bool feature = SUCCEEDED(g.device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS3, &o3, sizeof(o3))) &&
                         o3.VPAndRTArrayIndexFromAnyShaderFeedingRasterizer;
    check(feature, "the device lets a vertex shader pick the viewport (D3D11_OPTIONS3 VPAndRTArrayIndexFromAnyShaderFeedingRasterizer)");
    instanced_case(g, "vs_4_0", plain, 0);
    instanced_case(g, "vs_5_0", compile(with_defines("").c_str(), "vs_5_0"), 0);
    instanced_case(g, "vs_4_0 position in o1", compile(with_defines("#define LATE\n").c_str(), "vs_4_0"), 1);
    instanced_case(g, "vs_4_0 position in pieces", compile(with_defines("#define PIECES\n").c_str(), "vs_4_0"), 0);
    instanced_case(g, "vs_5_0 position in pieces", compile(with_defines("#define PIECES\n").c_str(), "vs_5_0"), 0);
    instanced_case(g, "vs_4_0 no temps", compile(kPassThrough, "vs_4_0"), 0);
    instanced_case(g, "vs_4_0 15 outputs (one register free)", compile(many_outputs(14).c_str(), "vs_4_0"), 0);
    {
        const std::vector<uint8_t> full = compile(many_outputs(15).c_str(), "vs_4_0");
        const dxbc::InstancedView none = dxbc::add_instanced_view(full.data(), full.size());
        check(!full.empty() && none.bytecode.empty() && none.error == "no free output register",
              "instanced vs_4_0 16 outputs: refused (no register free)");
        const dxbc::InstancedView ps = dxbc::add_instanced_view(pixel.data(), pixel.size());
        check(ps.bytecode.empty() && !ps.error.empty(), "instanced: a pixel shader is refused");
        const std::vector<uint8_t> picks = compile(
            "struct O { float4 p : SV_Position; uint vp : SV_ViewportArrayIndex; }; O main(float4 p : POSITION) { O o; "
            "o.p = p; o.vp = 1; return o; }",
            "vs_5_0");
        const dxbc::InstancedView own = dxbc::add_instanced_view(picks.data(), picks.size());
        check(!picks.empty() && own.bytecode.empty(), "instanced: a shader that picks its viewport itself is refused");
    }

    // A shader that lists SV_InstanceID and never reads it: in its signature without a declaration. The twin reads it, so
    // it declares it (AMD's driver crashes on an undeclared input: Assetto Corsa's load, three of CSP's shaders).
    for (const char* profile : {"vs_4_0", "vs_5_0"}) {
        const std::vector<uint8_t> original =
            compile("float4 main(float4 p : POSITION, uint id : SV_InstanceID) : SV_Position { return p; }", profile);
        const dxbc::InstancedView iv = dxbc::add_instanced_view(original.data(), original.size());
        const auto declarations = [&](const std::vector<uint8_t>& code) {
            const uint32_t dcl[4] = {0x04000060u, 0x00101012u, iv.instanceRegister,
                                     8u};  // dcl_input_sgv v<i>.x, instance_id
            const auto* b = reinterpret_cast<const uint8_t*>(dcl);
            int count = 0;
            for (auto at = code.begin(); (at = std::search(at, code.end(), b, b + sizeof(dcl))) != code.end(); ++at)
                ++count;
            return count;
        };
        const std::string label = std::string("instanced ") + profile + " listing SV_InstanceID unread: ";
        check(iv.hadInstance && declarations(original) == 0, (label + "listed, not declared by the compiler").c_str());
        check(!iv.bytecode.empty() && declarations(iv.bytecode) == 1, (label + "the twin declares it once").c_str());
        Microsoft::WRL::ComPtr<ID3D11VertexShader> twin;
        check(!iv.bytecode.empty() &&
                  SUCCEEDED(g.device->CreateVertexShader(iv.bytecode.data(), iv.bytecode.size(), nullptr, &twin)),
              (label + "D3D11 creates it").c_str());
    }
    // A shader that reads SV_InstanceID: it gets the game's own instance (id >> 1) in both views.
    {
        const char* source = R"(
struct O { float4 pos : SV_Position; float4 t : TEXCOORD0; };
O main(float4 p : POSITION, uint id : SV_InstanceID) {
    O o; o.pos = p + float4(0.25 * id, -0.125 * id, 0, 0); o.t = float4(id, id * 2 + 1, 0, 1); return o; })";
        for (const char* profile : {"vs_4_0", "vs_5_0"}) {
            const std::vector<uint8_t> original = compile(source, profile);
            const dxbc::InstancedView iv = dxbc::add_instanced_view(original.data(), original.size());
            std::snprintf(what, sizeof(what), "instanced %s reading SV_InstanceID: converted (v%u, %d reads)%s%s", profile,
                          iv.instanceRegister, iv.instanceReads, iv.error.empty() ? "" : ": ", iv.error.c_str());
            check(!iv.bytecode.empty() && iv.hadInstance && iv.instanceReads > 0, what);
            if (iv.bytecode.empty())
                continue;
            const float remap[4] = {1.5f, 0.25f, 2.0f, -0.5f};
            const float points[3][4] = {{0.1f, 0.2f, 0.5f, 1}, {-0.7f, 0.4f, 0.25f, 2}, {0.3f, -0.6f, 0.75f, 1}};
            DrawSpec d;
            d.elements = {{"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0}};
            d.vertexData = bytes_of(&points[0][0], 12);
            d.cbs.resize(14);
            d.cbs[13] = constant_buffer(g, remap, sizeof(remap));
            d.extra = "TEXCOORD";
            d.instances = 3;
            const Out o = stream_out(g, original, d, false);
            d.instances = 6;
            const Out c = stream_out(g, iv.bytecode, d, true);
            std::string why;
            std::snprintf(what, sizeof(what), "instanced %s reading SV_InstanceID: 3 instances drawn as 6: each pair the "
                          "game's instance (its texcoord the same), views 0 and 1", profile);
            check(views_match(o, c, 3, 3, remap, true, &why), (std::string(what) + (why.empty() ? "" : ": " + why)).c_str());
        }
    }

    // Per-instance vertex data: with the step rate doubled in the layout (the caller's part), each pair reads its instance's.
    {
        const char* source = R"(
struct O { float4 pos : SV_Position; float4 t : TEXCOORD0; };
O main(float4 p : POSITION, float4 offset : OFFSET) { O o; o.pos = p + offset; o.t = offset; return o; })";
        const std::vector<uint8_t> original = compile(source, "vs_4_0");
        const dxbc::InstancedView iv = dxbc::add_instanced_view(original.data(), original.size());
        if (!iv.bytecode.empty()) {
            const float remap[4] = {2.0f, 0.5f, 1.5f, -0.25f};
            const float points[3][4] = {{0.1f, 0.2f, 0.5f, 1}, {-0.7f, 0.4f, 0.25f, 1}, {0.3f, -0.6f, 0.75f, 1}};
            const float offsets[4][4] = {{0.5f, 0, 0, 0}, {0, 0.5f, 0, 0}, {-0.5f, 0, 0, 0}, {0, -0.25f, 0, 0}};
            DrawSpec d;
            d.elements = {{"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
                          {"OFFSET", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1}};
            d.vertexData = bytes_of(&points[0][0], 12);
            d.instanceData = bytes_of(&offsets[0][0], 16);
            d.cbs.resize(14);
            d.cbs[13] = constant_buffer(g, remap, sizeof(remap));
            d.extra = "TEXCOORD";
            d.instances = 4;
            const Out o = stream_out(g, original, d, false);
            d.elements[1].InstanceDataStepRate = 2;
            d.instances = 8;
            const Out c = stream_out(g, iv.bytecode, d, true);
            std::string why;
            check(views_match(o, c, 3, 4, remap, true, &why),
                  ("instanced: per-instance data with the layout's step rate doubled: each pair its instance's data" +
                   (why.empty() ? std::string() : ": " + why))
                      .c_str());
        } else {
            check(false, ("instanced: per-instance shader converted: " + iv.error).c_str());
        }
    }

    // Rasterized on a debug device: a triangle drawn twice as an instanced pair into two viewports of one target, a pixel
    // shader linked to the original's outputs; view 1 lands where the remap puts it; the debug layer has nothing to say.
    {
        Gpu d;
        const bool debug = SUCCEEDED(D3D11CreateDevice(nullptr, driverType, nullptr, D3D11_CREATE_DEVICE_DEBUG,
                                                       nullptr, 0, D3D11_SDK_VERSION, &d.device, nullptr, &d.context));
        if (!debug && FAILED(D3D11CreateDevice(nullptr, driverType, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                               &d.device, nullptr, &d.context))) {
            check(false, "instanced raster: a WARP device");
            return;
        }
        ComPtr<ID3D11InfoQueue> queue;
        if (debug)
            d.device.As(&queue);
        const char* vsSource = R"(
struct O { float4 pos : SV_Position; float4 colour : COLOR0; };
O main(float4 p : POSITION) { O o; o.pos = p; o.colour = float4(1, 0.5, 0.25, 1); return o; })";
        const char* psSource = "float4 main(float4 pos : SV_Position, float4 colour : COLOR0) : SV_Target { return colour; }";
        const std::vector<uint8_t> vsCode = compile(vsSource, "vs_4_0"), psCode = compile(psSource, "ps_4_0");
        const dxbc::InstancedView iv = dxbc::add_instanced_view(vsCode.data(), vsCode.size());
        ComPtr<ID3D11VertexShader> vs;
        ComPtr<ID3D11PixelShader> ps;
        ComPtr<ID3D11InputLayout> layout;
        const D3D11_INPUT_ELEMENT_DESC element = {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0,
                                                  D3D11_INPUT_PER_VERTEX_DATA, 0};
        // The layout made with the game's original shader (as the game makes it), used with the converted one.
        const bool made = !iv.bytecode.empty() &&
                          SUCCEEDED(d.device->CreateVertexShader(iv.bytecode.data(), iv.bytecode.size(), nullptr, &vs)) &&
                          SUCCEEDED(d.device->CreatePixelShader(psCode.data(), psCode.size(), nullptr, &ps)) &&
                          SUCCEEDED(d.device->CreateInputLayout(&element, 1, vsCode.data(), vsCode.size(), &layout));
        check(made, "instanced raster: the converted shader created, the layout made with the original's bytecode");
        if (!made)
            return;
        const UINT w = 64, h = 32;
        D3D11_TEXTURE2D_DESC td = {w, h, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_RENDER_TARGET, 0, 0};
        ComPtr<ID3D11Texture2D> target, staging;
        ComPtr<ID3D11RenderTargetView> rtv;
        d.device->CreateTexture2D(&td, nullptr, &target);
        d.device->CreateRenderTargetView(target.Get(), nullptr, &rtv);
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        d.device->CreateTexture2D(&td, nullptr, &staging);
        // A small triangle around the eye's centre; the remap moves it right by half the focus viewport (b = 0.5 w).
        const float tri[3][4] = {{-0.25f, -0.25f, 0.5f, 1}, {0.0f, 0.25f, 0.5f, 1}, {0.25f, -0.25f, 0.5f, 1}};
        const float remap[4] = {1.0f, 0.5f, 1.0f, 0.0f};
        D3D11_BUFFER_DESC bd = {sizeof(tri), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
        const D3D11_SUBRESOURCE_DATA init = {tri, 0, 0};
        ComPtr<ID3D11Buffer> vb;
        d.device->CreateBuffer(&bd, &init, &vb);
        Gpu& dg = d;
        ComPtr<ID3D11Buffer> rb = constant_buffer(dg, remap, sizeof(remap));
        const D3D11_VIEWPORT vps[2] = {{0, 0, 32, 32, 0, 1}, {32, 0, 32, 32, 0, 1}};
        const float clear[4] = {0, 0, 0, 0};
        const UINT stride = 16, offset = 0;
        d.context->ClearRenderTargetView(rtv.Get(), clear);
        d.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        d.context->RSSetViewports(2, vps);
        d.context->IASetInputLayout(layout.Get());
        d.context->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &offset);
        d.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        d.context->VSSetShader(vs.Get(), nullptr, 0);
        d.context->VSSetConstantBuffers(13, 1, rb.GetAddressOf());
        d.context->PSSetShader(ps.Get(), nullptr, 0);
        d.context->DrawInstanced(3, 2, 0, 0);
        d.context->CopyResource(staging.Get(), target.Get());
        D3D11_MAPPED_SUBRESOURCE map;
        uint32_t px[h][w] = {};
        if (SUCCEEDED(d.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map))) {
            for (UINT y = 0; y < h; ++y)
                std::memcpy(px[y], static_cast<const uint8_t*>(map.pData) + y * map.RowPitch, w * 4);
            d.context->Unmap(staging.Get(), 0);
        }
        // View 0: centred in 0..32 (x 12..20 at mid height); view 1: moved by 0.5 NDC = 8 px: 32 + 16 + 8 = x 52-ish.
        const uint32_t lit = px[18][16], left1 = px[18][32 + 16], right1 = px[18][32 + 16 + 8];
        std::snprintf(what, sizeof(what), "instanced raster: view 0 at the eye's centre (%08x), view 1 in viewport 1 moved by "
                      "the remap (%08x there, %08x where it would be unmoved)", lit, right1, left1);
        const auto colour = [](uint32_t c) {  // (1, 0.5, 0.25, 1) within a step a channel (GPUs round 0.5 either way)
            const int expect[4] = {0xff, 0x80, 0x40, 0xff};
            for (int k = 0; k < 4; ++k)
                if (std::abs(static_cast<int>((c >> (8 * k)) & 0xff) - expect[k]) > 1)
                    return false;
            return true;
        };
        check(colour(lit) && colour(right1) && left1 == 0 && px[18][8] == 0, what);
        if (queue) {
            UINT64 errors = 0;
            const UINT64 n = queue->GetNumStoredMessages();
            for (UINT64 i = 0; i < n; ++i) {
                SIZE_T len = 0;
                queue->GetMessage(i, nullptr, &len);
                std::vector<uint8_t> buf(len);
                auto* m = reinterpret_cast<D3D11_MESSAGE*>(buf.data());
                if (SUCCEEDED(queue->GetMessage(i, m, &len)) &&
                    (m->Severity == D3D11_MESSAGE_SEVERITY_ERROR || m->Severity == D3D11_MESSAGE_SEVERITY_CORRUPTION)) {
                    ++errors;
                    std::printf("     debug layer: %.*s\n", static_cast<int>(m->DescriptionByteLength), m->pDescription);
                }
            }
            std::snprintf(what, sizeof(what), "instanced raster: the debug layer reports no errors (%llu)",
                          static_cast<unsigned long long>(errors));
            check(errors == 0, what);
        } else {
            std::printf("     (no debug layer on this machine: linkage not checked)\n");
        }
    }
}

// A game's vertex shaders from a folder (VS_*.dxbc): each converted, created, and drawn both ways with inputs made from
// its input signature and pseudo-random vertex and constant data; view 0 must be its own position bit for bit.
void real_shaders(Gpu& g, const char* folder) {
    namespace fs = std::filesystem;
    unsigned files = 0, converted = 0, created = 0, matched = 0, skipped = 0, byEyeCreated = 0;
    std::map<std::string, unsigned> refused;
    std::vector<std::string> mismatches;
    uint32_t seed = 12345;
    const auto next = [&] {
        seed = seed * 1664525u + 1013904223u;
        return seed;
    };
    std::vector<float> constants(4096 * 4);
    for (float& f : constants)
        f = static_cast<float>(next() % 2000) / 1000.0f - 1.0f;
    const float remap[4] = {3.2f, -0.4f, 1.7f, 0.2f};
    std::vector<ComPtr<ID3D11Buffer>> cbs(14);
    for (int s = 0; s < 13; ++s)
        cbs[s] = constant_buffer(g, constants.data(), static_cast<UINT>(constants.size() * 4));
    cbs[13] = constant_buffer(g, remap, sizeof(remap));
    for (const auto& entry : fs::directory_iterator(folder)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("VS_", 0) != 0 || entry.path().extension() != ".dxbc")
            continue;
        ++files;
        std::vector<uint8_t> code;
        if (FILE* f = nullptr; _wfopen_s(&f, entry.path().c_str(), L"rb") == 0 && f) {
            std::fseek(f, 0, SEEK_END);
            code.resize(static_cast<size_t>(std::ftell(f)));
            std::fseek(f, 0, SEEK_SET);
            code.resize(std::fread(code.data(), 1, code.size(), f));
            std::fclose(f);
        }
        if (const dxbc::PositionRemap pr = dxbc::add_position_remap(code.data(), code.size()); !pr.bytecode.empty()) {
            ComPtr<ID3D11VertexShader> remapped;
            const bool made = SUCCEEDED(g.device->CreateVertexShader(pr.bytecode.data(), pr.bytecode.size(), nullptr, &remapped));
            std::printf("     position remap %s: rectangle row %d, size row %d%s\n", name.c_str(), pr.rectRow, pr.sizeRow,
                        made ? "" : ", NOT CREATED");
            if (!made)
                mismatches.push_back(name + ": position remap not created");
        }
        {  // ACC's way (the game's own instanced stereo): each eye's remap and viewport by its instance
            dxbc::InstancedViewOptions byEye;
            byEye.remapByInstance = true;
            const dxbc::InstancedView ive = dxbc::add_instanced_view(code.data(), code.size(), byEye);
            ComPtr<ID3D11VertexShader> made;
            if (!ive.bytecode.empty() &&
                SUCCEEDED(g.device->CreateVertexShader(ive.bytecode.data(), ive.bytecode.size(), nullptr, &made)))
                ++byEyeCreated;
            else
                mismatches.push_back(name + ": instanced by eye " + (ive.bytecode.empty() ? ive.error : "not created"));
        }
        const dxbc::InstancedView iv = dxbc::add_instanced_view(code.data(), code.size());
        if (iv.bytecode.empty()) {
            ++refused[iv.error];
            continue;
        }
        ++converted;
        ComPtr<ID3D11VertexShader> vs;
        if (FAILED(g.device->CreateVertexShader(iv.bytecode.data(), iv.bytecode.size(), nullptr, &vs))) {
            mismatches.push_back(name + ": not created");
            continue;
        }
        ++created;
        // Inputs from the original's signature: one buffer, a 16-byte element each, float / uint / sint by its type.
        ComPtr<ID3D11ShaderReflection> reflection;
        if (FAILED(D3DReflect(code.data(), code.size(), IID_PPV_ARGS(&reflection)))) {
            ++skipped;
            continue;
        }
        D3D11_SHADER_DESC sd{};
        reflection->GetDesc(&sd);
        DrawSpec d;
        std::vector<std::string> names(sd.InputParameters);
        UINT offset = 0;
        std::vector<uint8_t> kinds;
        for (UINT i = 0; i < sd.InputParameters; ++i) {
            D3D11_SIGNATURE_PARAMETER_DESC p{};
            reflection->GetInputParameterDesc(i, &p);
            if (p.SystemValueType != D3D_NAME_UNDEFINED)
                continue;
            names[i] = p.SemanticName;
            const DXGI_FORMAT format = p.ComponentType == D3D_REGISTER_COMPONENT_UINT32   ? DXGI_FORMAT_R32G32B32A32_UINT
                                       : p.ComponentType == D3D_REGISTER_COMPONENT_SINT32 ? DXGI_FORMAT_R32G32B32A32_SINT
                                                                                          : DXGI_FORMAT_R32G32B32A32_FLOAT;
            d.elements.push_back({names[i].c_str(), p.SemanticIndex, format, 0, offset, D3D11_INPUT_PER_VERTEX_DATA, 0});
            kinds.push_back(format == DXGI_FORMAT_R32G32B32A32_FLOAT ? 0 : 1);
            offset += 16;
        }
        d.vertexStride = offset ? offset : 16;
        d.vertices = 3;
        d.vertexData.resize(static_cast<size_t>(d.vertexStride) * d.vertices);
        for (UINT v = 0; v < d.vertices; ++v)
            for (size_t e = 0; e < kinds.size(); ++e)
                for (int k = 0; k < 4; ++k) {
                    uint8_t* at = d.vertexData.data() + v * d.vertexStride + e * 16 + k * 4;
                    if (kinds[e]) {
                        const uint32_t u = next() % 4;  // indices kept small
                        std::memcpy(at, &u, 4);
                    } else {
                        const float f = k == 3 ? 1.0f : static_cast<float>(next() % 2000) / 1000.0f - 1.0f;
                        std::memcpy(at, &f, 4);
                    }
                }
        d.cbs = cbs;
        const Out o = stream_out(g, code, d, false);
        d.instances = 2;
        const Out c = stream_out(g, iv.bytecode, d, true);
        std::string why;
        if (views_match(o, c, 3, 1, remap, false, &why))
            ++matched;
        else if (mismatches.size() < 8)
            mismatches.push_back(name + (o.ok && c.ok ? ": " + why : ": not streamed"));
    }
    std::string why;
    for (const auto& [reason, n] : refused)
        why += (why.empty() ? "" : ", ") + reason + " x" + std::to_string(n);
    char what[400];
    std::snprintf(what, sizeof(what), "the folder's %u vertex shaders: %u converted (refused: %s), %u created, %u matched "
                  "both views (%u skipped: no reflection)",
                  files, converted, why.empty() ? "none" : why.c_str(), created, matched, skipped);
    for (const std::string& m : mismatches)
        std::printf("     %s\n", m.c_str());
    check(files > 0 && created == converted && matched + skipped == created, what);
    std::snprintf(what, sizeof(what), "the folder's %u vertex shaders: %u instanced by eye (ACC's instanced stereo) and created",
                  files, byEyeCreated);
    check(byEyeCreated == files, what);
}

// ---- add_focus_mip_bias: a pixel shader's samples biased inside a rectangle ----

// A 256x128 texture whose mip k is all one colour (R = 40 k + 20, G = 200 - 40 k), point-filtered, over a 64x32 target:
// four texels a pixel each way, so mip 2 (R 100); with a bias of -1, mip 1 (R 60).
const char* kMipVs = R"(
struct O { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
O main(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
)";
const char* kMipPsHead = R"(
Texture2D t : register(t0);
SamplerState s : register(s0);
SamplerComparisonState cs : register(s1);
struct O { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
)";
uint8_t mip_red(int level) { return static_cast<uint8_t>(40 * level + 20); }

struct MipScene {
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11SamplerState> point;
    ComPtr<ID3D11Texture2D> target, staging;
    ComPtr<ID3D11RenderTargetView> rtv;
    bool ok = false;
};

MipScene mip_scene(Gpu& g) {
    MipScene m;
    const std::vector<uint8_t> vsCode = compile(kMipVs, "vs_4_0");
    D3D11_TEXTURE2D_DESC td = {256, 128, 0, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_SHADER_RESOURCE, 0, 0};
    std::vector<std::vector<uint32_t>> levels;
    levels.reserve(16);  // init holds pointers into them
    std::vector<D3D11_SUBRESOURCE_DATA> init;
    for (UINT w = 256, h = 128, level = 0; w || h; w /= 2, h /= 2, ++level) {
        const UINT lw = std::max(w, 1u), lh = std::max(h, 1u);
        const uint32_t green = static_cast<uint32_t>(200 - 20 * static_cast<int>(level)) & 0xff;
        const uint32_t rgba = mip_red(static_cast<int>(level)) | (green << 8) | 0xff000000u;
        levels.emplace_back(size_t{lw} * lh, rgba);
        init.push_back({levels.back().data(), lw * 4, 0});
        if (w <= 1 && h <= 1)
            break;
    }
    td.MipLevels = static_cast<UINT>(init.size());
    ComPtr<ID3D11Texture2D> texture;
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    D3D11_TEXTURE2D_DESC rd = {64, 32, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_RENDER_TARGET, 0, 0};
    if (vsCode.empty() || FAILED(g.device->CreateVertexShader(vsCode.data(), vsCode.size(), nullptr, &m.vs)) ||
        FAILED(g.device->CreateTexture2D(&td, init.data(), &texture)) ||
        FAILED(g.device->CreateShaderResourceView(texture.Get(), nullptr, &m.srv)) ||
        FAILED(g.device->CreateSamplerState(&sd, &m.point)) || FAILED(g.device->CreateTexture2D(&rd, nullptr, &m.target)) ||
        FAILED(g.device->CreateRenderTargetView(m.target.Get(), nullptr, &m.rtv)))
        return m;
    rd.Usage = D3D11_USAGE_STAGING;
    rd.BindFlags = 0;
    rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    m.ok = SUCCEEDED(g.device->CreateTexture2D(&rd, nullptr, &m.staging));
    return m;
}

// Draws the target full through `ps` with b13 = (rect, (inside, outside)); each pixel's RGBA (64x32), empty when not
// drawn.
std::vector<uint8_t> mip_draw(Gpu& g, MipScene& m, const std::vector<uint8_t>& ps, const float (&rect)[4], float inside,
                              float outside = 0) {
    ComPtr<ID3D11PixelShader> shader;
    if (!m.ok || FAILED(g.device->CreatePixelShader(ps.data(), ps.size(), nullptr, &shader)))
        return {};
    const float constants[8] = {rect[0], rect[1], rect[2], rect[3], inside, outside, 0, 0};
    ComPtr<ID3D11Buffer> cb = constant_buffer(g, constants, sizeof(constants));
    const D3D11_VIEWPORT viewport = {0, 0, 64, 32, 0, 1};
    const float clear[4] = {0, 0, 0, 0};
    g.context->ClearRenderTargetView(m.rtv.Get(), clear);
    g.context->OMSetRenderTargets(1, m.rtv.GetAddressOf(), nullptr);
    g.context->RSSetViewports(1, &viewport);
    g.context->IASetInputLayout(nullptr);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->VSSetShader(m.vs.Get(), nullptr, 0);
    g.context->PSSetShader(shader.Get(), nullptr, 0);
    g.context->PSSetShaderResources(0, 1, m.srv.GetAddressOf());
    g.context->PSSetSamplers(0, 1, m.point.GetAddressOf());
    g.context->PSSetConstantBuffers(13, 1, cb.GetAddressOf());
    g.context->Draw(3, 0);
    g.context->CopyResource(m.staging.Get(), m.target.Get());
    D3D11_MAPPED_SUBRESOURCE map;
    if (FAILED(g.context->Map(m.staging.Get(), 0, D3D11_MAP_READ, 0, &map)))
        return {};
    std::vector<uint8_t> red(64 * 32 * 4);
    for (int y = 0; y < 32; ++y)
        std::memcpy(red.data() + y * 64 * 4, static_cast<const uint8_t*>(map.pData) + y * map.RowPitch, 64 * 4);
    g.context->Unmap(m.staging.Get(), 0);
    return red;
}

// Pixels whose channel `c` isn't `want`, in x0 <= x < x1 (all rows).
int off(const std::vector<uint8_t>& px, int x0, int x1, int c, uint8_t want) {
    int n = 0;
    for (int y = 0; y < 32; ++y)
        for (int x = x0; x < x1; ++x)
            n += px[(y * 64 + x) * 4 + c] != want;
    return n;
}

// One pixel shader: the original everywhere mip 2; converted, mip 1 inside the right half (x >= 32) and mip 2 outside;
// with an empty rectangle, mip 2 everywhere; with -2 inside and -1 outside, mip 0 and mip 1. `levelChannel` (blue): a
// SampleLevel at mip 3 the bias mustn't touch.
void mip_case(Gpu& g, MipScene& m, const char* name, const char* body, const char* profile, int samples, int leftAlone,
              bool levelChannel = false) {
    const std::string source = std::string(kMipPsHead) + body;
    const std::vector<uint8_t> original = compile(source.c_str(), profile);
    const dxbc::FocusMipBias b = dxbc::add_focus_mip_bias(original.data(), original.size());
    const std::string what = std::string("focus mip bias, ") + name;
    if (original.empty() || b.bytecode.empty()) {
        check(false, (what + ": converted (" + b.error + ")").c_str());
        return;
    }
    check(dxbc::checksum_ok(b.bytecode.data(), b.bytecode.size()) && b.samples == samples && b.leftAlone == leftAlone,
          (what + ": converted, checksum, " + std::to_string(b.samples) + " biased, " + std::to_string(b.leftAlone) +
           " left alone").c_str());
    const float right[4] = {32, 0, 64, 32}, none[4] = {0, 0, 0, 0};
    const std::vector<uint8_t> before = mip_draw(g, m, original, right, -1);
    const std::vector<uint8_t> after = mip_draw(g, m, b.bytecode, right, -1);
    const std::vector<uint8_t> empty = mip_draw(g, m, b.bytecode, none, -1);
    const std::vector<uint8_t> both = mip_draw(g, m, b.bytecode, right, -2, -1);
    const bool drawn = !before.empty() && !after.empty() && !empty.empty() && !both.empty();
    check(drawn && off(before, 0, 64, 0, mip_red(2)) == 0, (what + ": the original samples mip 2 everywhere").c_str());
    check(drawn && off(after, 0, 32, 0, mip_red(2)) == 0 && off(after, 32, 64, 0, mip_red(1)) == 0,
          (what + ": converted, mip 1 inside the rectangle and mip 2 outside").c_str());
    check(drawn && off(empty, 0, 64, 0, mip_red(2)) == 0, (what + ": an empty rectangle changes nothing").c_str());
    check(drawn && off(both, 0, 32, 0, mip_red(1)) == 0 && off(both, 32, 64, 0, mip_red(0)) == 0,
          (what + ": -2 inside and -1 outside, mip 0 and mip 1").c_str());
    if (levelChannel)
        check(drawn && off(after, 0, 64, 2, mip_red(3)) == 0, (what + ": SampleLevel stays at mip 3").c_str());
}

void mip_bias_cases(Gpu& g) {
    MipScene m = mip_scene(g);
    check(m.ok, "focus mip bias: the mip texture and target");
    mip_case(g, m, "ps_4_0 SV_Position not read (as LMU's)", "float4 main(O i) : SV_Target { return t.Sample(s, i.uv); }",
             "ps_4_0", 1, 0);
    mip_case(g, m, "ps_4_0 SV_Position.x read",
             "float4 main(O i) : SV_Target { return t.Sample(s, i.uv) + (i.pos.x < -1 ? 1 : 0); }", "ps_4_0", 1, 0);
    mip_case(g, m, "ps_5_0 sample with an offset",
             "float4 main(O i) : SV_Target { return t.Sample(s, i.uv, int2(1, 0)); }", "ps_5_0", 1, 0);
    mip_case(g, m, "ps_4_0 two samples, a SampleLevel",
             "float4 main(O i) : SV_Target { float4 a = t.Sample(s, i.uv); float4 c = t.Sample(s, i.uv.yx);"
             " return float4(a.r, c.g, t.SampleLevel(s, i.uv, 3).r, 1); }",
             "ps_4_0", 2, 1, true);

    const auto refused = [&](const char* name, const char* body, const char* profile, const char* error) {
        const std::string source = std::string(kMipPsHead) + body;
        const std::vector<uint8_t> code = compile(source.c_str(), profile);
        const dxbc::FocusMipBias b = dxbc::add_focus_mip_bias(code.data(), code.size());
        check(!code.empty() && b.bytecode.empty() && b.error == error,
              (std::string("focus mip bias refuses ") + name + " (" + b.error + ")").c_str());
    };
    refused("a shader without SV_Position", "float4 main(float2 uv : TEXCOORD0) : SV_Target { return t.Sample(s, uv); }",
            "ps_4_0", "no SV_Position input");
    refused("one with nothing to bias", "float4 main(O i) : SV_Target { return t.SampleLevel(s, i.uv, 1); }", "ps_4_0",
            "no plain samples");
    refused("one using b13", "cbuffer C : register(b13) { float4 k; } float4 main(O i) : SV_Target { return t.Sample(s, i.uv) * k; }",
            "ps_4_0", "the bias's constant buffer slot is in use");
    const std::vector<uint8_t> vs = compile(kMipVs, "vs_4_0");
    const dxbc::FocusMipBias v = dxbc::add_focus_mip_bias(vs.data(), vs.size());
    check(v.bytecode.empty() && !v.error.empty(), "focus mip bias refuses a vertex shader");
}

// A game's pixel shaders (PS_*.dxbc, e.g. tools/rdc/view_census.py RDC_PS_BYTECODE; local only): each converted or
// refused for a reason, and every converted one created by the device.
// ACC's leaf-edge twins (logs\shaders\leaf-<n>.dxbc of a dev run, local only): each original through the discard-only
// bias, created on this device, its biased copies counted.
void leaf_pixel_shaders(Gpu& g, const char* folder) {
    namespace fs = std::filesystem;
    unsigned files = 0, converted = 0, created = 0, samples = 0;
    std::map<std::string, unsigned> refused;
    for (const auto& entry : fs::directory_iterator(folder)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("leaf-", 0) != 0 || name.find("-twin") != std::string::npos || entry.path().extension() != ".dxbc")
            continue;
        ++files;
        std::vector<uint8_t> code;
        if (FILE* f = nullptr; _wfopen_s(&f, entry.path().c_str(), L"rb") == 0 && f) {
            std::fseek(f, 0, SEEK_END);
            code.resize(static_cast<size_t>(std::ftell(f)));
            std::fseek(f, 0, SEEK_SET);
            code.resize(std::fread(code.data(), 1, code.size(), f));
            std::fclose(f);
        }
        dxbc::FocusMipBiasOptions o;
        o.discardOnly = true;
        dxbc::FocusMipBias b;
        for (uint32_t cb = 13; cb >= 8; --cb) {
            o.cbSlot = cb;
            b = dxbc::add_focus_mip_bias(code.data(), code.size(), o);
            if (b.error != "the bias's constant buffer slot is in use")
                break;
        }
        if (b.bytecode.empty()) {
            ++refused[b.error];
            continue;
        }
        ++converted;
        samples += static_cast<unsigned>(b.samples);
        const std::wstring out = entry.path().wstring() + L".new";
        if (FILE* f = nullptr; _wfopen_s(&f, out.c_str(), L"wb") == 0 && f) {
            std::fwrite(b.bytecode.data(), 1, b.bytecode.size(), f);
            std::fclose(f);
        }
        ComPtr<ID3D11PixelShader> ps;
        if (SUCCEEDED(g.device->CreatePixelShader(b.bytecode.data(), b.bytecode.size(), nullptr, &ps)))
            ++created;
        else
            std::printf("     not created: %s\n", name.c_str());
    }
    if (!files)
        return;
    std::printf("     leaf shaders: %u, converted %u (%u samples biased), created %u\n", files, converted, samples, created);
    {  // the same shaders through add_pixel_position_remap (ACC's MVR: the focus pixels at the eye's screen position)
        unsigned pc = 0, pcreated = 0;
        std::map<std::string, unsigned> prefused;
        for (const auto& entry : fs::directory_iterator(folder)) {
            const std::string name = entry.path().filename().string();
            if (name.rfind("leaf-", 0) != 0 || name.find("-twin") != std::string::npos || entry.path().extension() != ".dxbc")
                continue;
            std::vector<uint8_t> code;
            if (FILE* f = nullptr; _wfopen_s(&f, entry.path().c_str(), L"rb") == 0 && f) {
                std::fseek(f, 0, SEEK_END);
                code.resize(static_cast<size_t>(std::ftell(f)));
                std::fseek(f, 0, SEEK_SET);
                code.resize(std::fread(code.data(), 1, code.size(), f));
                std::fclose(f);
            }
            dxbc::PixelPositionRemap pr;
            for (uint32_t cb = 12; cb >= 8; --cb) {
                dxbc::PixelPositionRemapOptions po;
                po.cbSlot = cb;
                pr = dxbc::add_pixel_position_remap(code.data(), code.size(), po);
                if (pr.error != "the remap's constant buffer slot is in use")
                    break;
            }
            if (pr.bytecode.empty()) {
                ++prefused[pr.error];
                continue;
            }
            ++pc;
            ComPtr<ID3D11PixelShader> ps;
            if (SUCCEEDED(g.device->CreatePixelShader(pr.bytecode.data(), pr.bytecode.size(), nullptr, &ps)))
                ++pcreated;
        }
        std::printf("     position remap: converted %u, created %u\n", pc, pcreated);
        for (const auto& [why, n] : prefused)
            std::printf("     position remap refused %u: %s\n", n, why.c_str());
        check(pc == pcreated, "position remap: every converted game pixel shader is created");
    }
    for (const auto& [why, n] : refused)
        std::printf("     refused %u: %s\n", n, why.c_str());
    check(converted > 0 && created == converted, "leaf edges: every converted game pixel shader is created");
}

void real_pixel_shaders(Gpu& g, const char* folder) {
    namespace fs = std::filesystem;
    unsigned files = 0, converted = 0, created = 0, samples = 0;
    std::map<std::string, unsigned> refused;
    std::vector<std::string> failed;
    for (const auto& entry : fs::directory_iterator(folder)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("PS_", 0) != 0 || entry.path().extension() != ".dxbc")
            continue;
        ++files;
        std::vector<uint8_t> code;
        if (FILE* f = nullptr; _wfopen_s(&f, entry.path().c_str(), L"rb") == 0 && f) {
            std::fseek(f, 0, SEEK_END);
            code.resize(static_cast<size_t>(std::ftell(f)));
            std::fseek(f, 0, SEEK_SET);
            code.resize(std::fread(code.data(), 1, code.size(), f));
            std::fclose(f);
        }
        const dxbc::FocusMipBias b = dxbc::add_focus_mip_bias(code.data(), code.size());
        if (b.bytecode.empty()) {
            ++refused[b.error];
            continue;
        }
        ++converted;
        samples += static_cast<unsigned>(b.samples);
        ComPtr<ID3D11PixelShader> ps;
        if (SUCCEEDED(g.device->CreatePixelShader(b.bytecode.data(), b.bytecode.size(), nullptr, &ps)))
            ++created;
        else
            failed.push_back(name);
    }
    if (!files)
        return;
    std::printf("     game pixel shaders: %u, converted %u (%u samples biased), created %u\n", files, converted, samples,
                created);
    for (const auto& [why, n] : refused)
        std::printf("     refused %u: %s\n", n, why.c_str());
    for (const std::string& f : failed)
        std::printf("     not created: %s\n", f.c_str());
    check(converted > 0 && created == converted, "focus mip bias: every converted game pixel shader is created");
    // The same shaders through add_own_pixel_loads (the SCS games' signs): which convert, each created.
    unsigned ownConverted = 0, ownCreated = 0, ownLoads = 0;
    std::vector<std::string> ownNames;
    for (const auto& entry : fs::directory_iterator(folder)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("PS_", 0) != 0 || entry.path().extension() != ".dxbc")
            continue;
        std::vector<uint8_t> code;
        if (FILE* f = nullptr; _wfopen_s(&f, entry.path().c_str(), L"rb") == 0 && f) {
            std::fseek(f, 0, SEEK_END);
            code.resize(static_cast<size_t>(std::ftell(f)));
            std::fseek(f, 0, SEEK_SET);
            code.resize(std::fread(code.data(), 1, code.size(), f));
            std::fclose(f);
        }
        const dxbc::OwnPixelLoads o = dxbc::add_own_pixel_loads(code.data(), code.size());
        if (o.bytecode.empty())
            continue;
        ++ownConverted;
        ownLoads += static_cast<unsigned>(o.loads);
        ownNames.push_back(name);
        ComPtr<ID3D11PixelShader> ps;
        if (SUCCEEDED(g.device->CreatePixelShader(o.bytecode.data(), o.bytecode.size(), nullptr, &ps)))
            ++ownCreated;
    }
    std::printf("     own pixel loads: %u game pixel shaders converted (%u ld coordinates), %u created\n", ownConverted,
                ownLoads, ownCreated);
    for (const std::string& n : ownNames)
        std::printf("       %s\n", n.c_str());
    check(ownCreated == ownConverted, "own pixel loads: every converted game pixel shader is created");
}

// A compiled shader's container with its program chunk replaced by `program` (its signatures kept): malformed programs
// that must be refused, never read past their ends. The checksum is left zero (the edits don't check it).
std::vector<uint8_t> with_program(const std::vector<uint8_t>& container, std::vector<uint32_t> program) {
    if (container.size() < 32 || program.size() < 2)
        return {};
    program[1] = static_cast<uint32_t>(program.size());
    uint32_t count = 0;
    std::memcpy(&count, container.data() + 28, 4);
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> chunks;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t at = 0, cc = 0, len = 0;
        std::memcpy(&at, container.data() + 32 + i * 4, 4);
        std::memcpy(&cc, container.data() + at, 4);
        std::memcpy(&len, container.data() + at + 4, 4);
        std::vector<uint8_t> data(container.data() + at + 8, container.data() + at + 8 + len);
        if (std::memcmp(&cc, "SHDR", 4) == 0 || std::memcmp(&cc, "SHEX", 4) == 0)
            data.assign(reinterpret_cast<const uint8_t*>(program.data()),
                        reinterpret_cast<const uint8_t*>(program.data()) + program.size() * 4);
        chunks.emplace_back(cc, std::move(data));
    }
    uint32_t total = 32 + count * 4;
    for (const auto& c : chunks)
        total += 8 + static_cast<uint32_t>(c.second.size());
    std::vector<uint8_t> out(total, 0);
    std::memcpy(out.data(), "DXBC", 4);
    const uint32_t one = 1;
    std::memcpy(out.data() + 20, &one, 4);
    std::memcpy(out.data() + 24, &total, 4);
    std::memcpy(out.data() + 28, &count, 4);
    uint32_t at = 32 + count * 4;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t len = static_cast<uint32_t>(chunks[i].second.size());
        std::memcpy(out.data() + 32 + i * 4, &at, 4);
        std::memcpy(out.data() + at, &chunks[i].first, 4);
        std::memcpy(out.data() + at + 4, &len, 4);
        if (len)
            std::memcpy(out.data() + at + 8, chunks[i].second.data(), len);
        at += 8 + len;
    }
    return out;
}

// Malformed token streams: each refused with an error (the caller keeps the original shader), none read past its end.
// ---- add_own_pixel_loads: ld at a projected screen position reads the pixel's own texel ----

// A 64x32 R32_FLOAT texture whose texel (x, y) holds x + 100 y. The vertex shader hands every pixel the same "projected
// position" (w 2, screen 0.25 and 0.75 times w), as an eye's interpolant reaches a focus view's pixels: the game's
// shader then reads texel (16, 24) everywhere; converted, each pixel its own.
const char* kOwnVs = R"(
struct O { float4 pos : SV_Position; float3 s : TEXCOORD3; };
O main(uint id : SV_VertexID) {
    O o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    o.s = float3(2, 0.5, 1.5);
    return o;
}
)";
const char* kOwnPsHead = R"(
Texture2D<float> t : register(t0);
cbuffer C : register(b0) { float4 nt; float4 vsz; };
struct O { float4 pos : SV_Position; float3 s : TEXCOORD3; };
)";

std::vector<float> own_draw(Gpu& g, const std::vector<uint8_t>& ps) {
    std::vector<float> texels(64 * 32);
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 64; ++x)
            texels[y * 64 + x] = static_cast<float>(x + 100 * y);
    const D3D11_SUBRESOURCE_DATA init = {texels.data(), 64 * 4, 0};
    D3D11_TEXTURE2D_DESC td = {64, 32, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    ComPtr<ID3D11Texture2D> tex, target, staging;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> shader;
    const std::vector<uint8_t> vsCode = compile(kOwnVs, "vs_5_0");
    if (vsCode.empty() || FAILED(g.device->CreateTexture2D(&td, &init, &tex)) ||
        FAILED(g.device->CreateShaderResourceView(tex.Get(), nullptr, &srv)) ||
        FAILED(g.device->CreateVertexShader(vsCode.data(), vsCode.size(), nullptr, &vs)) ||
        FAILED(g.device->CreatePixelShader(ps.data(), ps.size(), nullptr, &shader)))
        return {};
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(g.device->CreateTexture2D(&td, nullptr, &target)) ||
        FAILED(g.device->CreateRenderTargetView(target.Get(), nullptr, &rtv)))
        return {};
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(g.device->CreateTexture2D(&td, nullptr, &staging)))
        return {};
    // normalized_to_texture and viewport_size of a full view (the corner's would scale both the same way).
    const float constants[8] = {1, 1, 1, 1, 64, 32, 1, 1};
    ComPtr<ID3D11Buffer> cb = constant_buffer(g, constants, sizeof(constants));
    const D3D11_VIEWPORT viewport = {0, 0, 64, 32, 0, 1};
    g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    g.context->RSSetViewports(1, &viewport);
    g.context->IASetInputLayout(nullptr);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->VSSetShader(vs.Get(), nullptr, 0);
    g.context->PSSetShader(shader.Get(), nullptr, 0);
    g.context->PSSetShaderResources(0, 1, srv.GetAddressOf());
    g.context->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
    g.context->Draw(3, 0);
    g.context->CopyResource(staging.Get(), target.Get());
    D3D11_MAPPED_SUBRESOURCE map;
    if (FAILED(g.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map)))
        return {};
    std::vector<float> out(64 * 32);
    for (int y = 0; y < 32; ++y)
        std::memcpy(out.data() + y * 64, static_cast<const uint8_t*>(map.pData) + y * map.RowPitch, 64 * 4);
    g.context->Unmap(staging.Get(), 0);
    return out;
}

void own_pixel_loads_cases(Gpu& g) {
    // Prism's shape (PS 10395 of ats_signs_frame3536): screen = s.yz / s.x, times normalized_to_texture.xy, times
    // viewport_size.xy / viewport_size.zw, to an int, ld.
    const char* body =
        "float4 main(O i) : SV_Target { float2 uv = i.s.yz / i.s.x; uv = uv * nt.xy; uv = uv * (vsz.xy / vsz.zw);"
        " int2 p = (int2)uv; return float4(t.Load(int3(p, 0)), 0, 0, 1); }";
    const std::vector<uint8_t> original = compile((std::string(kOwnPsHead) + body).c_str(), "ps_5_0");
    const dxbc::OwnPixelLoads c = dxbc::add_own_pixel_loads(original.data(), original.size());
    check(!original.empty() && !c.bytecode.empty() && c.loads == 1 && dxbc::checksum_ok(c.bytecode.data(), c.bytecode.size()),
          ("own pixel loads: converted, one ld coordinate (" + c.error + ")").c_str());
    if (c.bytecode.empty())
        return;
    const std::vector<float> before = own_draw(g, original), after = own_draw(g, c.bytecode);
    const bool drawn = before.size() == 64 * 32 && after.size() == 64 * 32;
    std::printf("     own pixel loads: pixel 10,20 before %.0f after %.0f; pixel 63,0 before %.0f after %.0f\n",
                drawn ? before[20 * 64 + 10] : -1, drawn ? after[20 * 64 + 10] : -1, drawn ? before[63] : -1,
                drawn ? after[63] : -1);
    check(drawn && before[20 * 64 + 10] == 16 + 2400 && before[63] == 16 + 2400,
          "own pixel loads: the game's shader reads the interpolant's texel (16, 24) everywhere");
    bool own = drawn;
    for (int y = 0; own && y < 32; ++y)
        for (int x = 0; x < 64; ++x)
            own = own && after[y * 64 + x] == static_cast<float>(x + 100 * y);
    check(own, "own pixel loads: converted, every pixel reads its own texel");

    // Refused: the coordinate gains an offset (a refraction's), and no ld at all.
    const char* offset =
        "float4 main(O i) : SV_Target { float2 uv = i.s.yz / i.s.x; uv = uv * nt.xy + 0.01;"
        " int2 p = (int2)(uv * vsz.xy); return float4(t.Load(int3(p, 0)), 0, 0, 1); }";
    const std::vector<uint8_t> shifted = compile((std::string(kOwnPsHead) + offset).c_str(), "ps_5_0");
    check(!shifted.empty() && dxbc::add_own_pixel_loads(shifted.data(), shifted.size()).bytecode.empty(),
          "own pixel loads: a coordinate with an offset is left alone");
    const std::vector<uint8_t> none = compile((std::string(kOwnPsHead) +
                                               "float4 main(O i) : SV_Target { return i.s.yzxx / i.s.x; }").c_str(),
                                              "ps_5_0");
    check(!none.empty() && dxbc::add_own_pixel_loads(none.data(), none.size()).bytecode.empty(),
          "own pixel loads: a shader without such an ld is left alone");
}

void malformed_cases() {
    const std::vector<uint8_t> vs = compile(kPassThrough, "vs_4_0");
    const std::vector<uint8_t> ps = compile(
        "Texture2D t : register(t0); SamplerState s : register(s0);"
        "float4 main(float4 p : SV_Position) : SV_Target { return t.Sample(s, p.xy); }", "ps_4_0");
    check(!vs.empty() && !ps.empty(), "malformed: the carrier shaders compiled");
    if (vs.empty() || ps.empty())
        return;
    const uint32_t vsVersion = (1u << 16) | (4u << 4), psVersion = 4u << 4;
    const auto op = [](uint32_t code, uint32_t length) { return code | (length << 24); };
    const uint32_t kExtended = 0x80000000u, kRet = 62, kMov = 54, kDclTemps = 104, kDclCb = 89, kCustomData = 53,
                   kSample = 69;
    struct Case {
        const char* name;
        std::vector<uint32_t> tokens;  // tokens[1] (the length) filled in
    };
    // Each program's last instruction is the malformed one: nothing after it in the chunk to read by mistake.
    const Case vertex[] = {
        {"a truncated extended opcode chain", {vsVersion, 0, op(kMov, 2) | kExtended, kExtended}},
        {"dcl_temps of one token", {vsVersion, 0, op(kDclTemps, 1)}},
        {"dcl_constantbuffer of two tokens", {vsVersion, 0, op(kDclCb, 2), 0x00008000u /* a constant buffer, no indices */}},
        {"customdata at the program's end", {vsVersion, 0, op(kRet, 1), kCustomData}},
    };
    for (const Case& c : vertex) {
        const std::vector<uint8_t> bad = with_program(vs, c.tokens);
        const dxbc::SecondView sv = dxbc::add_second_view(bad.data(), bad.size());
        check(!bad.empty() && sv.bytecode.empty() && !sv.error.empty(), (std::string("malformed: second view refuses ") + c.name).c_str());
        const dxbc::InstancedView iv = dxbc::add_instanced_view(bad.data(), bad.size());
        check(!bad.empty() && iv.bytecode.empty() && !iv.error.empty(), (std::string("malformed: instanced view refuses ") + c.name).c_str());
    }
    std::vector<uint32_t> longSample = {psVersion, 0, op(kSample, 126)};  // as sample_b 128 tokens: past the 7-bit length
    longSample.resize(longSample.size() + 125, 0);
    longSample.push_back(op(kRet, 1));
    const Case pixel[] = {
        {"dcl_temps of one token", {psVersion, 0, op(kDclTemps, 1)}},
        {"dcl_constantbuffer of two tokens", {psVersion, 0, op(kDclCb, 2), 0x00008000u}},
        {"customdata at the program's end", {psVersion, 0, op(kRet, 1), kCustomData}},
        {"a sample whose sample_b would be longer than 127 tokens", longSample},
    };
    for (const Case& c : pixel) {
        const std::vector<uint8_t> bad = with_program(ps, c.tokens);
        const dxbc::FocusMipBias b = dxbc::add_focus_mip_bias(bad.data(), bad.size());
        check(!bad.empty() && b.bytecode.empty() && !b.error.empty(), (std::string("malformed: focus mip bias refuses ") + c.name).c_str());
    }
    const std::vector<uint8_t> bad = with_program(ps, {psVersion, 0, op(kRet, 1), kCustomData});
    check(dxbc::constant_buffer_vectors(bad.data(), bad.size(), 0) == 0, "malformed: declared constants of customdata at the end: none");
}

// A full-screen pass's vertex shader as the SCS games write theirs: the unit vertex's clip position, a texture
// rectangle (row 0) times the texture scale (row 2), and screen pixels (v * the viewport size, row 3).
const char* kFullScreenVs = R"(
cbuffer C : register(b0) { float4 rect; float4 flip; float4 ntt; float4 size; };
struct Out { float4 pos : SV_Position; float4 t : TEXCOORD0; };
Out main(float2 v : POSITION) {
    Out o;
    o.pos = float4(v.x * 2 - 1, -(v.y * 2 - 1) * flip.x, flip.z, 1);
    float2 r = v * rect.zw + rect.xy;
    o.t.xy = r * ntt.xy;
    o.t.zw = v * size.xy;
    return o;
}
)";

// Three vertices through `vs` (stream output of the position and TEXCOORD0); `remap` bound in b12.
bool stream_full_screen(Gpu& g, const std::vector<uint8_t>& vs, const float (&points)[3][2], const float (&remap)[8],
                        float (&out)[3][8]) {
    ComPtr<ID3D11VertexShader> shader;
    if (FAILED(g.device->CreateVertexShader(vs.data(), vs.size(), nullptr, &shader)))
        return false;
    const D3D11_SO_DECLARATION_ENTRY decl[] = {{0, "SV_POSITION", 0, 0, 4, 0}, {0, "TEXCOORD", 0, 0, 4, 0}};
    UINT stride = 32;
    ComPtr<ID3D11GeometryShader> so;
    if (FAILED(g.device->CreateGeometryShaderWithStreamOutput(vs.data(), vs.size(), decl, 2, &stride, 1,
                                                              D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &so)))
        return false;
    const D3D11_INPUT_ELEMENT_DESC element = {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
    ComPtr<ID3D11InputLayout> layout;
    if (FAILED(g.device->CreateInputLayout(&element, 1, vs.data(), vs.size(), &layout)))
        return false;
    const float constants[16] = {0.1f, 0.2f, 0.5f, 0.25f, 1, -0.5f, 0.5f, 0, 0.4f, 0.4f, 2.5f, 2.5f, 1616, 1350, 0.4f, 0.4f};
    const D3D11_SUBRESOURCE_DATA vInit = {points, 0, 0}, cInit = {constants, 0, 0}, rInit = {remap, 0, 0};
    D3D11_BUFFER_DESC bd = {sizeof(points), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
    D3D11_BUFFER_DESC cd = {sizeof(constants), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    D3D11_BUFFER_DESC rd = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    D3D11_BUFFER_DESC od = {stride * 3, D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT, 0, 0, 0};
    D3D11_BUFFER_DESC sd = {stride * 3, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
    ComPtr<ID3D11Buffer> vb, cb, rb, o, staging;
    if (FAILED(g.device->CreateBuffer(&bd, &vInit, &vb)) || FAILED(g.device->CreateBuffer(&cd, &cInit, &cb)) ||
        FAILED(g.device->CreateBuffer(&rd, &rInit, &rb)) || FAILED(g.device->CreateBuffer(&od, nullptr, &o)) ||
        FAILED(g.device->CreateBuffer(&sd, nullptr, &staging)))
        return false;
    const UINT vbStride = 8, offset = 0;
    g.context->IASetInputLayout(layout.Get());
    g.context->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &vbStride, &offset);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
    g.context->VSSetShader(shader.Get(), nullptr, 0);
    g.context->VSSetConstantBuffers(0, 1, cb.GetAddressOf());
    g.context->VSSetConstantBuffers(12, 1, rb.GetAddressOf());
    g.context->GSSetShader(so.Get(), nullptr, 0);
    g.context->PSSetShader(nullptr, nullptr, 0);
    g.context->SOSetTargets(1, o.GetAddressOf(), &offset);
    g.context->Draw(3, 0);
    ID3D11Buffer* none = nullptr;
    g.context->SOSetTargets(1, &none, &offset);
    g.context->GSSetShader(nullptr, nullptr, 0);
    g.context->CopyResource(staging.Get(), o.Get());
    D3D11_MAPPED_SUBRESOURCE map;
    if (FAILED(g.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map)))
        return false;
    std::memcpy(out, map.pData, sizeof(out));
    g.context->Unmap(staging.Get(), 0);
    return true;
}

void position_remap_cases(Gpu& g) {
    for (const char* profile : {"vs_4_0", "vs_5_0"}) {
        const std::string what = std::string("position remap ") + profile;
        const std::vector<uint8_t> vs = compile(kFullScreenVs, profile);
        const dxbc::PositionRemap pr = dxbc::add_position_remap(vs.data(), vs.size());
        check(!pr.bytecode.empty(), (what + ": converted" + (pr.error.empty() ? "" : " (" + pr.error + ")")).c_str());
        if (pr.bytecode.empty())
            continue;
        check(pr.rectRow == 0 && pr.sizeRow == 3, (what + ": the rectangle at row 0, the size at row 3").c_str());
        check(dxbc::checksum_ok(pr.bytecode.data(), pr.bytecode.size()), (what + ": checksum").c_str());
        // The converted shader on the unit vertices: its texture coordinates the original's on the remapped vertices
        // (v * s + o), its clip position the original's on the unit ones (the undo in cb[1]; flip.x = 1).
        const float s[2] = {0.25f, 0.3f}, o[2] = {0.35f, 0.4f};
        const float unit[3][2] = {{0, 0}, {2, 0}, {0, 2}};
        float moved[3][2];
        for (int v = 0; v < 3; ++v)
            moved[v][0] = unit[v][0] * s[0] + o[0], moved[v][1] = unit[v][1] * s[1] + o[1];
        const float remap[8] = {s[0], s[1], o[0], o[1], 1 / s[0], 1 / s[1], (1 - 2 * o[0]) / s[0] - 1, 1 - (1 - 2 * o[1]) / s[1]};
        const float identity[8] = {1, 1, 0, 0, 1, 1, 0, 0};
        float a[3][8] = {}, b[3][8] = {}, c0[3][8] = {}, c1[3][8] = {};
        const bool ran = stream_full_screen(g, vs, moved, identity, a) && stream_full_screen(g, pr.bytecode, unit, remap, b) &&
                         stream_full_screen(g, vs, unit, identity, c0) && stream_full_screen(g, pr.bytecode, unit, identity, c1);
        bool texcoords = ran, position = ran, same = ran;
        for (int v = 0; v < 3 && ran; ++v)
            for (int c = 0; c < 8; ++c) {
                (c < 4 ? position : texcoords) = (c < 4 ? position : texcoords) && close(c < 4 ? c0[v][c] : a[v][c], b[v][c]);
                same = same && close(c0[v][c], c1[v][c]);
            }
        check(texcoords, (what + ": its texture coordinates the original's on the region's vertices").c_str());
        check(position, (what + ": its clip position the original's (the remap undone)").c_str());
        check(same, (what + ": with an identity remap, the original exactly").c_str());
        const dxbc::PositionRemap again = dxbc::add_position_remap(pr.bytecode.data(), pr.bytecode.size());
        check(again.bytecode.empty() && !again.error.empty(), (what + ": a converted shader is refused").c_str());
    }
    const std::vector<uint8_t> other = compile(
        "cbuffer C : register(b0) { float4 k; };"
        "float4 main(float2 v : POSITION, out float4 t : TEXCOORD0) : SV_Position { t = v.xyxy * v.yxyx; return float4(v * 2 - 1, k.z, 1); }",
        "vs_5_0");
    const dxbc::PositionRemap no = dxbc::add_position_remap(other.data(), other.size());
    check(!other.empty() && no.bytecode.empty() && !no.error.empty(), "position remap: another use of the vertex is refused");
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int argc, char** argv) {
    if (argc > 3 && std::strcmp(argv[1], "--own-pixel-loads") == 0) {  // <in.dxbc> <out.dxbc>: one shader converted
        std::vector<uint8_t> code;
        if (FILE* f = nullptr; fopen_s(&f, argv[2], "rb") == 0 && f) {
            std::fseek(f, 0, SEEK_END);
            code.resize(static_cast<size_t>(std::ftell(f)));
            std::fseek(f, 0, SEEK_SET);
            code.resize(std::fread(code.data(), 1, code.size(), f));
            std::fclose(f);
        }
        const dxbc::OwnPixelLoads o = dxbc::add_own_pixel_loads(code.data(), code.size());
        if (o.bytecode.empty()) {
            std::printf("not converted: %s\n", o.error.c_str());
            return 1;
        }
        if (FILE* f = nullptr; fopen_s(&f, argv[3], "wb") == 0 && f) {
            std::fwrite(o.bytecode.data(), 1, o.bytecode.size(), f);
            std::fclose(f);
        }
        std::printf("converted: %d loads\n", o.loads);
        return 0;
    }
    if (argc > 1 && std::strcmp(argv[1], "--hardware") == 0) {  // this PC's GPU instead of WARP
        driverType = D3D_DRIVER_TYPE_HARDWARE;
        --argc;
        ++argv;
    }
    {  // a shader's declared constants (what a ranged bind holds past them isn't the shader's)
        const std::vector<uint8_t> ps = compile(
            "cbuffer C : register(b0) { float4 a[23]; }; cbuffer D : register(b2) { float4 d[5]; };"
            "float4 main(float4 p : SV_Position) : SV_Target { return a[22] + a[3] + d[4]; }", "ps_5_0");
        check(dxbc::constant_buffer_vectors(ps.data(), ps.size(), 0) == 23, "declared constants: cb0 of 23 vectors");
        check(dxbc::constant_buffer_vectors(ps.data(), ps.size(), 2) == 5, "declared constants: cb2 of 5 vectors");
        check(dxbc::constant_buffer_vectors(ps.data(), ps.size(), 1) == 0, "declared constants: no cb1");
        check(dxbc::constant_buffer_vectors(ps.data(), 12, 0) == 0, "declared constants: not a container");
    }
    {  // the rows read by a fixed index: a matrix and a count yes, an array read by a loop's index no (ATS's occluders)
        const std::vector<uint8_t> ps = compile(
            "cbuffer C : register(b0) { float4x4 m; uint count; float3 pad; float4 boxes[15]; };"
            "float4 main(float4 p : SV_Position) : SV_Target {"
            "  float4 r = mul(float4(p.xyz, 1), m); float d = 999;"
            "  for (uint i = 0; i < count && d > 0; ++i) d = min(d, dot(boxes[i].xyz, r.xyz) - boxes[i].w);"
            "  return r * d; }",
            "ps_5_0");
        uint64_t rows[64];
        const bool read = dxbc::constant_buffer_static_rows(ps.data(), ps.size(), 0, rows);
        check(read && (rows[0] & 0x1f) == 0x1f, "fixed rows: the matrix's four rows and the count's");
        check(read && (rows[0] & ~0x1full) == 0 && rows[1] == 0, "fixed rows: not the array read by the loop's index");
        check(!dxbc::constant_buffer_static_rows(ps.data(), 12, 0, rows), "fixed rows: not a container");
    }
    malformed_cases();
    Gpu g;
    if (FAILED(D3D11CreateDevice(nullptr, driverType, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &g.device,
                                 nullptr, &g.context))) {
        std::printf("FAIL no %s device\n", driverType == D3D_DRIVER_TYPE_WARP ? "WARP" : "hardware");
        return 1;
    }
    {
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC ad{};
        if (SUCCEEDED(g.device.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)))
            adapter->GetDesc(&ad);
        std::printf("     device: %ls\n", ad.Description);
    }
    const std::vector<uint8_t> plain = compile(with_defines("").c_str(), "vs_4_0");
    check(!plain.empty() && dxbc::checksum_ok(plain.data(), plain.size()), "checksum: the compiler's own matches");
    std::vector<uint8_t> broken = plain;
    if (!broken.empty())
        broken[100] ^= 1;
    check(!broken.empty() && !dxbc::checksum_ok(broken.data(), broken.size()), "checksum: a changed byte fails");

    run_case(g, "vs_4_0", plain, 0);
    remap_by_instance_case(g);
    run_case(g, "vs_5_0", compile(with_defines("").c_str(), "vs_5_0"), 0);
    run_case(g, "vs_4_0 position in o1", compile(with_defines("#define LATE\n").c_str(), "vs_4_0"), 1);
    run_case(g, "vs_4_0 position written in pieces", compile(with_defines("#define PIECES\n").c_str(), "vs_4_0"), 0);
    run_case(g, "vs_5_0 position written in pieces", compile(with_defines("#define PIECES\n").c_str(), "vs_5_0"), 0);
    run_case(g, "vs_4_0 no temps", compile(kPassThrough, "vs_4_0"), 0);
    run_case(g, "vs_4_0 14 outputs (the last two registers free)", compile(many_outputs(13).c_str(), "vs_4_0"), 0);

    const std::vector<uint8_t> full = compile(many_outputs(14).c_str(), "vs_4_0");
    const dxbc::SecondView none = dxbc::add_second_view(full.data(), full.size());
    check(!full.empty() && none.bytecode.empty() && none.error == "no free output register",
          "vs_4_0 15 outputs: refused (no two registers free)");
    const std::vector<uint8_t> pixel = compile("float4 main() : SV_Target { return 1; }", "ps_4_0");
    const dxbc::SecondView ps = dxbc::add_second_view(pixel.data(), pixel.size());
    check(ps.bytecode.empty() && !ps.error.empty(), "a pixel shader is refused");

    instanced_cases(g, plain, pixel);
    instanced_by_eye_case(g);
    eye_march_case(g);
    eye_trace_case(g);
    pixel_position_remap_case(g);
    pixel_position_remap_modifier_case(g);
    discard_bias_case(g);
    mip_bias_cases(g);
    position_remap_cases(g);
    own_pixel_loads_cases(g);
    if (argc > 1) {  // a game's shaders: vertex ones (logs\shaders of a probe run with lmu_mvr_dump=1) both ways, pixel
        real_shaders(g, argv[1]);  // ones through the focus mip bias
        real_pixel_shaders(g, argv[1]);
        leaf_pixel_shaders(g, argv[1]);
    }

    std::printf("%s (%d failures)\n", failures ? "FAILED" : "PASSED", failures);
    return failures ? 1 : 0;
}
